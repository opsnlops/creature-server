#include <gtest/gtest.h>

#include "server/sensors/SensorDataCache.h"
#include "server/sensors/SensorReport.h"

namespace creatures {

namespace {

constexpr auto CREATURE_ID = "123e4567-e89b-12d3-a456-426614174000";

nlohmann::json validPowerReading() { return {{"name", "vbus"}, {"voltage", 12.3}, {"current", 1.5}, {"power", 18.45}}; }

nlohmann::json validDynamixelReading() {
    return {{"dxl_id", 4},         {"temperature_f", 88.5}, {"present_load", -22},
            {"voltage_mv", 12000}, {"voltage_v", 12.0},     {"present_position", 2048}};
}

} // namespace

TEST(SensorReportJson, ParsesBoundedBoardTelemetry) {
    const auto parsed = boardSensorReportFromJson({{"creature_id", CREATURE_ID},
                                                   {"creatureName", "Test Creature"},
                                                   {"board_temperature", 72.5},
                                                   {"power_reports", {validPowerReading()}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    EXPECT_EQ(parsed.getValue()->creatureId, CREATURE_ID);
    EXPECT_EQ(parsed.getValue()->creatureName, "Test Creature");
    EXPECT_DOUBLE_EQ(parsed.getValue()->boardTemperature, 72.5);
    ASSERT_EQ(parsed.getValue()->powerReadings.size(), 1);
    EXPECT_EQ(parsed.getValue()->powerReadings.front().name, "vbus");
}

TEST(SensorReportJson, RejectsInvalidOrOversizedBoardTelemetry) {
    const nlohmann::json valid = {
        {"creature_id", CREATURE_ID}, {"board_temperature", 72.5}, {"power_reports", {validPowerReading()}}};
    auto invalidId = valid;
    invalidId["creature_id"] = "not-a-uuid";
    EXPECT_FALSE(boardSensorReportFromJson(invalidId).isSuccess());

    auto unknownReadingField = valid;
    unknownReadingField["power_reports"][0]["extra"] = true;
    EXPECT_FALSE(boardSensorReportFromJson(unknownReadingField).isSuccess());

    auto tooManyReadings = valid;
    tooManyReadings["power_reports"] = nlohmann::json::array();
    for (std::size_t index = 0; index <= MAX_SENSOR_REPORT_READINGS; ++index) {
        tooManyReadings["power_reports"].push_back(validPowerReading());
    }
    EXPECT_FALSE(boardSensorReportFromJson(tooManyReadings).isSuccess());

    auto duplicateName = valid;
    duplicateName["power_reports"].push_back(validPowerReading());
    EXPECT_FALSE(boardSensorReportFromJson(duplicateName).isSuccess());
}

TEST(SensorReportJson, PreservesPartialLegacyTelemetryDefaults) {
    const auto board = boardSensorReportFromJson({{"creature_id", CREATURE_ID}});
    ASSERT_TRUE(board.isSuccess()) << board.getError()->getMessage();
    EXPECT_DOUBLE_EQ(board.getValue()->boardTemperature, 0.0);
    EXPECT_TRUE(board.getValue()->powerReadings.empty());

    const auto dynamixel = dynamixelSensorReportFromJson(
        {{"creature_id", CREATURE_ID}, {"dynamixel_motors", {{{"dxl_id", 4}, {"voltage_mv", 12000}}}}});
    ASSERT_TRUE(dynamixel.isSuccess()) << dynamixel.getError()->getMessage();
    ASSERT_EQ(dynamixel.getValue()->readings.size(), 1);
    EXPECT_DOUBLE_EQ(dynamixel.getValue()->readings.front().voltageV, 0.0);

    const auto nulls = boardSensorReportFromJson({{"creature_id", CREATURE_ID},
                                                  {"creatureName", nullptr},
                                                  {"board_temperature", nullptr},
                                                  {"power_reports", nullptr}});
    ASSERT_TRUE(nulls.isSuccess()) << nulls.getError()->getMessage();
    EXPECT_EQ(nulls.getValue()->creatureName, "");

    const auto dynamixelNull =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", nullptr}});
    ASSERT_TRUE(dynamixelNull.isSuccess()) << dynamixelNull.getError()->getMessage();
    EXPECT_TRUE(dynamixelNull.getValue()->readings.empty());
}

TEST(SensorReportJson, ParsesDynamixelOptionalPosition) {
    auto reading = validDynamixelReading();
    reading.erase("present_position");
    const auto parsed =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {std::move(reading)}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    const auto report = parsed.getValue().value();
    ASSERT_EQ(report.readings.size(), 1);
    const auto &motor = report.readings.front();
    EXPECT_EQ(motor.dxlId, 4U);
    EXPECT_EQ(motor.presentLoad, -22);
    EXPECT_FALSE(motor.hasPosition);
    EXPECT_EQ(motor.presentPosition, 0);
}

TEST(SensorReportJson, RejectsInvalidDynamixelTelemetry) {
    const nlohmann::json valid = {{"creature_id", CREATURE_ID}, {"dynamixel_motors", {validDynamixelReading()}}};
    auto invalidPosition = valid;
    invalidPosition["dynamixel_motors"][0]["present_position"] = 4096;
    EXPECT_FALSE(dynamixelSensorReportFromJson(invalidPosition).isSuccess());

    auto invalidId = valid;
    invalidId["dynamixel_motors"][0]["dxl_id"] = -1;
    EXPECT_FALSE(dynamixelSensorReportFromJson(invalidId).isSuccess());

    auto duplicateId = valid;
    duplicateId["dynamixel_motors"].push_back(validDynamixelReading());
    EXPECT_FALSE(dynamixelSensorReportFromJson(duplicateId).isSuccess());
}

// --- issue #229: the controller's `online` flag ---

TEST(SensorReportJson, AcceptsTheOnlineFlagFromTheWorkbenchRig) {
    // The exact shape the controller sends (DynamixelSensorHandler.cpp emits
    // `online` unconditionally). Before #229 this whole report was rejected
    // with "contains unknown field 'online'", which left the rig invisible to
    // the sensor cache and the OTel gauges.
    auto reading = validDynamixelReading();
    reading["online"] = true;
    const auto parsed =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {std::move(reading)}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    ASSERT_EQ(parsed.getValue()->readings.size(), 1);
    EXPECT_TRUE(parsed.getValue()->readings.front().online);
}

TEST(SensorReportJson, ParsesAnOfflineServoWithoutLosingTheReport) {
    // The firmware reports EVERY configured servo every cycle, sending
    // `D<id> 0.0 0 0 0 0` for one it did not hear from, so an absent servo is
    // visibly absent rather than frozen at its last good reading. The report
    // must still parse, and the flag must survive for consumers to act on.
    nlohmann::json offline = {{"dxl_id", 7},      {"temperature_f", 0.0},  {"present_load", 0}, {"voltage_mv", 0},
                              {"voltage_v", 0.0}, {"present_position", 0}, {"online", false}};
    const auto parsed =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {std::move(offline)}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    // Copy the report out first: Result::getValue() returns BY VALUE, so a
    // reference into `parsed.getValue()->readings` dangles at the end of the
    // statement that created the temporary.
    const auto report = parsed.getValue().value();
    ASSERT_EQ(report.readings.size(), 1);
    const auto &motor = report.readings.front();
    EXPECT_EQ(motor.dxlId, 7U);
    EXPECT_FALSE(motor.online) << "an offline servo must not be reported as online";
    EXPECT_EQ(motor.temperatureF, 0.0) << "its zeros are preserved verbatim; online is what makes them readable";
}

TEST(SensorReportJson, OmittedOnlineFlagDefaultsToOnline) {
    // Firmware older than the flag omits it, and the controller defaults that
    // case to true as well. Defaulting to false here would mark every healthy
    // servo on an un-upgraded bus as offline and suppress all of its gauges.
    auto reading = validDynamixelReading();
    ASSERT_FALSE(reading.contains("online"));
    const auto parsed =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {std::move(reading)}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    ASSERT_EQ(parsed.getValue()->readings.size(), 1);
    EXPECT_TRUE(parsed.getValue()->readings.front().online);
}

TEST(SensorReportJson, NullOnlineFlagDefaultsToOnline) {
    auto reading = validDynamixelReading();
    reading["online"] = nullptr;
    const auto parsed =
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {std::move(reading)}}});

    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    EXPECT_TRUE(parsed.getValue()->readings.front().online);
}

TEST(SensorReportJson, RejectsANonBooleanOnlineFlag) {
    // Accepting the field must not mean accepting anything in it — a string or
    // number here means the controller contract drifted again, and that should
    // be loud rather than silently coerced.
    auto numeric = validDynamixelReading();
    numeric["online"] = 1;
    EXPECT_FALSE(
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {numeric}}}).isSuccess());

    auto text = validDynamixelReading();
    text["online"] = "true";
    EXPECT_FALSE(
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {text}}}).isSuccess());
}

TEST(SensorReportJson, StillRejectsGenuinelyUnknownFields) {
    // The allowlist is the thing that caught #229 in the first place; widening
    // it by one key must not turn it into a sieve.
    auto reading = validDynamixelReading();
    reading["onlien"] = true; // plausible typo
    EXPECT_FALSE(
        dynamixelSensorReportFromJson({{"creature_id", CREATURE_ID}, {"dynamixel_motors", {reading}}}).isSuccess());
}

// --- issue #276: host-sensor-report ---

namespace {

// The rev B CM5 carrier report, verbatim from the issue.
nlohmann::json carrierHostReport() {
    return nlohmann::json::parse(R"({
        "creature_id": "123e4567-e89b-12d3-a456-426614174000",
        "temperatures": [
            {"name": "cpu",   "temperature_f": 112.37},
            {"name": "rp1",   "temperature_f": 131.85},
            {"name": "board", "temperature_f": 91.06}
        ],
        "power_reports": [
            {"name": "Board In",  "voltage": 24.01,  "current": 0.157, "power": 3.772},
            {"name": "CM5 5V",    "voltage": 5.122,  "current": 0.593, "power": 3.039},
            {"name": "Character", "voltage": 0.0,    "current": 0.0,   "power": 0.007},
            {"name": "PoE",       "voltage": 24.034, "current": 0.128, "power": 3.084}
        ],
        "fans": [
            {"name": "cpu", "rpm": 2850, "pwm_percent": 40.0}
        ],
        "undervoltage": false
    })");
}

} // namespace

TEST(HostSensorReportJson, ParsesTheCarrierReport) {
    const auto parsed = hostSensorReportFromJson(carrierHostReport());
    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    const auto report = parsed.getValue().value();
    EXPECT_EQ(report.creatureId, CREATURE_ID);
    ASSERT_EQ(report.temperatures.size(), 3);
    EXPECT_EQ(report.temperatures[1].name, "rp1");
    EXPECT_DOUBLE_EQ(report.temperatures[1].temperatureF, 131.85);
    ASSERT_EQ(report.powerReadings.size(), 4);
    EXPECT_EQ(report.powerReadings[1].name, "CM5 5V");
    EXPECT_DOUBLE_EQ(report.powerReadings[1].current, 0.593);
    ASSERT_EQ(report.fans.size(), 1);
    EXPECT_EQ(report.fans[0].name, "cpu");
    EXPECT_EQ(report.fans[0].rpm, std::optional<uint32_t>{2850});
    EXPECT_EQ(report.fans[0].pwmPercent, std::optional<double>{40.0});
    ASSERT_TRUE(report.undervoltage.has_value());
    EXPECT_FALSE(*report.undervoltage);
}

TEST(HostSensorReportJson, FanReadingsAreEachOptional) {
    // A fan with no tachometer: drive level only. Its rpm must stay absent,
    // because a missing rpm is not a stopped fan.
    auto noTach = carrierHostReport();
    noTach["fans"] = {{{"name", "cpu"}, {"pwm_percent", 75.0}}};
    const auto noTachParsed = hostSensorReportFromJson(noTach);
    ASSERT_TRUE(noTachParsed.isSuccess()) << noTachParsed.getError()->getMessage();
    const auto noTachFans = noTachParsed.getValue()->fans;
    ASSERT_EQ(noTachFans.size(), 1);
    EXPECT_FALSE(noTachFans[0].rpm.has_value());
    EXPECT_EQ(noTachFans[0].pwmPercent, std::optional<double>{75.0});

    auto nameOnly = carrierHostReport();
    nameOnly["fans"] = {{{"name", "cpu"}, {"rpm", nullptr}, {"pwm_percent", nullptr}}};
    const auto nameOnlyParsed = hostSensorReportFromJson(nameOnly);
    ASSERT_TRUE(nameOnlyParsed.isSuccess()) << nameOnlyParsed.getError()->getMessage();
    const auto nameOnlyFans = nameOnlyParsed.getValue()->fans;
    ASSERT_EQ(nameOnlyFans.size(), 1);
    EXPECT_FALSE(nameOnlyFans[0].rpm.has_value());
    EXPECT_FALSE(nameOnlyFans[0].pwmPercent.has_value());

    // A host with no fan sends an empty array.
    auto noFan = carrierHostReport();
    noFan["fans"] = nlohmann::json::array();
    const auto noFanParsed = hostSensorReportFromJson(noFan);
    ASSERT_TRUE(noFanParsed.isSuccess()) << noFanParsed.getError()->getMessage();
    EXPECT_TRUE(noFanParsed.getValue()->fans.empty());
}

TEST(HostSensorReportJson, RejectsBadFanReadings) {
    const auto valid = carrierHostReport();

    // An absent "fans" is no longer a rejection; see
    // HostSensorReportJson.AbsentArraysDegradeToEmpty. A present-but-broken
    // one still is.
    auto notAnArray = valid;
    notAnArray["fans"] = "cpu";
    EXPECT_FALSE(hostSensorReportFromJson(notAnArray).isSuccess());

    auto fractionalRpm = valid;
    fractionalRpm["fans"][0]["rpm"] = 2850.5;
    EXPECT_FALSE(hostSensorReportFromJson(fractionalRpm).isSuccess());

    auto negativeRpm = valid;
    negativeRpm["fans"][0]["rpm"] = -1;
    EXPECT_FALSE(hostSensorReportFromJson(negativeRpm).isSuccess());

    auto overdriven = valid;
    overdriven["fans"][0]["pwm_percent"] = 100.5;
    EXPECT_FALSE(hostSensorReportFromJson(overdriven).isSuccess());

    auto unknownField = valid;
    unknownField["fans"][0]["duty"] = 0.4;
    EXPECT_FALSE(hostSensorReportFromJson(unknownField).isSuccess());

    auto unnamed = valid;
    unnamed["fans"][0].erase("name");
    EXPECT_FALSE(hostSensorReportFromJson(unnamed).isSuccess());

    auto duplicate = valid;
    duplicate["fans"].push_back(valid["fans"][0]);
    EXPECT_FALSE(hostSensorReportFromJson(duplicate).isSuccess());
}

TEST(HostSensorReportJson, AcceptsTheSmallerHostsFromTheIssue) {
    // Plain Pi 5: no carrier, so no power channels at all.
    auto pi5 = carrierHostReport();
    pi5["temperatures"].erase(2);
    pi5["power_reports"] = nlohmann::json::array();
    const auto pi5Parsed = hostSensorReportFromJson(pi5);
    ASSERT_TRUE(pi5Parsed.isSuccess()) << pi5Parsed.getError()->getMessage();
    EXPECT_EQ(pi5Parsed.getValue()->temperatures.size(), 2);
    EXPECT_TRUE(pi5Parsed.getValue()->powerReadings.empty());

    // Pi 4: cpu temperature and undervoltage only.
    const auto pi4 = hostSensorReportFromJson({{"creature_id", CREATURE_ID},
                                               {"temperatures", {{{"name", "cpu"}, {"temperature_f", 120.0}}}},
                                               {"power_reports", nlohmann::json::array()},
                                               {"fans", nlohmann::json::array()},
                                               {"undervoltage", true}});
    ASSERT_TRUE(pi4.isSuccess()) << pi4.getError()->getMessage();
    EXPECT_TRUE(pi4.getValue()->undervoltage.value_or(false));

    // Rev C carrier: more channels, with names nobody has seen yet.
    auto revC = carrierHostReport();
    revC["power_reports"].push_back({{"name", "Aux 12V"}, {"voltage", 12.0}, {"current", 0.2}, {"power", 2.4}});
    const auto revCParsed = hostSensorReportFromJson(revC);
    ASSERT_TRUE(revCParsed.isSuccess()) << revCParsed.getError()->getMessage();
    EXPECT_EQ(revCParsed.getValue()->powerReadings.size(), 5);
}

TEST(HostSensorReportJson, AbsentUndervoltageStaysAbsent) {
    // A host with no rpi_volt sensor omits it. That must not become "false",
    // which would claim a voltage nobody measured is fine.
    auto report = carrierHostReport();
    report.erase("undervoltage");
    const auto parsed = hostSensorReportFromJson(report);
    ASSERT_TRUE(parsed.isSuccess()) << parsed.getError()->getMessage();
    EXPECT_FALSE(parsed.getValue()->undervoltage.has_value());

    report["undervoltage"] = nullptr;
    const auto nullParsed = hostSensorReportFromJson(report);
    ASSERT_TRUE(nullParsed.isSuccess()) << nullParsed.getError()->getMessage();
    EXPECT_FALSE(nullParsed.getValue()->undervoltage.has_value());
}

TEST(HostSensorReportJson, AbsentArraysDegradeToEmpty) {
    // #280: a host that omitted one array lost the whole report, so its
    // temperatures, every power channel and its undervoltage flag went with
    // it, and the cache entry then aged out. An absent array means "none of
    // these", and everything else in the report must survive.
    auto noFans = carrierHostReport();
    noFans.erase("fans");
    const auto noFansParsed = hostSensorReportFromJson(noFans);
    ASSERT_TRUE(noFansParsed.isSuccess()) << noFansParsed.getError()->getMessage();
    EXPECT_TRUE(noFansParsed.getValue()->fans.empty());
    EXPECT_EQ(noFansParsed.getValue()->temperatures.size(), 3) << "a missing fan list must not cost temperatures";
    EXPECT_EQ(noFansParsed.getValue()->powerReadings.size(), 4) << "a missing fan list must not cost power channels";
    ASSERT_TRUE(noFansParsed.getValue()->undervoltage.has_value()) << "a missing fan list must not cost undervoltage";
    EXPECT_FALSE(*noFansParsed.getValue()->undervoltage);

    auto noTemperatures = carrierHostReport();
    noTemperatures.erase("temperatures");
    const auto noTemperaturesParsed = hostSensorReportFromJson(noTemperatures);
    ASSERT_TRUE(noTemperaturesParsed.isSuccess()) << noTemperaturesParsed.getError()->getMessage();
    EXPECT_TRUE(noTemperaturesParsed.getValue()->temperatures.empty());
    EXPECT_EQ(noTemperaturesParsed.getValue()->powerReadings.size(), 4);
    EXPECT_EQ(noTemperaturesParsed.getValue()->fans.size(), 1);

    auto noPower = carrierHostReport();
    noPower.erase("power_reports");
    const auto noPowerParsed = hostSensorReportFromJson(noPower);
    ASSERT_TRUE(noPowerParsed.isSuccess()) << noPowerParsed.getError()->getMessage();
    EXPECT_TRUE(noPowerParsed.getValue()->powerReadings.empty());
    EXPECT_EQ(noPowerParsed.getValue()->temperatures.size(), 3);
    EXPECT_EQ(noPowerParsed.getValue()->fans.size(), 1);

    // All three gone at once: still a usable report, because undervoltage
    // alone is worth caching.
    const auto bare = hostSensorReportFromJson({{"creature_id", CREATURE_ID}, {"undervoltage", true}});
    ASSERT_TRUE(bare.isSuccess()) << bare.getError()->getMessage();
    EXPECT_EQ(bare.getValue()->creatureId, CREATURE_ID);
    EXPECT_TRUE(bare.getValue()->temperatures.empty());
    EXPECT_TRUE(bare.getValue()->powerReadings.empty());
    EXPECT_TRUE(bare.getValue()->fans.empty());
    EXPECT_TRUE(bare.getValue()->undervoltage.value_or(false));

    // A sender that spells "none" as JSON null, the way the board report
    // already tolerates it.
    auto nulls = carrierHostReport();
    nulls["temperatures"] = nullptr;
    nulls["power_reports"] = nullptr;
    nulls["fans"] = nullptr;
    const auto nullsParsed = hostSensorReportFromJson(nulls);
    ASSERT_TRUE(nullsParsed.isSuccess()) << nullsParsed.getError()->getMessage();
    EXPECT_TRUE(nullsParsed.getValue()->temperatures.empty());
    EXPECT_TRUE(nullsParsed.getValue()->powerReadings.empty());
    EXPECT_TRUE(nullsParsed.getValue()->fans.empty());
}

TEST(HostSensorReportJson, OptionalArraysAreStillValidatedWhenPresent) {
    // Optional is about absence only. Anything present that is not a
    // well-formed array is still a rejection, so a sender that garbles a
    // field does not quietly report zero fans.
    for (const auto *key : {"temperatures", "power_reports", "fans"}) {
        for (const auto &notAnArray :
             {nlohmann::json("cpu"), nlohmann::json(3), nlohmann::json(true), nlohmann::json::object()}) {
            auto report = carrierHostReport();
            report[key] = notAnArray;
            EXPECT_FALSE(hostSensorReportFromJson(report).isSuccess())
                << key << " = " << notAnArray.dump() << " must be rejected";
        }
    }

    // The cap still applies to an optional array.
    auto tooManyFans = carrierHostReport();
    tooManyFans["fans"] = nlohmann::json::array();
    for (std::size_t index = 0; index <= MAX_SENSOR_REPORT_READINGS; ++index) {
        tooManyFans["fans"].push_back({{"name", "fan" + std::to_string(index)}, {"rpm", 1000}});
    }
    EXPECT_FALSE(hostSensorReportFromJson(tooManyFans).isSuccess());

    // And an absent array does not excuse a bad element in one that is there.
    auto badElement = carrierHostReport();
    badElement.erase("fans");
    badElement["temperatures"][0]["temperature_f"] = 1000.0;
    EXPECT_FALSE(hostSensorReportFromJson(badElement).isSuccess());
}

TEST(HostSensorReportJson, RejectsContractDrift) {
    const auto valid = carrierHostReport();
    ASSERT_TRUE(hostSensorReportFromJson(valid).isSuccess());

    auto badId = valid;
    badId["creature_id"] = "not-a-uuid";
    EXPECT_FALSE(hostSensorReportFromJson(badId).isSuccess());

    auto unknownTop = valid;
    unknownTop["board_temperature"] = 70.0; // a board field sent to the host command
    EXPECT_FALSE(hostSensorReportFromJson(unknownTop).isSuccess());

    auto unknownTemperatureField = valid;
    unknownTemperatureField["temperatures"][0]["temperature_c"] = 44.0;
    EXPECT_FALSE(hostSensorReportFromJson(unknownTemperatureField).isSuccess());

    auto unknownPowerField = valid;
    unknownPowerField["power_reports"][0]["extra"] = true;
    EXPECT_FALSE(hostSensorReportFromJson(unknownPowerField).isSuccess());

    auto textUndervoltage = valid;
    textUndervoltage["undervoltage"] = "false";
    EXPECT_FALSE(hostSensorReportFromJson(textUndervoltage).isSuccess());

    auto missingTemperature = valid;
    missingTemperature["temperatures"][0].erase("temperature_f");
    EXPECT_FALSE(hostSensorReportFromJson(missingTemperature).isSuccess());

    auto hotTemperature = valid;
    hotTemperature["temperatures"][0]["temperature_f"] = 1000.0;
    EXPECT_FALSE(hostSensorReportFromJson(hotTemperature).isSuccess());

    auto unnamedTemperature = valid;
    unnamedTemperature["temperatures"][0]["name"] = "";
    EXPECT_FALSE(hostSensorReportFromJson(unnamedTemperature).isSuccess());

    auto unnamedChannel = valid;
    unnamedChannel["power_reports"][0].erase("name");
    EXPECT_FALSE(hostSensorReportFromJson(unnamedChannel).isSuccess());

    auto duplicateTemperature = valid;
    duplicateTemperature["temperatures"].push_back(valid["temperatures"][0]);
    EXPECT_FALSE(hostSensorReportFromJson(duplicateTemperature).isSuccess());

    auto duplicateChannel = valid;
    duplicateChannel["power_reports"].push_back(valid["power_reports"][0]);
    EXPECT_FALSE(hostSensorReportFromJson(duplicateChannel).isSuccess());

    auto tooManyTemperatures = valid;
    tooManyTemperatures["temperatures"] = nlohmann::json::array();
    for (std::size_t index = 0; index <= MAX_SENSOR_REPORT_READINGS; ++index) {
        tooManyTemperatures["temperatures"].push_back(
            {{"name", "t" + std::to_string(index)}, {"temperature_f", 100.0}});
    }
    EXPECT_FALSE(hostSensorReportFromJson(tooManyTemperatures).isSuccess());
}

TEST(HostSensorCache, NeverOverwritesTheBoardReadings) {
    // The point of the separate slot: the carrier's "board" temperature and its
    // power channels are a different board from the controller in the creature.
    SensorDataCache cache;
    cache.updateSensorData(CREATURE_ID, "Beaky", 72.5, {PowerSensorReading{.name = "vbus", .voltage = 12.0}});

    const auto host = hostSensorReportFromJson(carrierHostReport()).getValue().value();
    cache.updateHostSensorData(CREATURE_ID, "Beaky", host.temperatures, host.powerReadings, host.fans,
                               host.undervoltage);

    const auto board = cache.getSensorData(CREATURE_ID);
    ASSERT_TRUE(board.has_value());
    EXPECT_DOUBLE_EQ(board->boardTemperature, 72.5);
    ASSERT_EQ(board->powerReadings.size(), 1);
    EXPECT_EQ(board->powerReadings.front().name, "vbus");

    const auto allHost = cache.getAllHostSensorData();
    ASSERT_EQ(allHost.count(CREATURE_ID), 1);
    const auto &cached = allHost.at(CREATURE_ID);
    EXPECT_EQ(cached.creatureName, "Beaky");
    EXPECT_EQ(cached.temperatures.size(), 3);
    EXPECT_EQ(cached.powerReadings.size(), 4);
    EXPECT_EQ(cached.fans.size(), 1);
    EXPECT_EQ(cached.undervoltage, std::optional<bool>{false});
}

TEST(HostSensorCache, StaleHostDataExpires) {
    SensorDataCache cache;
    cache.updateHostSensorData(CREATURE_ID, "Beaky", {{.name = "cpu", .temperatureF = 110.0}}, {}, {}, std::nullopt);
    cache.removeStaleData(30);
    EXPECT_EQ(cache.getAllHostSensorData().size(), 1) << "fresh data must survive";
    cache.removeStaleData(-1);
    EXPECT_TRUE(cache.getAllHostSensorData().empty()) << "data older than the timeout must be dropped";
}

} // namespace creatures
