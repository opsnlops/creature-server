#include <memory>
#include <string>

#include <gtest/gtest.h>

#include "blockingconcurrentqueue.h"

#include "util/loggingUtils.h"

/*
 * Issue #278. The server used to build its logger with a hardcoded
 * spdlog::level::debug, which put about 63k lines in a two-hour journal and
 * buried the shutdown crash and connection refusals underneath them.
 *
 * These tests cover the two parts of the fix that are easy to get subtly
 * wrong: a strict level parser, and two sink levels that move independently.
 */

namespace creatures {

// Defined in tests/server/TestGlobals.cpp; makeLogger hands it to CreatureLogSink.
extern std::shared_ptr<moodycamel::BlockingConcurrentQueue<std::string>> websocketOutgoingMessages;

namespace {

class LogLevelTest : public ::testing::Test {
  protected:
    void SetUp() override {
        previousQueue_ = websocketOutgoingMessages;
        websocketOutgoingMessages = std::make_shared<moodycamel::BlockingConcurrentQueue<std::string>>();
    }

    void TearDown() override {
        websocketOutgoingMessages = previousQueue_;
        // Leave the process the way the rest of the suite expects to find it.
        applyLogLevels(spdlog::level::info, spdlog::level::info);
    }

    /// Everything CreatureLogSink has enqueued, concatenated.
    static std::string drainQueue() {
        std::string everything;
        std::string message;
        while (websocketOutgoingMessages->try_dequeue(message))
            everything += message;
        return everything;
    }

  private:
    std::shared_ptr<moodycamel::BlockingConcurrentQueue<std::string>> previousQueue_;
};

// --- the parser ---

TEST_F(LogLevelTest, EveryDocumentedLevelParses) {
    EXPECT_EQ(logLevelFromName("trace"), spdlog::level::trace);
    EXPECT_EQ(logLevelFromName("debug"), spdlog::level::debug);
    EXPECT_EQ(logLevelFromName("info"), spdlog::level::info);
    EXPECT_EQ(logLevelFromName("warn"), spdlog::level::warn);
    EXPECT_EQ(logLevelFromName("error"), spdlog::level::err);
    EXPECT_EQ(logLevelFromName("critical"), spdlog::level::critical);
}

TEST_F(LogLevelTest, LevelNamesAreCaseInsensitive) {
    // /etc/default/creature-server is edited by hand, and LOG_LEVEL=INFO is
    // the kind of thing a person types.
    EXPECT_EQ(logLevelFromName("INFO"), spdlog::level::info);
    EXPECT_EQ(logLevelFromName("Debug"), spdlog::level::debug);
    EXPECT_EQ(logLevelFromName("WaRn"), spdlog::level::warn);
}

TEST_F(LogLevelTest, TheObviousAliasesAreAccepted) {
    EXPECT_EQ(logLevelFromName("warning"), spdlog::level::warn);
    EXPECT_EQ(logLevelFromName("err"), spdlog::level::err);
    EXPECT_EQ(logLevelFromName("fatal"), spdlog::level::critical);
}

TEST_F(LogLevelTest, AnUnrecognizedNameIsRejectedRatherThanTurningLoggingOff) {
    // This is the whole reason for not using spdlog::level::from_str, which
    // returns `off` for anything it does not recognize. A typo in LOG_LEVEL
    // would then silence the server that runs the show, which is the opposite
    // of what the person typing it wanted.
    EXPECT_FALSE(logLevelFromName("inof").has_value());
    EXPECT_FALSE(logLevelFromName("verbose").has_value());
    EXPECT_FALSE(logLevelFromName("").has_value());
    EXPECT_FALSE(logLevelFromName("9").has_value());

    // And `off` itself is deliberately not offered.
    EXPECT_FALSE(logLevelFromName("off").has_value());
}

TEST_F(LogLevelTest, NamesRoundTripToTheirCanonicalSpelling) {
    for (const auto *name : {"trace", "debug", "info", "warn", "error", "critical"}) {
        const auto level = logLevelFromName(name);
        ASSERT_TRUE(level.has_value()) << name;
        EXPECT_EQ(logLevelName(*level), name);
    }

    // An alias resolves to the canonical name, not back to itself.
    EXPECT_EQ(logLevelName(*logLevelFromName("warning")), "warn");
    EXPECT_EQ(logLevelName(*logLevelFromName("fatal")), "critical");
}

TEST_F(LogLevelTest, TheNameListUsedInHelpTextOmitsAliases) {
    // Help text and error messages read as though `warn` and `warning` were
    // two different levels if both are listed.
    const auto names = logLevelNames();
    EXPECT_EQ(names, "trace, debug, info, warn, error, critical");
}

// --- the two sink levels ---

TEST_F(LogLevelTest, TheWebsocketSinkSeesWhatItsOwnLevelAsksForNotTheConsoleLevel) {
    // The point of the separate level: the Console's Server Log view can be
    // shown debug while the journal stays at info. spdlog filters on the
    // LOGGER's level before a sink is consulted, so this only works if the
    // logger runs at the more verbose of the two.
    const auto logger = makeLogger("test-websocket-more-verbose");
    applyLogLevels(spdlog::level::info, spdlog::level::debug);

    logger->debug("a debug line the Console asked for");
    logger->info("an info line everybody gets");

    const auto queued = drainQueue();
    EXPECT_NE(queued.find("a debug line the Console asked for"), std::string::npos);
    EXPECT_NE(queued.find("an info line everybody gets"), std::string::npos);
}

TEST_F(LogLevelTest, TheWebsocketSinkCanBeQuieterThanTheConsole) {
    // The other direction: journald takes everything, the Console only the
    // problems. This is the direction sink levels handle natively.
    const auto logger = makeLogger("test-websocket-quieter");
    applyLogLevels(spdlog::level::debug, spdlog::level::err);

    logger->debug("chatter the Console should not see");
    logger->info("more chatter");
    logger->error("something the Console should always see");

    const auto queued = drainQueue();
    EXPECT_EQ(queued.find("chatter the Console should not see"), std::string::npos);
    EXPECT_EQ(queued.find("more chatter"), std::string::npos);
    EXPECT_NE(queued.find("something the Console should always see"), std::string::npos);
}

TEST_F(LogLevelTest, BothLevelsTogetherStillFilter) {
    const auto logger = makeLogger("test-both-at-warn");
    applyLogLevels(spdlog::level::warn, spdlog::level::warn);

    logger->info("below the line");
    logger->warn("at the line");

    const auto queued = drainQueue();
    EXPECT_EQ(queued.find("below the line"), std::string::npos);
    EXPECT_NE(queued.find("at the line"), std::string::npos);
}

TEST_F(LogLevelTest, ALoggerBuiltAfterTheLevelsAreSetInheritsThem) {
    // This is how the watchdog gets the operator's level: it is constructed
    // hundreds of lines after the command line is parsed, and it used to pin
    // itself to debug instead, which no --log-level could turn down.
    applyLogLevels(spdlog::level::warn, spdlog::level::warn);

    // The bootstrap argument asks for debug and must be ignored, because the
    // levels have already been configured.
    const auto logger = makeLogger("test-late-logger", spdlog::level::debug);

    logger->debug("the watchdog's old hardcoded chatter");
    logger->warn("a watchdog warning");

    const auto queued = drainQueue();
    EXPECT_EQ(queued.find("the watchdog's old hardcoded chatter"), std::string::npos);
    EXPECT_NE(queued.find("a watchdog warning"), std::string::npos);
}

TEST_F(LogLevelTest, ALoggerFromSpdlogsOwnFactoryGetsTheConsoleLevel) {
    // E131Server builds its logger with spdlog::stdout_color_mt, long after the
    // command line is parsed, and used to pin itself to info -- so --log-level
    // could neither turn it up nor turn it down. It has no websocket sink, so
    // the CONSOLE level is the one it should get: handing it the floor would put
    // debug on the console whenever the Console's Server Log was the thing that
    // asked for debug.
    applyLogLevels(spdlog::level::warn, spdlog::level::debug);

    const auto foreign = spdlog::stdout_color_mt("test-foreign-logger");
    EXPECT_EQ(foreign->level(), spdlog::level::warn);
    spdlog::drop("test-foreign-logger");

    // And one that already existed is moved too.
    const auto existing = spdlog::stdout_color_mt("test-existing-foreign-logger");
    applyLogLevels(spdlog::level::err, spdlog::level::trace);
    EXPECT_EQ(existing->level(), spdlog::level::err);
    spdlog::drop("test-existing-foreign-logger");
}

TEST_F(LogLevelTest, OurOwnLoggersStillGetTheFloorAfterTheForeignPass) {
    // The two passes overlap: our default logger lands in spdlog's registry as
    // a side effect of set_default_logger, so the foreign pass would leave it
    // at the console level and silently break the websocket sink. Ordering
    // inside applyLogLevels is what prevents that, so pin it down.
    const auto logger = makeLogger("test-ordering");
    applyLogLevels(spdlog::level::warn, spdlog::level::debug);

    EXPECT_EQ(logger->level(), spdlog::level::debug);

    logger->debug("the Console asked for this one");
    EXPECT_NE(drainQueue().find("the Console asked for this one"), std::string::npos);
}

TEST_F(LogLevelTest, TheBootstrapLevelAppliesOnlyBeforeTheLevelsAreConfigured) {
    // main() builds its logger before it can parse the command line that says
    // what the level should be, so the bootstrap argument has to be honoured
    // at that point -- and then stop mattering.
    applyLogLevels(spdlog::level::debug, spdlog::level::debug);
    const auto logger = makeLogger("test-bootstrap-ignored", spdlog::level::critical);

    logger->debug("configured levels win over the bootstrap argument");

    EXPECT_NE(drainQueue().find("configured levels win"), std::string::npos);
}

} // namespace
} // namespace creatures
