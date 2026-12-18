//
// PlaybackSession.cpp
// State container for cooperative animation playback
//

#include "PlaybackSession.h"

#include <algorithm>

#include <fmt/format.h>

#include "spdlog/spdlog.h"
#include "util/ObservabilityManager.h"
#include "util/helpers.h"

namespace creatures {

extern std::shared_ptr<ObservabilityManager> observability;

PlaybackSession::PlaybackSession(const Animation &animation, universe_t universe, framenum_t startingFrame,
                                 std::shared_ptr<OperationSpan> parentSpan)
    : animation_(animation), universe_(universe), startingFrame_(startingFrame), audioBuffer_(nullptr),
      audioTransport_(nullptr), cancelled_(false), onStart_(nullptr), onFinish_(nullptr), sessionSpan_(nullptr) {

    // Create observability span for this session
    if (observability) {
        if (parentSpan) {
            sessionSpan_ = observability->createChildOperationSpan("PlaybackSession", parentSpan);
        } else {
            sessionSpan_ = observability->createOperationSpan("PlaybackSession");
        }

        if (sessionSpan_) {
            sessionSpan_->setAttribute("session.id", sessionId_);
            sessionSpan_->setAttribute("session.animation_id", animation_.id);
            sessionSpan_->setAttribute("session.animation_title", animation_.metadata.title);
            sessionSpan_->setAttribute("session.universe", static_cast<int64_t>(universe_));
            sessionSpan_->setAttribute("session.starting_frame", static_cast<int64_t>(startingFrame_));
            sessionSpan_->setAttribute("session.tracks_count", static_cast<int64_t>(animation_.tracks.size()));
            sessionSpan_->setAttribute("session.ms_per_frame",
                                       static_cast<int64_t>(animation_.metadata.milliseconds_per_frame));
            sessionSpan_->setAttribute("session.scheduler_type", "cooperative");
        }
    }

    // Snapshot the ids this session drives (deduped, empties removed) so other threads
    // never need to walk the mutable track states — see getCreatureIds()/getFixtureIds().
    for (const auto &track : animation_.tracks) {
        if (!track.creature_id.empty() &&
            std::find(creatureIds_.begin(), creatureIds_.end(), track.creature_id) == creatureIds_.end()) {
            creatureIds_.push_back(track.creature_id);
        }
        if (!track.fixture_id.empty() &&
            std::find(fixtureIds_.begin(), fixtureIds_.end(), track.fixture_id) == fixtureIds_.end()) {
            fixtureIds_.push_back(track.fixture_id);
        }
    }

    // Decode all track frames upfront for fast playback
    trackStates_.reserve(animation_.tracks.size());
    uint64_t totalFramesDecoded = 0;

    bool decodeFailed = false;

    for (const auto &track : animation_.tracks) {
        TrackState state;
        state.creatureId = track.creature_id;
        state.fixtureId = track.fixture_id;
        state.currentFrameIndex = 0;
        state.nextDispatchFrame = startingFrame_;

        const std::string trackTarget = !track.fixture_id.empty() ? fmt::format("fixture {}", track.fixture_id)
                                                                  : fmt::format("creature {}", track.creature_id);

        // Decode all frames for this track
        state.decodedFrames.reserve(track.frames.size());
        for (const auto &frameData : track.frames) {
            try {
                state.decodedFrames.push_back(decodeBase64(frameData));
            } catch (const std::exception &ex) {
                std::string errorMsg = fmt::format("Failed to decode frame for {}: {}", trackTarget, ex.what());
                error(errorMsg);
                if (sessionSpan_) {
                    sessionSpan_->setError(errorMsg);
                }
                cancelled_.store(true);
                decodeFailed = true;
                break;
            } catch (...) {
                std::string errorMsg = fmt::format("Failed to decode frame for {}: unknown error", trackTarget);
                error(errorMsg);
                if (sessionSpan_) {
                    sessionSpan_->setError(errorMsg);
                }
                cancelled_.store(true);
                decodeFailed = true;
                break;
            }
        }

        if (decodeFailed) {
            break;
        }

        totalFramesDecoded += track.frames.size();
        trackStates_.push_back(std::move(state));

        trace("Decoded {} frames for {} in animation '{}'", track.frames.size(), trackTarget,
              animation_.metadata.title);
    }

    if (sessionSpan_) {
        sessionSpan_->setAttribute("session.total_frames_decoded", static_cast<int64_t>(totalFramesDecoded));
    }

    debug("Created PlaybackSession for animation '{}' on universe {} starting at frame {} ({} tracks, {} total frames)",
          animation_.metadata.title, universe_, startingFrame_, trackStates_.size(), totalFramesDecoded);
}

PlaybackSession::~PlaybackSession() {
    // Mark observability span as complete
    if (sessionSpan_) {
        if (cancelled_.load()) {
            // cancel() may run on another thread during RTP dispatch. Only
            // write buffered span attributes once that writer has finished.
            sessionSpan_->setAttribute("session.cancelled", true);
            sessionSpan_->setAttribute("session.completion_reason", "cancelled");
        } else {
            sessionSpan_->setAttribute("session.completion_reason", "natural");
        }
        sessionSpan_->setSuccess();
    }

    debug("Destroyed PlaybackSession for animation '{}' on universe {}", animation_.metadata.title, universe_);
}

void PlaybackSession::cancel() {
    bool wasAlreadyCancelled = cancelled_.exchange(true);

    if (!wasAlreadyCancelled) {
        info("Cancelled PlaybackSession for animation '{}' on universe {}", animation_.metadata.title, universe_);

    } else {
        debug("PlaybackSession for animation '{}' was already cancelled", animation_.metadata.title);
    }
}

void PlaybackSession::setStartingFrame(framenum_t frame) {
    startingFrame_ = frame;

    // Update all track states to dispatch at the new starting frame
    for (auto &trackState : trackStates_) {
        trackState.nextDispatchFrame = frame;
    }

    debug("Updated starting frame to {} for animation '{}' on universe {}", frame, animation_.metadata.title,
          universe_);
}

} // namespace creatures
