#pragma once

#include <memory>

#include "IMessageHandler.h"

namespace creatures::ws {

/**
 * Handler for "host-sensor-report" messages (issue #276).
 *
 * These are readings from the computer the controller runs on (the CM5
 * carrier, or a plain Pi), not the controller board inside the creature that
 * "board-sensor-report" describes. They are cached in their own slot so a host
 * report never overwrites the board's readings, exported as metrics, and then
 * forwarded on to connected clients.
 *
 * Telemetry only: nothing here makes watchdog or safety decisions.
 */
class HostSensorReportHandler : public IMessageHandler {

  public:
    using IMessageHandler::IMessageHandler;

    bool processMessage(const nlohmann::json &payload, std::string_view message, std::string_view command,
                        std::shared_ptr<SamplingSpan> messageSpan) override;
};

} // namespace creatures::ws
