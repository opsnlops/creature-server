
#include <algorithm>
#include <array>
#include <cctype>
#include <mutex>
#include <vector>

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <utility>

#include "concurrentqueue.h"

#include "server/logging/CreatureLogSink.h"
#include "util/MessageQueue.h"
#include "util/loggingUtils.h"

namespace creatures {
extern std::shared_ptr<moodycamel::BlockingConcurrentQueue<std::string>> websocketOutgoingMessages;
}

namespace creatures {

namespace {

/**
 * Every logger makeLogger() has built, with its two sinks, weakly held.
 *
 * Weakly, because a logger may outlive or predecease this list and neither is
 * worth a lifetime rule; a dead entry is simply pruned when we next walk it.
 *
 * The LOGGER is tracked and not just its sinks. Relying on
 * `spdlog::set_level()` to carry the logger's own level would only work for a
 * logger that happens to be in spdlog's registry, and makeLogger builds its
 * loggers directly rather than through a registering factory -- so the one
 * logger that reaches the registry does so only as a side effect of
 * `set_default_logger`. That is far too subtle a thing for the Console's log
 * level to depend on.
 */
struct LoggerEntry {
    std::weak_ptr<spdlog::logger> logger;
    std::weak_ptr<spdlog::sinks::sink> console;
    std::weak_ptr<spdlog::sinks::sink> websocket;
};

std::mutex &sinkMutex() {
    static std::mutex mutex;
    return mutex;
}

std::vector<LoggerEntry> &loggers() {
    static std::vector<LoggerEntry> registry;
    return registry;
}

// Guarded by sinkMutex(). Once `levelsConfigured` is true these are the truth
// and makeLogger()'s bootstrapLevel is ignored, so a logger created late (the
// watchdog) lands on the operator's levels rather than a hardcoded guess.
bool levelsConfigured = false;
spdlog::level::level_enum configuredConsoleLevel = spdlog::level::info;
spdlog::level::level_enum configuredWebsocketLevel = spdlog::level::info;

/// The more verbose of the two, which is what the logger itself has to run at.
spdlog::level::level_enum floorOf(const spdlog::level::level_enum consoleLevel,
                                  const spdlog::level::level_enum websocketLevel) {
    // level_enum counts UP as it gets quieter (trace == 0), so the more
    // verbose level is the smaller one.
    return std::min(consoleLevel, websocketLevel);
}

struct LevelName {
    std::string_view name;
    spdlog::level::level_enum level;
};

/// `warning` and `err` are aliases people reach for; the first spelling of each
/// level is the canonical one logLevelName() reports back. `off` is deliberately
/// absent: the server runs a live show, and there is no good reason to offer a
/// way to silence it completely.
constexpr std::array levelNames{
    LevelName{"trace", spdlog::level::trace},    LevelName{"debug", spdlog::level::debug},
    LevelName{"info", spdlog::level::info},      LevelName{"warn", spdlog::level::warn},
    LevelName{"warning", spdlog::level::warn},   LevelName{"error", spdlog::level::err},
    LevelName{"err", spdlog::level::err},        LevelName{"critical", spdlog::level::critical},
    LevelName{"fatal", spdlog::level::critical},
};

} // namespace

std::optional<spdlog::level::level_enum> logLevelFromName(const std::string_view name) {

    std::string lowered;
    lowered.reserve(name.size());
    for (const char character : name)
        lowered.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(character))));

    for (const auto &candidate : levelNames)
        if (candidate.name == lowered)
            return candidate.level;

    return std::nullopt;
}

std::string_view logLevelName(const spdlog::level::level_enum level) {

    // First match wins, so the canonical spelling comes back rather than an alias.
    for (const auto &candidate : levelNames)
        if (candidate.level == level)
            return candidate.name;

    return "unknown";
}

std::string logLevelNames() {

    // Canonical spellings only. The aliases are accepted but left out of help
    // text and error messages, where listing both `warn` and `warning` reads
    // as two different levels.
    std::string names;
    for (const auto &candidate : levelNames) {
        if (candidate.name != logLevelName(candidate.level))
            continue;
        if (!names.empty())
            names += ", ";
        names += candidate.name;
    }
    return names;
}

std::shared_ptr<spdlog::logger> makeLogger(std::string name, const spdlog::level::level_enum bootstrapLevel) {

    // Console logger
    auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();

    // Queue logger
    auto queue_sink = std::make_shared<spdlog::sinks::CreatureLogSink<std::mutex>>(websocketOutgoingMessages);

    // Make the logger
    auto logger = std::make_shared<spdlog::logger>(std::move(name), spdlog::sinks_init_list{console_sink, queue_sink});

    {
        const std::lock_guard lock(sinkMutex());

        const auto consoleLevel = levelsConfigured ? configuredConsoleLevel : bootstrapLevel;
        const auto websocketLevel = levelsConfigured ? configuredWebsocketLevel : bootstrapLevel;

        console_sink->set_level(consoleLevel);
        queue_sink->set_level(websocketLevel);
        logger->set_level(floorOf(consoleLevel, websocketLevel));

        // Prune anything that has gone away while we have the lock anyway.
        auto &registry = loggers();
        std::erase_if(registry, [](const LoggerEntry &entry) { return entry.logger.expired(); });
        registry.push_back(LoggerEntry{logger, console_sink, queue_sink});
    }

    return logger;
}

void applyLogLevels(const spdlog::level::level_enum consoleLevel, const spdlog::level::level_enum websocketLevel) {

    const auto floor = floorOf(consoleLevel, websocketLevel);

    /*
     * Foreign loggers first, then ours, because the two overlap.
     *
     * This covers every logger in spdlog's own registry -- E131Server's, and
     * anything a dependency makes later -- plus spdlog's global_log_level_,
     * which is the level it hands a logger created from here on. They write to
     * the console and nowhere else, so the CONSOLE level is the right one for
     * them; giving them the floor would put debug on the console whenever the
     * Console's Server Log was the thing asking for debug.
     *
     * It also catches our own default logger, which lands in that registry as a
     * side effect of set_default_logger -- hence the ordering: the loop below
     * then puts our loggers back on the floor they actually need.
     */
    spdlog::set_level(consoleLevel);

    {
        const std::lock_guard lock(sinkMutex());

        levelsConfigured = true;
        configuredConsoleLevel = consoleLevel;
        configuredWebsocketLevel = websocketLevel;

        auto &registry = loggers();
        std::erase_if(registry, [](const LoggerEntry &entry) { return entry.logger.expired(); });

        for (const auto &entry : registry) {
            if (const auto console = entry.console.lock())
                console->set_level(consoleLevel);
            if (const auto websocket = entry.websocket.lock())
                websocket->set_level(websocketLevel);
            // Last, and not optional: a sink never sees a message its logger
            // filtered out first, so the logger has to sit at the floor for the
            // more verbose of the two sinks to receive anything at all.
            if (const auto held = entry.logger.lock())
                held->set_level(floor);
        }
    }
}

} // namespace creatures
