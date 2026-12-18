#pragma once

#include <memory>
#include <optional>

#include "server/namespace-stuffs.h"
#include "server/runtime/Activity.h"
#include "util/Result.h"
#include "util/helpers.h"

namespace creatures {

class OperationSpan;

/**
 * Schedules an animation to be played on a given universe
 *
 * Playing an animation can be fairly complex. This function will
 * load the animation from the database, look up the creatures that
 * are suppose to do a thing, and then schedule the animation in the
 * event loop.
 *
 * @param startingFrame the frame number to start the animation on
 * @param animation the animation to play
 * @param universe the universe to play the animation on
 * @param reason activity reason (play|playlist|ad_hoc)
 * @return the last frame number of the animation
 */
Result<framenum_t>
scheduleAnimation(framenum_t startingFrame, const creatures::Animation &animation, universe_t universe,
                  creatures::runtime::ActivityReason reason = creatures::runtime::ActivityReason::Play,
                  std::optional<uint64_t> expectedPlaylistGeneration = std::nullopt,
                  const std::shared_ptr<OperationSpan> &idleParent = nullptr);

} // namespace creatures
