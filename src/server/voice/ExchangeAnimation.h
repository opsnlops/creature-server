#pragma once

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "model/AdHocExchange.h"
#include "model/Animation.h"
#include "server/voice/PcmWavWriter.h"
#include "util/Result.h"

// Rebuilding a finished exchange's whole-exchange animation (issue #289).
//
// Since #289 every streaming session publishes one ad-hoc animation for the
// whole exchange at /finish, whose sound_file is the stitched WAV, and records
// its id on the exchange. Exchanges finished before that have no such
// animation, but their per-sentence ad-hoc animations and the stitched WAV
// are enough to build it after the fact, the same way /finish does.
namespace creatures::voice {

/// Where sentence `index` (1-based, as in AdHocExchangePart::index) of an
/// exchange sat on disk before stitching: `s<index>.wav` next to the
/// stitched WAV, exactly as StreamingAdHocSession::finish() stitched it.
std::filesystem::path exchangePartWavPath(const std::filesystem::path &stitchedWav, uint32_t index);

/// How many sample frames each part occupies in the stitched WAV.
///
/// Exact when every part's own WAV is still readable, matches the stitched
/// WAV's format and the lengths add up to the stitched total. Otherwise it
/// falls back to the parts' recorded duration_ms (each a floor of the true
/// length), giving the last part whatever the stitched total leaves, so the
/// animation still ends exactly where the WAV ends and no boundary is off by
/// more than a millisecond per earlier part.
///
/// InvalidData when there are no parts, or the recorded durations add up to
/// more than the stitched WAV holds.
Result<std::vector<uint64_t>> exchangePartSamples(const std::vector<std::filesystem::path> &partWavs,
                                                  const std::vector<uint64_t> &partDurationsMs,
                                                  const WavAudioInfo &stitched);

/// Build the whole-exchange animation from the exchange's per-sentence ad-hoc
/// animations (in part order) and each part's sample count, timed against the
/// stitched WAV with concatTurnTracks so motion lines up with that WAV.
///
/// The result copies the first part's metadata (its base animation's
/// provenance) and takes the exchange's title, transcript and stitched WAV.
///
/// InvalidData when the counts disagree, there are no parts, the parts do not
/// share one non-zero frame rate, or concatTurnTracks refuses them.
Result<creatures::Animation> buildExchangeAnimation(const creatures::AdHocExchange &exchange,
                                                    const std::vector<creatures::Animation> &partAnimations,
                                                    const std::vector<uint64_t> &partSamples, uint32_t sampleRate,
                                                    const std::string &animationId);

} // namespace creatures::voice
