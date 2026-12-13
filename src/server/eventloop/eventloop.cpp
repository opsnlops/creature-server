/**
 * @file eventloop.cpp
 * @brief Implementation of the EventLoop class methods
 *
 * This file contains the implementation of the event loop system that drives
 * the timing and execution of all scheduled events in the creature server.
 */

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <typeinfo>

#include "spdlog/spdlog.h"

#include "creature/thread/ThreadName.h"
#include "server/config.h"
#include "server/config/Configuration.h"
#include "server/eventloop/eventloop.h"
#include "server/metrics/counters.h"
#include "util/ObservabilityManager.h"

namespace creatures {

extern std::shared_ptr<SystemCounters> metrics;
extern std::shared_ptr<ObservabilityManager> observability;
extern std::shared_ptr<Configuration> config;

EventLoop::EventLoop() : eventScheduler(std::make_unique<EventScheduler>()) { debug("event loop created"); }

void EventLoop::start() {

    frameCount.store(0, std::memory_order_relaxed);

    debug("firing off event loop thread!");
    StoppableThread::start();
}

void EventLoop::run() {

    setThreadName("EventLoop::run");

    using namespace std::chrono;
    info("✨ eventloop running!");

    constexpr auto target_delta = milliseconds(EVENT_LOOP_PERIOD_MS);
    auto next_target_time = high_resolution_clock::now() + target_delta;

    while (!stop_requested.load()) {

        // Create a sampling span for this event loop iteration
        // Failures promote an unsampled frame, even at a configured rate of zero.
        auto samplingRate = config ? config->getEventLoopTraceSampling() : DEFAULT_EVENT_LOOP_TRACE_SAMPLING;
        auto frameSpan = observability ? observability->createSamplingSpan("eventloop.frame", samplingRate) : nullptr;

        // Cache the next frame number locally — every read of frameCount from
        // the event-loop thread can use this, and cross-thread readers (HTTP
        // handlers, jobs) get the value via getCurrentFrameNumber/getNextFrameNumber.
        const auto currentFrame = frameCount.load(std::memory_order_relaxed) + 1;

        if (frameSpan) {
            frameSpan->setAttribute("frame.number", static_cast<int64_t>(currentFrame));
        }

        // Publish the new frame count for cross-thread readers
        frameCount.store(currentFrame, std::memory_order_release);
        if (metrics) {
            metrics->incrementTotalFrames();
        }

        // Process the events for this frame, if any, keeping the queue locked as short as possible.
        uint32_t eventsProcessedThisFrame = 0;
        uint32_t failures = 0;
        uint32_t thrown = 0;
        // The frame itself carries the first failure. Keep subsequent failures
        // individually, without duplicating the first as another exported event.
        // Returned error text can contain absolute paths. Leave it with the
        // operation that produced it and identify the event and code here.
        auto recordFailure = [&](const Event &event, const char *kind, ServerError::Code code) {
            ++failures;
            if (!frameSpan) {
                return;
            }
            const auto *type = typeid(event).name();
            if (failures == 1) {
                frameSpan->setError("Event processing failed");
                frameSpan->setAttribute("event.failure.kind", kind);
                frameSpan->setAttribute("event.type", type);
                frameSpan->setAttribute("error.code", static_cast<int64_t>(code));
            } else if (auto *span = frameSpan->getSpan()) {
                span->AddEvent(
                    "event.failed",
                    {{"error.code", static_cast<int64_t>(code)}, {"event.type", type}, {"event.failure.kind", kind}});
            }
        };

        while (true) {
            std::shared_ptr<Event> event;

            {
                std::unique_lock lock(eventQueueMutex); // Unlocks when it goes out of scope
                if (!eventScheduler->event_queue.empty() &&
                    eventScheduler->event_queue.top()->frameNumber <= frameCount.load(std::memory_order_relaxed)) {
                    event = eventScheduler->event_queue.top();
                    eventScheduler->event_queue.pop();
                } else {
                    break;
                }
            }

            // Run the event in a try/catch, in case something happens. I don't want one bad event
            // to bring down the system. I want it to log and keep on going.
            if (!event) {
                continue;
            }
            try {
                const auto result = event->execute();
                if (!result.isSuccess()) {
                    recordFailure(*event, "result", result.getError()->getCode());
                }
                if (metrics) {
                    metrics->incrementEventsProcessed();
                }
                eventsProcessedThisFrame++;
            } catch (const std::exception &e) {
                ++thrown;
                ++failures;
                critical("An unhandled exception was thrown on frame {}: {}", currentFrame, e.what());
                if (frameSpan) {
                    frameSpan->recordException(e);
                    if (failures == 1) {
                        const auto &failedEvent = *event;
                        frameSpan->setAttribute("event.type", typeid(failedEvent).name());
                        frameSpan->setAttribute("event.failure.kind", "exception");
                        frameSpan->setAttribute("error.message", std::string(e.what()));
                    }
                }
            } catch (...) {
                ++thrown;
                critical("An unknown error occurred on frame {}!", currentFrame);
                recordFailure(*event, "unknown_exception", ServerError::InternalError);
            }
        }

        // Add frame summary to span
        if (frameSpan) {
            frameSpan->setAttribute("events.processed", static_cast<int64_t>(eventsProcessedThisFrame));
            frameSpan->setAttribute("queue.size", static_cast<int64_t>(getQueueSize()));

            if (failures != 0) {
                frameSpan->setAttribute("events.failed", static_cast<int64_t>(failures));
                frameSpan->setAttribute("events.attempted", static_cast<int64_t>(eventsProcessedThisFrame + thrown));
            } else {
                frameSpan->setSuccess();
            }
        }

        // Figure out how much time we have until the next tick

        // If there's time left, wait.
        if (auto remaining_time = next_target_time - high_resolution_clock::now(); remaining_time > nanoseconds(0)) {
            // Sleep for the remaining time
            std::this_thread::sleep_for(remaining_time);
        }

        // Update the target time for the next iteration
        next_target_time += target_delta;
    }

    info("👋🏻 event loop stopped");
}

framenum_t EventLoop::getCurrentFrameNumber() const { return frameCount.load(std::memory_order_acquire); }

framenum_t EventLoop::getNextFrameNumber() const { return frameCount.load(std::memory_order_acquire) + 1; }

uint32_t EventLoop::getQueueSize() const {
    std::lock_guard lock(eventQueueMutex);
    return eventScheduler->event_queue.size();
}

void EventLoop::scheduleEvent(const std::shared_ptr<Event> &e) {
    if (!e) {
        warn("EventLoop: attempted to schedule null event");
        return;
    }
    std::lock_guard lock(eventQueueMutex);
    eventScheduler->event_queue.push(e);
}

} // namespace creatures