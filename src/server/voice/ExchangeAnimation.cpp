#include "server/voice/ExchangeAnimation.h"

#include <fmt/format.h>

#include "server/voice/TurnConcat.h"

namespace creatures::voice {

std::filesystem::path exchangePartWavPath(const std::filesystem::path &stitchedWav, uint32_t index) {
    return stitchedWav.parent_path() / fmt::format("s{}.wav", index);
}

Result<std::vector<uint64_t>> exchangePartSamples(const std::vector<std::filesystem::path> &partWavs,
                                                  const std::vector<uint64_t> &partDurationsMs,
                                                  const WavAudioInfo &stitched) {
    if (partDurationsMs.empty() || partWavs.size() != partDurationsMs.size()) {
        return Result<std::vector<uint64_t>>{
            ServerError(ServerError::InvalidData, "exchange has no parts to time against its stitched WAV")};
    }
    const uint64_t total = stitched.sampleFrames();

    // Exact: each part's own WAV, as long as they really are what was stitched.
    std::vector<uint64_t> exact;
    exact.reserve(partWavs.size());
    uint64_t exactSum = 0;
    for (const auto &path : partWavs) {
        const auto info = readWavAudioInfo(path);
        if (!info.isSuccess())
            break;
        const auto part = info.getValue().value();
        if (part.channels != stitched.channels || part.sampleRate != stitched.sampleRate ||
            part.bitsPerSample != stitched.bitsPerSample)
            break;
        exact.push_back(part.sampleFrames());
        exactSum += part.sampleFrames();
    }
    if (exact.size() == partWavs.size() && exactSum == total)
        return Result<std::vector<uint64_t>>{exact};

    // Fallback: the recorded millisecond durations, last part takes the rest.
    std::vector<uint64_t> samples;
    samples.reserve(partDurationsMs.size());
    uint64_t sum = 0;
    for (std::size_t i = 0; i + 1 < partDurationsMs.size(); ++i) {
        const uint64_t partSamples = partDurationsMs[i] * stitched.sampleRate / 1000u;
        samples.push_back(partSamples);
        sum += partSamples;
    }
    if (sum > total) {
        return Result<std::vector<uint64_t>>{ServerError(
            ServerError::InvalidData,
            fmt::format("exchange parts add up to {} samples but its stitched WAV holds only {}", sum, total))};
    }
    samples.push_back(total - sum);
    return Result<std::vector<uint64_t>>{samples};
}

Result<creatures::Animation> buildExchangeAnimation(const creatures::AdHocExchange &exchange,
                                                    const std::vector<creatures::Animation> &partAnimations,
                                                    const std::vector<uint64_t> &partSamples, uint32_t sampleRate,
                                                    const std::string &animationId) {
    if (partAnimations.empty()) {
        return Result<creatures::Animation>{
            ServerError(ServerError::InvalidData, "exchange has no sentence animations to stitch")};
    }
    if (partAnimations.size() != exchange.parts.size() || partSamples.size() != exchange.parts.size()) {
        return Result<creatures::Animation>{
            ServerError(ServerError::InvalidData,
                        fmt::format("exchange has {} parts but {} sentence animations and {} part timings",
                                    exchange.parts.size(), partAnimations.size(), partSamples.size()))};
    }
    const uint32_t msPerFrame = partAnimations.front().metadata.milliseconds_per_frame;
    if (msPerFrame == 0) {
        return Result<creatures::Animation>{
            ServerError(ServerError::InvalidData, "exchange sentence animation has no frame rate")};
    }

    std::vector<TurnTrackPart> turnParts;
    turnParts.reserve(partAnimations.size());
    for (std::size_t i = 0; i < partAnimations.size(); ++i) {
        if (partAnimations[i].metadata.milliseconds_per_frame != msPerFrame) {
            return Result<creatures::Animation>{
                ServerError(ServerError::InvalidData,
                            fmt::format("exchange sentence {} runs at {} ms per frame, not {}", exchange.parts[i].index,
                                        partAnimations[i].metadata.milliseconds_per_frame, msPerFrame))};
        }
        turnParts.push_back({partAnimations[i].tracks, partSamples[i]});
    }

    auto concatenated = concatTurnTracks(turnParts, msPerFrame, sampleRate, animationId);
    if (!concatenated.isSuccess())
        return Result<creatures::Animation>{concatenated.getError().value()};
    auto stitched = concatenated.getValue().value();

    creatures::Animation animation;
    animation.metadata = partAnimations.front().metadata;
    animation.id = animationId;
    animation.metadata.animation_id = animationId;
    animation.metadata.title =
        exchange.title.empty() ? fmt::format("Exchange {}", exchange.session_id) : exchange.title;
    animation.metadata.sound_file = exchange.sound_file;
    animation.metadata.note = exchange.transcript;
    animation.metadata.number_of_frames = static_cast<uint32_t>(stitched.totalFrames);
    animation.metadata.milliseconds_per_frame = msPerFrame;
    animation.metadata.multitrack_audio = true;
    animation.tracks = std::move(stitched.tracks);
    return Result<creatures::Animation>{animation};
}

} // namespace creatures::voice
