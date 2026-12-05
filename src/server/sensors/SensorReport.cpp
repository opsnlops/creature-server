#include "server/sensors/SensorReport.h"

#include <optional>
#include <unordered_set>

#include <fmt/format.h>

#include "model/JsonCodec.h"
#include "util/helpers.h"

namespace creatures {

namespace {

template <typename Output, typename Input> Result<Output> forwardError(const Result<Input> &input) {
    return Result<Output>{input.getError().value()};
}

Result<std::optional<std::reference_wrapper<const nlohmann::json>>>
optionalArray(const nlohmann::json &json, std::string_view path, std::string_view key, std::size_t maximumEntries) {
    if (!json.contains(key) || json.at(key).is_null()) {
        return Result<std::optional<std::reference_wrapper<const nlohmann::json>>>{std::nullopt};
    }
    const auto values = json_codec::requiredArray(json, path, key, maximumEntries);
    if (!values.isSuccess()) {
        return forwardError<std::optional<std::reference_wrapper<const nlohmann::json>>>(values);
    }
    return Result<std::optional<std::reference_wrapper<const nlohmann::json>>>{values.getValue().value()};
}

Result<std::string> requiredCreatureId(const nlohmann::json &json, std::string_view path) {
    auto creatureId = json_codec::requiredString(json, path, "creature_id", 36);
    if (!creatureId.isSuccess()) {
        return creatureId;
    }
    if (!isUuidShape(creatureId.getValue().value())) {
        return json_codec::invalid<std::string>(fmt::format("{}.creature_id must be a UUID", path));
    }
    return creatureId;
}

Result<PowerSensorReading> powerReadingFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(json, path, {"name", "voltage", "current", "power"});
    auto name = json_codec::optionalString(json, path, "name", 128, true, true);
    auto voltage = json_codec::optionalFiniteDouble(json, path, "voltage", -1000.0, 1000.0, true);
    auto current = json_codec::optionalFiniteDouble(json, path, "current", -1000.0, 1000.0, true);
    auto power = json_codec::optionalFiniteDouble(json, path, "power", -1000000.0, 1000000.0, true);
    if (!fields.isSuccess())
        return forwardError<PowerSensorReading>(fields);
    if (!name.isSuccess())
        return forwardError<PowerSensorReading>(name);
    if (!voltage.isSuccess())
        return forwardError<PowerSensorReading>(voltage);
    if (!current.isSuccess())
        return forwardError<PowerSensorReading>(current);
    if (!power.isSuccess())
        return forwardError<PowerSensorReading>(power);
    return Result<PowerSensorReading>{PowerSensorReading{.name = name.getValue().value().value_or(""),
                                                         .voltage = voltage.getValue().value().value_or(0.0),
                                                         .current = current.getValue().value().value_or(0.0),
                                                         .power = power.getValue().value().value_or(0.0),
                                                         .lastUpdate = {}}};
}

Result<DynamixelSensorReading> dynamixelReadingFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(
        json, path,
        {"dxl_id", "temperature_f", "present_load", "voltage_mv", "voltage_v", "present_position", "online"});
    auto id = json_codec::requiredUnsigned<uint32_t>(json, path, "dxl_id", 253);
    auto temperature = json_codec::optionalFiniteDouble(json, path, "temperature_f", -100.0, 500.0, true);
    auto presentLoad = json_codec::optionalInt64(json, path, "present_load", INT32_MIN, INT32_MAX, true);
    auto voltage = json_codec::optionalFiniteDouble(json, path, "voltage_v", 0.0, 100.0, true);
    auto voltageMillivolts = json_codec::optionalInt64(json, path, "voltage_mv", 0, 100000, true);
    auto position = json_codec::optionalInt64(json, path, "present_position", 0, 4095, true);
    // Absent means "firmware older than the online flag", and the controller
    // defaults that case to true as well — so an upgrade cannot silently mark
    // a healthy bus offline (issue #229).
    auto online = json_codec::optionalBool(json, path, "online", true);
    if (!fields.isSuccess())
        return forwardError<DynamixelSensorReading>(fields);
    if (!id.isSuccess())
        return forwardError<DynamixelSensorReading>(id);
    if (!temperature.isSuccess())
        return forwardError<DynamixelSensorReading>(temperature);
    if (!presentLoad.isSuccess())
        return forwardError<DynamixelSensorReading>(presentLoad);
    if (!voltage.isSuccess())
        return forwardError<DynamixelSensorReading>(voltage);
    if (!voltageMillivolts.isSuccess())
        return forwardError<DynamixelSensorReading>(voltageMillivolts);
    if (!position.isSuccess())
        return forwardError<DynamixelSensorReading>(position);
    if (!online.isSuccess())
        return forwardError<DynamixelSensorReading>(online);
    const auto positionValue = position.getValue().value();
    return Result<DynamixelSensorReading>{
        DynamixelSensorReading{.dxlId = id.getValue().value(),
                               .temperatureF = temperature.getValue().value().value_or(0.0),
                               .presentLoad = static_cast<int32_t>(presentLoad.getValue().value().value_or(0)),
                               .voltageV = voltage.getValue().value().value_or(0.0),
                               .presentPosition = static_cast<int32_t>(positionValue.value_or(0)),
                               .hasPosition = positionValue.has_value(),
                               .online = online.getValue().value().value_or(true),
                               .lastUpdate = {}}};
}

Result<HostTemperatureReading> hostTemperatureFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(json, path, {"name", "temperature_f"});
    auto name = json_codec::requiredString(json, path, "name", 128);
    // Same range the board temperature accepts.
    auto temperature = json_codec::requiredFiniteDouble(json, path, "temperature_f", -100.0, 300.0);
    if (!fields.isSuccess())
        return forwardError<HostTemperatureReading>(fields);
    if (!name.isSuccess())
        return forwardError<HostTemperatureReading>(name);
    if (!temperature.isSuccess())
        return forwardError<HostTemperatureReading>(temperature);
    return Result<HostTemperatureReading>{
        HostTemperatureReading{.name = name.getValue().value(), .temperatureF = temperature.getValue().value()}};
}

// The fastest fans a Pi can drive spin well under 20k rpm; anything past this
// is a broken tachometer reading, not a fan.
constexpr uint32_t MAX_HOST_FAN_RPM = 100000;

Result<HostFanReading> hostFanFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(json, path, {"name", "rpm", "pwm_percent"});
    auto name = json_codec::requiredString(json, path, "name", 128);
    // Both optional: a fan with no tachometer has no rpm. Absent stays absent,
    // because a missing rpm is not a stopped fan.
    auto rpm = json_codec::optionalUnsigned<uint32_t>(json, path, "rpm", MAX_HOST_FAN_RPM, true);
    auto pwmPercent = json_codec::optionalFiniteDouble(json, path, "pwm_percent", 0.0, 100.0, true);
    if (!fields.isSuccess())
        return forwardError<HostFanReading>(fields);
    if (!name.isSuccess())
        return forwardError<HostFanReading>(name);
    if (!rpm.isSuccess())
        return forwardError<HostFanReading>(rpm);
    if (!pwmPercent.isSuccess())
        return forwardError<HostFanReading>(pwmPercent);
    return Result<HostFanReading>{HostFanReading{
        .name = name.getValue().value(), .rpm = rpm.getValue().value(), .pwmPercent = pwmPercent.getValue().value()}};
}

} // namespace

Result<BoardSensorReport> boardSensorReportFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(
        json, path, {"creature_id", "creatureName", "board_temperature", "power_reports"});
    auto creatureId = requiredCreatureId(json, path);
    auto creatureName = json_codec::optionalString(json, path, "creatureName", 256, true, true);
    auto boardTemperature = json_codec::optionalFiniteDouble(json, path, "board_temperature", -100.0, 300.0, true);
    auto powerReports = optionalArray(json, path, "power_reports", MAX_SENSOR_REPORT_READINGS);
    if (!fields.isSuccess())
        return forwardError<BoardSensorReport>(fields);
    if (!creatureId.isSuccess())
        return forwardError<BoardSensorReport>(creatureId);
    if (!creatureName.isSuccess())
        return forwardError<BoardSensorReport>(creatureName);
    if (!boardTemperature.isSuccess())
        return forwardError<BoardSensorReport>(boardTemperature);
    if (!powerReports.isSuccess())
        return forwardError<BoardSensorReport>(powerReports);

    std::vector<PowerSensorReading> readings;
    std::unordered_set<std::string> readingNames;
    const auto powerReportValues = powerReports.getValue().value();
    if (powerReportValues) {
        const auto &items = powerReportValues->get();
        readings.reserve(items.size());
        for (std::size_t index = 0; index < items.size(); ++index) {
            auto reading = powerReadingFromJson(items[index], fmt::format("{}.power_reports[{}]", path, index));
            if (!reading.isSuccess()) {
                return forwardError<BoardSensorReport>(reading);
            }
            if (!reading.getValue()->name.empty() && !readingNames.insert(reading.getValue()->name).second) {
                return json_codec::invalid<BoardSensorReport>(
                    fmt::format("{}.power_reports contains duplicate name {}", path, reading.getValue()->name));
            }
            readings.push_back(reading.getValue().value());
        }
    }
    const auto creatureNameValue = creatureName.getValue().value();
    return Result<BoardSensorReport>{
        BoardSensorReport{.creatureId = creatureId.getValue().value(),
                          .creatureName = creatureNameValue.value_or(""),
                          .boardTemperature = boardTemperature.getValue().value().value_or(0.0),
                          .powerReadings = std::move(readings)}};
}

Result<DynamixelSensorReport> dynamixelSensorReportFromJson(const nlohmann::json &json, std::string_view path) {
    auto fields = json_codec::rejectUnknownFields(json, path, {"creature_id", "creatureName", "dynamixel_motors"});
    auto creatureId = requiredCreatureId(json, path);
    auto creatureName = json_codec::optionalString(json, path, "creatureName", 256, true, true);
    auto motors = optionalArray(json, path, "dynamixel_motors", MAX_SENSOR_REPORT_READINGS);
    if (!fields.isSuccess())
        return forwardError<DynamixelSensorReport>(fields);
    if (!creatureId.isSuccess())
        return forwardError<DynamixelSensorReport>(creatureId);
    if (!creatureName.isSuccess())
        return forwardError<DynamixelSensorReport>(creatureName);
    if (!motors.isSuccess())
        return forwardError<DynamixelSensorReport>(motors);

    std::vector<DynamixelSensorReading> readings;
    std::unordered_set<uint32_t> motorIds;
    const auto motorValues = motors.getValue().value();
    if (motorValues) {
        const auto &items = motorValues->get();
        readings.reserve(items.size());
        for (std::size_t index = 0; index < items.size(); ++index) {
            auto reading = dynamixelReadingFromJson(items[index], fmt::format("{}.dynamixel_motors[{}]", path, index));
            if (!reading.isSuccess()) {
                return forwardError<DynamixelSensorReport>(reading);
            }
            if (!motorIds.insert(reading.getValue()->dxlId).second) {
                return json_codec::invalid<DynamixelSensorReport>(
                    fmt::format("{}.dynamixel_motors contains duplicate dxl_id {}", path, reading.getValue()->dxlId));
            }
            readings.push_back(reading.getValue().value());
        }
    }
    const auto dynamixelCreatureName = creatureName.getValue().value();
    return Result<DynamixelSensorReport>{DynamixelSensorReport{.creatureId = creatureId.getValue().value(),
                                                               .creatureName = dynamixelCreatureName.value_or(""),
                                                               .readings = std::move(readings)}};
}

Result<HostSensorReport> hostSensorReportFromJson(const nlohmann::json &json, std::string_view path) {
    // A new message with no creatureName to tolerate, unlike the board report.
    //
    // The three arrays are optional-but-capped, exactly as the board report
    // treats power_reports: an absent array means "this host has none of
    // these", not "throw the report away". A host that reports no fans must
    // still get its temperatures, its power channels and its undervoltage
    // flag cached, because losing one array used to lose all of them and the
    // entry then aged out of the cache entirely (#280). A present array that
    // is not an array, or is over the cap, is still rejected.
    auto fields = json_codec::rejectUnknownFields(
        json, path, {"creature_id", "temperatures", "power_reports", "fans", "undervoltage"});
    auto creatureId = requiredCreatureId(json, path);
    auto temperatures = optionalArray(json, path, "temperatures", MAX_SENSOR_REPORT_READINGS);
    auto powerReports = optionalArray(json, path, "power_reports", MAX_SENSOR_REPORT_READINGS);
    auto fans = optionalArray(json, path, "fans", MAX_SENSOR_REPORT_READINGS);
    // Absent when the host has no rpi_volt sensor; kept absent rather than
    // defaulted, because "no sensor" must not read as "voltage is fine".
    auto undervoltage = json_codec::optionalBool(json, path, "undervoltage", true);
    if (!fields.isSuccess())
        return forwardError<HostSensorReport>(fields);
    if (!creatureId.isSuccess())
        return forwardError<HostSensorReport>(creatureId);
    if (!temperatures.isSuccess())
        return forwardError<HostSensorReport>(temperatures);
    if (!powerReports.isSuccess())
        return forwardError<HostSensorReport>(powerReports);
    if (!fans.isSuccess())
        return forwardError<HostSensorReport>(fans);
    if (!undervoltage.isSuccess())
        return forwardError<HostSensorReport>(undervoltage);

    std::vector<HostTemperatureReading> temperatureReadings;
    std::unordered_set<std::string> temperatureNames;
    const auto temperatureValues = temperatures.getValue().value();
    if (temperatureValues) {
        const auto &items = temperatureValues->get();
        temperatureReadings.reserve(items.size());
        for (std::size_t index = 0; index < items.size(); ++index) {
            auto reading = hostTemperatureFromJson(items[index], fmt::format("{}.temperatures[{}]", path, index));
            if (!reading.isSuccess()) {
                return forwardError<HostSensorReport>(reading);
            }
            if (!temperatureNames.insert(reading.getValue()->name).second) {
                return json_codec::invalid<HostSensorReport>(
                    fmt::format("{}.temperatures contains duplicate name {}", path, reading.getValue()->name));
            }
            temperatureReadings.push_back(reading.getValue().value());
        }
    }

    // Channel names are the only thing that tells one series from another in
    // the cache and the metrics, so a host channel must have one.
    std::vector<PowerSensorReading> powerReadings;
    std::unordered_set<std::string> powerNames;
    const auto powerReportValues = powerReports.getValue().value();
    if (powerReportValues) {
        const auto &items = powerReportValues->get();
        powerReadings.reserve(items.size());
        for (std::size_t index = 0; index < items.size(); ++index) {
            const auto readingPath = fmt::format("{}.power_reports[{}]", path, index);
            auto reading = powerReadingFromJson(items[index], readingPath);
            if (!reading.isSuccess()) {
                return forwardError<HostSensorReport>(reading);
            }
            if (reading.getValue()->name.empty()) {
                return json_codec::invalid<HostSensorReport>(fmt::format("{}.name is required", readingPath));
            }
            if (!powerNames.insert(reading.getValue()->name).second) {
                return json_codec::invalid<HostSensorReport>(
                    fmt::format("{}.power_reports contains duplicate name {}", path, reading.getValue()->name));
            }
            powerReadings.push_back(reading.getValue().value());
        }
    }

    std::vector<HostFanReading> fanReadings;
    std::unordered_set<std::string> fanNames;
    const auto fanValues = fans.getValue().value();
    if (fanValues) {
        const auto &items = fanValues->get();
        fanReadings.reserve(items.size());
        for (std::size_t index = 0; index < items.size(); ++index) {
            auto reading = hostFanFromJson(items[index], fmt::format("{}.fans[{}]", path, index));
            if (!reading.isSuccess()) {
                return forwardError<HostSensorReport>(reading);
            }
            if (!fanNames.insert(reading.getValue()->name).second) {
                return json_codec::invalid<HostSensorReport>(
                    fmt::format("{}.fans contains duplicate name {}", path, reading.getValue()->name));
            }
            fanReadings.push_back(reading.getValue().value());
        }
    }

    return Result<HostSensorReport>{HostSensorReport{.creatureId = creatureId.getValue().value(),
                                                     .temperatures = std::move(temperatureReadings),
                                                     .powerReadings = std::move(powerReadings),
                                                     .fans = std::move(fanReadings),
                                                     .undervoltage = undervoltage.getValue().value()}};
}

} // namespace creatures
