#pragma once

#include <optional>
#include <string>
#include <string_view>

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

namespace creatures {

/**
 * Build a logger that writes to the console and to websocket clients
 *
 * Every logger in the server comes from here so they all get the same two
 * sinks: the console (which journald collects) and `CreatureLogSink`, which
 * feeds the Console's Server Log view.
 *
 * The two sinks carry their own levels so they can be set independently; see
 * applyLogLevels() for why that needs care. `bootstrapLevel` is only used
 * before applyLogLevels() has run — which is to say, for the one logger main()
 * has to create before it can parse the command line that says what the level
 * should be (issue #278). After that the configured levels win and this
 * argument is ignored.
 */
std::shared_ptr<spdlog::logger> makeLogger(std::string name,
                                           spdlog::level::level_enum bootstrapLevel = spdlog::level::info);

/**
 * Set the console and websocket log levels for the whole process
 *
 * Applies to every logger makeLogger() has built, to every logger in spdlog's
 * own registry, and — through spdlog's `global_log_level_` — to every logger
 * created afterwards. That last part is how the watchdog and the E1.31 server
 * get the operator's level without being told it; both of them used to pin a
 * level of their own instead, which no flag could then turn up or down.
 *
 * The two levels are independent in both directions, which takes a little
 * doing: spdlog filters on the LOGGER's level before a message ever reaches a
 * sink, so a sink can only ever be more restrictive than its logger. A logger
 * from makeLogger therefore runs at the more verbose of the two levels and each
 * of its sinks filters down to its own from there. A logger from anywhere else
 * writes to the console and nowhere else, so it simply gets the console level.
 */
void applyLogLevels(spdlog::level::level_enum consoleLevel, spdlog::level::level_enum websocketLevel);

/**
 * Parse a log level by name, case-insensitively.
 *
 * Returns nullopt for anything unrecognized, which is the point of having this
 * rather than calling `spdlog::level::from_str`: that returns `off` for every
 * string it doesn't know, so `--log-level inof` would silently turn logging off
 * instead of saying so. Unknown config-file keys are a startup error in this
 * project for the same reason.
 */
std::optional<spdlog::level::level_enum> logLevelFromName(std::string_view name);

/// The canonical name of a level, for logging back what was resolved.
std::string_view logLevelName(spdlog::level::level_enum level);

/// Every name logLevelFromName() accepts, comma-separated, for error messages.
std::string logLevelNames();

} // namespace creatures
