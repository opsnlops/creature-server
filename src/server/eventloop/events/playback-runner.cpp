//
// playback-runner.cpp
// Cooperative animation playback runner event
//

#include "types.h"

#include <algorithm>
#include <limits>
#include <memory>

#include "spdlog/spdlog.h"
#include <fmt/format.h>

#include "model/DmxFixture.h"
#include "server/animation/PlaybackSession.h"
#include "server/animation/SessionManager.h"
#include "server/audio/AudioTransport.h"
#include "server/config.h"
#include "server/creature-server.h"
#include "server/database.h"
#include "server/eventloop/eventloop.h"
#include "server/gpio/gpio.h"
#include "server/runtime/Activity.h"
#include "server/ws/service/CreatureService.h"
#include "util/ObservabilityManager.h"
#include "util/cache.h"
#include "util/helpers.h"

namespace creatures {

namespace {
constexpr double PLAYBACK_RUNNER_TRACE_SAMPLING = 0.0005; // 0.05% sampling rate

framenum_t frameStepForMs(uint32_t msPerFrame) {
    auto frames = msPerFrame / EVENT_LOOP_PERIOD_MS;
    return std::max<framenum_t>(1, static_cast<framenum_t>(frames));
}
} // namespace

extern std::shared_ptr<Database> db;
extern std::shared_ptr<EventLoop> eventLoop;
extern std::shared_ptr<GPIO> gpioPins;
extern std::shared_ptr<ObservabilityManager> observability;
extern std::shared_ptr<ObjectCache<creatureId_t, Creature>> creatureCache;
extern std::shared_ptr<ObjectCache<fixtureId_t, DmxFixture>> fixtureCache;
extern std::shared_ptr<ObjectCache<fixtureId_t, universe_t>> fixtureUniverseMap;
extern std::shared_ptr<SessionManager> sessionManager;

PlaybackRunnerEvent::PlaybackRunnerEvent(framenum_t frameNumber, std::shared_ptr<PlaybackSession> session)
    : EventBase(frameNumber), session_(session) {}

Result<framenum_t> PlaybackRunnerEvent::executeImpl() {
    if (!session_) {
        std::string errorMsg = "PlaybackRunnerEvent has no session";
        error(errorMsg);
        return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
    }

    if (!eventLoop) {
        std::string errorMsg = "PlaybackRunnerEvent missing event loop";
        error(errorMsg);
        return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
    }

    std::shared_ptr<SamplingSpan> runnerSpan = nullptr;
    if (observability) {
        if (auto parentSpan = session_->getSpan()) {
            runnerSpan = observability->createSamplingSpan("playback_runner.execute", parentSpan,
                                                           PLAYBACK_RUNNER_TRACE_SAMPLING);
        } else {
            runnerSpan = observability->createSamplingSpan("playback_runner.execute", PLAYBACK_RUNNER_TRACE_SAMPLING);
        }
    }

    if (runnerSpan) {
        runnerSpan->setAttribute("runner.frame", static_cast<int64_t>(this->frameNumber));
        runnerSpan->setAttribute("session.animation_id", session_->getAnimation().id);
        runnerSpan->setAttribute("session.universe", static_cast<int64_t>(session_->getUniverse()));
        runnerSpan->setAttribute("session.id", session_->getSessionId());
    }

    // Defensive guard: idle sessions should target a single creature.
    if (!session_->isCancelled() && session_->getActivityReason() == creatures::runtime::ActivityReason::Idle) {
        const auto &creatureIds = session_->getCreatureIds();
        if (creatureIds.size() != 1) {
            warn("PlaybackRunnerEvent: idle session {} targets {} creatures; cancelling", session_->getSessionId(),
                 creatureIds.size());
            session_->cancel();
        }
    }

    // Check if session has been cancelled
    if (session_->isCancelled()) {
        completeCancelledSession();

        if (runnerSpan) {
            runnerSpan->setAttribute("runner.cancelled", true);
            runnerSpan->setSuccess();
        }

        return Result{this->frameNumber};
    }

    // Invoke onStart callback on first execution
    session_->invokeOnStart();

    // Emit DMX frames for all tracks at current frame
    if (auto dmxResult = emitDmxFrames(runnerSpan); !dmxResult.isSuccess()) {
        error("Failed to emit DMX frames: {}", dmxResult.getError()->getMessage());
        if (runnerSpan) {
            runnerSpan->setError(dmxResult.getError()->getMessage());
        }

        // Returning without unwinding used to leave the session registered and
        // non-cancelled forever: idle never restarted, playlists stalled, and the
        // audio transport kept playing (issue #79). Fail exactly like a cancellation.
        session_->cancel();
        completeCancelledSession();
        return dmxResult;
    }

    // Dispatch audio if needed (RTP mode)
    if (auto audioTransport = session_->getAudioTransport();
        audioTransport && audioTransport->needsPerFrameDispatch()) {
        if (auto audioResult = audioTransport->dispatchNextChunk(this->frameNumber); !audioResult.isSuccess()) {
            if (audioTransport->hasTerminalFailure()) {
                // The RTP circuit breaker terminated this session's output
                // generation; audio cannot resume. Fail exactly like a
                // cancellation (the issue #79 unwind) so clients see Stopped
                // instead of a successful Idle completion (issue #97).
                error("Audio output failed terminally: {}", audioResult.getError()->getMessage());
                if (runnerSpan) {
                    runnerSpan->setError(audioResult.getError()->getMessage());
                }
                session_->cancel();
                completeCancelledSession();
                return audioResult;
            }
            warn("Audio dispatch failed: {}", audioResult.getError()->getMessage());
            // Non-fatal - continue playback
        }
    }

    // Complete only after both motion and timestamped audio have finished.
    if (areAllTracksFinished()) {
        // A transport can be "finished" because its output died (e.g. the
        // breaker tripped before the first dispatch, in start()). Never report
        // that as natural completion (issue #97).
        if (const auto audioTransport = session_->getAudioTransport();
            audioTransport && audioTransport->hasTerminalFailure()) {
            const std::string errorMsg = "Playback ended because its audio output failed terminally";
            error("{} (session {})", errorMsg, session_->getSessionId());
            if (runnerSpan) {
                runnerSpan->setError(errorMsg);
            }
            session_->cancel();
            completeCancelledSession();
            return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
        }
        if (!session_->markFinished()) {
            // Another runner already completed this session (issue #85).
            if (runnerSpan) {
                runnerSpan->setAttribute("runner.completion_already_claimed", true);
                runnerSpan->setSuccess();
            }
            return Result{this->frameNumber};
        }

        debug("PlaybackRunnerEvent: motion and RTP audio finished, completing playback");

        // Perform teardown
        performTeardown();

        // Invoke finish callback
        session_->invokeOnFinish();

        // Mark runtime activity as idle for involved creatures —
        // but only if the onFinish callback didn't start a new session
        // (e.g., from the animation queue for chained ad-hoc speech)
        const auto &creatureIds = session_->getCreatureIds();

        // Check if a new active non-idle session was started by the callback
        bool newSessionStarted = false;
        if (creatures::sessionManager) {
            for (const auto &cid : creatureIds) {
                if (creatures::sessionManager->hasActiveNonIdleSessionForCreature(session_->getUniverse(), cid)) {
                    newSessionStarted = true;
                    break;
                }
            }
        }

        if (!newSessionStarted) {
            auto reason = session_->getActivityReason();
            ws::CreatureService::setActivityState(creatureIds, session_->getAnimation().id, reason,
                                                  creatures::runtime::ActivityState::Idle, session_->getSessionId(),
                                                  session_->getSpan(), session_->getActivityGeneration());

            if (reason != runtime::ActivityReason::Playlist) {
                for (const auto &creatureId : creatureIds) {
                    ws::CreatureService::startIdleIfNeeded(creatureId, session_->getSpan());
                }
            }
        } else {
            debug("PlaybackRunnerEvent: skipping idle — new session was started by onFinish callback");
        }

        if (runnerSpan) {
            runnerSpan->setAttribute("runner.completed_naturally", true);
            runnerSpan->setSuccess();
        }

        return Result{this->frameNumber};
    }

    // Calculate next frame number
    framenum_t nextFrame = calculateNextFrameNumber();

    // Schedule next runner event
    auto nextRunner = std::make_shared<PlaybackRunnerEvent>(nextFrame, session_);
    eventLoop->scheduleEvent(nextRunner);

    if (runnerSpan) {
        runnerSpan->setAttribute("runner.next_frame", static_cast<int64_t>(nextFrame));
        runnerSpan->setSuccess();
    }

    return Result<framenum_t>{this->frameNumber};
}

void PlaybackRunnerEvent::completeCancelledSession() {
    // A cancelled session is observed by at least two runners — the canceller's
    // immediate teardown runner and the already-scheduled next runner — so claim
    // completion exactly once (issue #85).
    if (!session_->markFinished()) {
        debug("PlaybackRunnerEvent: completion already ran for session {}", session_->getSessionId());
        return;
    }

    debug("PlaybackRunnerEvent detected cancellation, performing teardown");

    performTeardown();
    session_->invokeOnFinish();

    const auto &creatureIds = session_->getCreatureIds();
    if (!session_->isCancellationNotified()) {
        auto reason = creatures::runtime::ActivityReason::Cancelled;
        creatures::ws::CreatureService::setActivityState(
            creatureIds, session_->getAnimation().id, reason, creatures::runtime::ActivityState::Stopped,
            session_->getSessionId(), session_->getSpan(), session_->getActivityGeneration());
    }

    // Only restart idle loops for creatures that don't already have an
    // active session. This is critical: when interrupt() cancels multiple
    // sessions (e.g. Beaky idle + Mango idle) and schedules a Beaky-only
    // interrupt animation, Mango's idle should restart (she has no active
    // session), but Beaky's idle must NOT restart (it would cancel the
    // interrupt animation that just replaced it).
    if (creatures::sessionManager) {
        for (const auto &creatureId : creatureIds) {
            if (!creatures::sessionManager->hasActiveSessionForCreature(session_->getUniverse(), creatureId)) {
                ws::CreatureService::startIdleIfNeeded(creatureId, session_->getSpan());
            }
        }
    }
}

void PlaybackRunnerEvent::performTeardown() {
    if (!session_) {
        warn("PlaybackRunnerEvent teardown skipped: missing session");
        return;
    }

    debug("PlaybackRunnerEvent performing teardown for animation '{}'", session_->getAnimation().metadata.title);

    // NOTE: We do NOT send DMX blackout - creatures are left in their final state
    // This is intentional to avoid dangerous rapid state changes

    if (!eventLoop) {
        warn("PlaybackRunnerEvent teardown skipped: missing event loop");
    } else {
        // Turn off status light
        auto statusLightOff =
            std::make_shared<StatusLightEvent>(eventLoop->getNextFrameNumber(), StatusLight::Animation, false);
        eventLoop->scheduleEvent(statusLightOff);
    }

    // Stop audio if playing
    if (const auto audioTransport = session_->getAudioTransport()) {
        audioTransport->stop();
    }

    debug("PlaybackRunnerEvent teardown complete");
}

Result<framenum_t> PlaybackRunnerEvent::emitDmxFrames(std::shared_ptr<SamplingSpan> runnerSpan) {
    trace("emitDmxFrames called for frame {}", this->frameNumber);

    if (!creatureCache) {
        std::string errorMsg = "Creature cache unavailable during playback";
        error(errorMsg);
        return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
    }

    if (!db) {
        std::string errorMsg = "Database unavailable during playback";
        error(errorMsg);
        return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
    }

    if (!eventLoop) {
        std::string errorMsg = "Event loop unavailable during playback";
        error(errorMsg);
        return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
    }

    auto &trackStates = session_->getTrackStates();
    uint32_t framesEmitted = 0;

    // Emit DMX frames for any tracks ready to dispatch on this frame
    for (auto &trackState : trackStates) {
        // Check if this track is finished
        if (trackState.isFinished()) {
            continue;
        }

        // Check if we should dispatch on this frame
        if (this->frameNumber < trackState.nextDispatchFrame) {
            continue; // Not time yet for this track
        }

        uint16_t channelOffset = 0;
        universe_t targetUniverse = session_->getUniverse();
        std::string targetLabel; // for logging

        if (trackState.isFixtureTrack()) {
            // Fixture track — look up via fixtureCache and resolve its persisted universe via fixtureUniverseMap.
            // A fixture's universe is independent of the animation's session universe.
            if (!fixtureCache || !fixtureUniverseMap) {
                std::string errorMsg = "Fixture cache or universe map unavailable during playback";
                error(errorMsg);
                return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
            }

            std::shared_ptr<DmxFixture> fixture = fixtureCache->tryGet(trackState.fixtureId);
            if (!fixture) {
                debug("Fixture {} not in cache, fetching from database", trackState.fixtureId);
                auto fixtureResult = db->getFixture(trackState.fixtureId, session_->getSpan());
                if (!fixtureResult.isSuccess()) {
                    std::string errorMsg =
                        fmt::format("Fixture {} not found in database during playback", trackState.fixtureId);
                    error(errorMsg);
                    return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
                }
                fixture = std::make_shared<DmxFixture>(fixtureResult.getValue().value());
                fixtureCache->put(trackState.fixtureId, fixture);
            }

            // Single locked lookup — a concurrent DELETE /universe between contains/get
            // would have thrown std::out_of_range on the event-loop thread, which is fatal.
            const auto universePtr = fixtureUniverseMap->tryGet(trackState.fixtureId);
            if (!universePtr) {
                debug("Fixture {} has no universe assignment; skipping frame {}", trackState.fixtureId,
                      trackState.currentFrameIndex);
                if (runnerSpan) {
                    runnerSpan->setAttribute("track.kind", "fixture");
                    runnerSpan->setAttribute("fixture.id", trackState.fixtureId);
                    runnerSpan->setAttribute("fixture.frame_skipped", true);
                    runnerSpan->setAttribute("fixture.skip_reason", "no_assigned_universe");
                }
                // Advance anyway so the track eventually finishes; just skip emitting DMX.
                trackState.currentFrameIndex++;
                trackState.nextDispatchFrame = this->frameNumber + frameStepForMs(session_->getMsPerFrame());
                continue;
            }
            targetUniverse = *universePtr;
            channelOffset = fixture->channel_offset;
            targetLabel = fmt::format("fixture {} ({})", fixture->name, trackState.fixtureId);
            if (runnerSpan) {
                runnerSpan->setAttribute("track.kind", "fixture");
                runnerSpan->setAttribute("fixture.id", trackState.fixtureId);
                runnerSpan->setAttribute("fixture.name", fixture->name);
                runnerSpan->setAttribute("fixture.universe", static_cast<int64_t>(targetUniverse));
                runnerSpan->setAttribute("fixture.channel_offset", static_cast<int64_t>(channelOffset));
            }
        } else {
            // Creature track — original path. tryGet collapses contains+get
            // into a single locked section.
            std::shared_ptr<Creature> creature = creatureCache->tryGet(trackState.creatureId);

            if (!creature) {
                debug("Creature {} not in cache, fetching from database", trackState.creatureId);
                auto creatureResult = db->getCreature(trackState.creatureId, session_->getSpan());
                if (!creatureResult.isSuccess()) {
                    std::string errorMsg =
                        fmt::format("Creature {} not found in database during playback", trackState.creatureId);
                    error(errorMsg);
                    return Result<framenum_t>{ServerError(ServerError::InternalError, errorMsg)};
                }
                creature = std::make_shared<Creature>(creatureResult.getValue().value());
                creatureCache->put(trackState.creatureId, creature);
                debug("Cached creature {} for playback", trackState.creatureId);
            }

            channelOffset = creature->channel_offset;
            targetUniverse = session_->getUniverse();
            targetLabel = fmt::format("creature {} ({})", creature->name, trackState.creatureId);
            if (runnerSpan) {
                runnerSpan->setAttribute("track.kind", "creature");
                runnerSpan->setAttribute("creature.id", trackState.creatureId);
                runnerSpan->setAttribute("creature.name", creature->name);
                runnerSpan->setAttribute("creature.channel_offset", static_cast<int64_t>(channelOffset));
            }
        }

        // Create DMX event for this frame
        auto dmxEvent = std::make_shared<DMXEvent>(this->frameNumber);
        dmxEvent->universe = targetUniverse;
        dmxEvent->channelOffset = channelOffset;

        // Copy the decoded frame data
        const auto &frameData = trackState.decodedFrames[trackState.currentFrameIndex];
        dmxEvent->data.reserve(frameData.size());
        for (uint8_t byte : frameData) {
            dmxEvent->data.push_back(byte);
        }

        // Schedule the DMX event
        eventLoop->scheduleEvent(dmxEvent);

        trace("Emitted DMX frame {} for {} on universe {}", trackState.currentFrameIndex, targetLabel, targetUniverse);

        // Advance track state
        trackState.currentFrameIndex++;
        trackState.nextDispatchFrame = this->frameNumber + frameStepForMs(session_->getMsPerFrame());

        framesEmitted++;
    }

    trace("Emitted {} DMX frames for frame {}", framesEmitted, this->frameNumber);
    return Result<framenum_t>{this->frameNumber};
}

bool PlaybackRunnerEvent::areAllTracksFinished() const {
    const auto &trackStates = session_->getTrackStates();

    // If there are no tracks, we're finished
    if (trackStates.empty()) {
        return true;
    }

    // Check if all tracks have finished
    for (const auto &trackState : trackStates) {
        if (!trackState.isFinished()) {
            return false;
        }
    }

    // Fire-and-forget local transports retain their historical behavior: the
    // animation timeline owns completion. RTP is part of the cooperative
    // timeline, so do not truncate audio that extends beyond the last DMX frame.
    if (const auto audioTransport = session_->getAudioTransport();
        audioTransport && audioTransport->needsPerFrameDispatch() && !audioTransport->isFinished()) {
        return false;
    }

    return true;
}

framenum_t PlaybackRunnerEvent::calculateNextFrameNumber() const {
    framenum_t nextFrame = std::numeric_limits<framenum_t>::max();

    for (const auto &trackState : session_->getTrackStates()) {
        if (!trackState.isFinished()) {
            nextFrame = std::min(nextFrame, trackState.nextDispatchFrame);
        }
    }

    if (const auto audioTransport = session_->getAudioTransport(); audioTransport) {
        if (const auto nextAudioFrame = audioTransport->getNextDispatchFrame()) {
            nextFrame = std::min(nextFrame, *nextAudioFrame);
        }
    }

    // No unfinished source should reach this path, but keep the runner moving
    // forward defensively rather than rescheduling on the current frame.
    if (nextFrame == std::numeric_limits<framenum_t>::max()) {
        return this->frameNumber + 1;
    }
    return std::max(this->frameNumber + 1, nextFrame);
}

} // namespace creatures
