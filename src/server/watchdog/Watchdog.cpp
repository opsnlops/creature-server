

#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include "creature/thread/ThreadName.h"
#include "server/database.h"
#include "util/StoppableThread.h"
#include "util/loggingUtils.h"

#include "Watchdog.h"

namespace creatures {

using creatures::Database;

Watchdog::Watchdog(const std::shared_ptr<Database> &db_) : db(db_) {
    // makeLogger rather than stdout_color_mt, and no set_level: this used to
    // pin itself to debug, which no --log-level could then turn down, and it
    // was the one logger in the server whose lines never reached the Console's
    // Server Log view. Built after the command line is parsed, so it picks up
    // the operator's levels on its own (issue #278).
    logger = makeLogger("watchdog");

    logger->info("Watchdog created");
}

Watchdog::~Watchdog() {
    shutdown();
    logger->info("Watchdog destroyed");
}

void Watchdog::start() {
    logger->info("starting the watchdog thread");
    StoppableThread::start();
}

void Watchdog::shutdown() {
    {
        // Hold the sleep mutex across the store so run() cannot evaluate the
        // wait predicate, miss the flag, and then block past this notify for
        // a whole watchdog period.
        const std::lock_guard lock(sleepMutex);
        StoppableThread::shutdown();
    }
    sleepCondition.notify_all();
    join();
}

void Watchdog::run() {
    setThreadName("watchdog::run");

    logger->info("watchdog thread running");

    while (!stop_requested.load()) {

        logger->trace("starting watchdog loop");

        // Check the database
        try {
            db->performHealthCheck();
        } catch (std::exception &e) {
            logger->error("Database healthcheck failed: {}", e.what());
        }

        // Sleep interruptibly so shutdown is bounded by an in-flight Mongo
        // operation rather than an additional watchdog period.
        std::unique_lock lock(sleepMutex);
        sleepCondition.wait_for(lock, std::chrono::seconds(WATCHDOG_SLEEP_SECONDS),
                                [this] { return stop_requested.load(); });
    }
}

} // namespace creatures
