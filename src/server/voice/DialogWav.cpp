#include "DialogWav.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <limits>
#include <unordered_set>
#include <vector>

#include <fmt/format.h>

#include "server/config.h"
#include "server/namespace-stuffs.h"

namespace creatures {
extern std::shared_ptr<ObservabilityManager> observability;
}

namespace creatures::voice {

namespace {

/// Compile-time guarantee that the streaming-audio contract matches what we
/// hard-code as our output shape. If either constant ever changes this file
/// breaks fast at build time rather than silently writing a wrong-shape WAV.
static_assert(creatures::rtp::CHANNEL_COUNT == 17, "DialogWav writes a 17-channel WAV");
static_assert(creatures::rtp::SAMPLE_RATE == 48000, "DialogWav writes a 48 kHz WAV");

constexpr uint16_t kBitsPerSample = 16;
constexpr uint16_t kBytesPerSample = kBitsPerSample / 8;
constexpr uint16_t kWavFormatPCM = 1;
constexpr std::size_t kWavHeaderBytes = 44;
constexpr std::size_t kInterleaveBlockFrames = 4096;

/// Little-endian writers. WAV is always LE; macOS/Linux on x86_64 + arm64 are
/// LE too, so a plain write would work — but explicit byte writes keep this
/// correct on any host and document the on-disk format.
void writeU16LE(std::ostream &os, uint16_t v) {
    const std::array<char, 2> b{static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF)};
    os.write(b.data(), b.size());
}
void writeU32LE(std::ostream &os, uint32_t v) {
    const std::array<char, 4> b{static_cast<char>(v & 0xFF), static_cast<char>((v >> 8) & 0xFF),
                                static_cast<char>((v >> 16) & 0xFF), static_cast<char>((v >> 24) & 0xFF)};
    os.write(b.data(), b.size());
}

} // namespace

std::size_t dialogPlaybackSampleCount(const DialogAssembled &assembled, std::span<const int16_t> backgroundMusic) {
    return std::max(assembled.totalSamples, backgroundMusic.size());
}

Result<void> writeDialogWav(const DialogAssembled &assembled, const VoiceChannelMap &voiceToChannel,
                            const std::filesystem::path &outPath, std::shared_ptr<OperationSpan> parentSpan,
                            const WavProvenance *provenance, std::span<const int16_t> backgroundMusic) {
    const auto playbackSamples = dialogPlaybackSampleCount(assembled, backgroundMusic);
    auto span = creatures::observability
                    ? creatures::observability->createChildOperationSpan("DialogWav.writeDialogWav", parentSpan)
                    : nullptr;
    if (span) {
        span->setAttribute("wav.path", outPath.string());
        span->setAttribute("wav.voices", static_cast<int64_t>(assembled.perCreature.size()));
        span->setAttribute("wav.dialog_samples", static_cast<int64_t>(assembled.totalSamples));
        span->setAttribute("wav.show_samples", static_cast<int64_t>(playbackSamples));
        span->setAttribute("wav.total_samples", static_cast<int64_t>(playbackSamples));
        span->setAttribute("wav.sample_rate", static_cast<int64_t>(assembled.sampleRate));
        span->setAttribute("wav.bgm_samples", static_cast<int64_t>(backgroundMusic.size()));
    }

    // ---- Input validation.
    if (assembled.sampleRate != static_cast<uint32_t>(creatures::rtp::SAMPLE_RATE)) {
        std::string msg = fmt::format("writeDialogWav: sample rate {} is not the required {} Hz", assembled.sampleRate,
                                      creatures::rtp::SAMPLE_RATE);
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InvalidData, msg)};
    }
    if (assembled.totalSamples == 0) {
        std::string msg = "writeDialogWav: assembled scene has 0 samples";
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InvalidData, msg)};
    }
    if (assembled.perCreature.empty()) {
        std::string msg = "writeDialogWav: assembled scene has no voices";
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InvalidData, msg)};
    }

    // Resolve each voice → lane (0-based). Check lane is in [0, 17), and that
    // no two voices map to the same lane. A collision would silently clobber
    // one creature's audio, so it's a hard error.
    struct VoiceLane {
        std::size_t perCreatureIndex;
        uint8_t lane;
    };
    std::vector<VoiceLane> lanes;
    lanes.reserve(assembled.perCreature.size());
    std::unordered_set<uint16_t> usedChannels;
    for (std::size_t i = 0; i < assembled.perCreature.size(); ++i) {
        const auto &pc = assembled.perCreature[i];
        auto it = voiceToChannel.find(pc.voiceId);
        if (it == voiceToChannel.end()) {
            std::string msg =
                fmt::format("writeDialogWav: voice '{}' is in the scene but not in the channel map", pc.voiceId);
            error(msg);
            if (span)
                span->setError(msg);
            return Result<void>{ServerError(ServerError::InvalidData, msg)};
        }
        const uint16_t ch = it->second;
        if (ch < 1 || ch >= creatures::rtp::CHANNEL_COUNT) {
            std::string msg =
                fmt::format("writeDialogWav: voice '{}' has audio_channel {} (must be 1..{}; {} is BGM)", pc.voiceId,
                            ch, creatures::rtp::CHANNEL_COUNT - 1, creatures::rtp::CHANNEL_COUNT);
            error(msg);
            if (span)
                span->setError(msg);
            return Result<void>{ServerError(ServerError::InvalidData, msg)};
        }
        if (!usedChannels.insert(ch).second) {
            std::string msg =
                fmt::format("writeDialogWav: audio_channel {} is assigned to more than one voice in this scene", ch);
            error(msg);
            if (span)
                span->setError(msg);
            return Result<void>{ServerError(ServerError::InvalidData, msg)};
        }
        if (pc.pcm.size() != assembled.totalSamples) {
            std::string msg = fmt::format("writeDialogWav: voice '{}' PCM length {} != assembled totalSamples {}",
                                          pc.voiceId, pc.pcm.size(), assembled.totalSamples);
            error(msg);
            if (span)
                span->setError(msg);
            return Result<void>{ServerError(ServerError::InvalidData, msg)};
        }
        lanes.push_back({i, static_cast<uint8_t>(ch - 1)});
    }

    // WAV size-field cap: dataLen and the RIFF chunk size are 32-bit, so the
    // file (header + data) must fit in 2^32 bytes. Realistic dialog scenes are
    // well under this — a 5-minute 17-channel 48k S16 file is ~490 MiB — but
    // reject explicitly rather than silently truncate the size field.
    const std::uint64_t totalChannels = creatures::rtp::CHANNEL_COUNT;
    const std::uint64_t dataBytes64 = static_cast<std::uint64_t>(playbackSamples) * totalChannels * kBytesPerSample;
    if (dataBytes64 > std::numeric_limits<std::uint32_t>::max() - kWavHeaderBytes) {
        std::string msg = fmt::format(
            "writeDialogWav: output {} bytes exceeds the 4 GiB WAV size-field cap (scene too long)", dataBytes64);
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InvalidData, msg)};
    }
    const auto dataBytes = static_cast<std::uint32_t>(dataBytes64);

    // ---- Optional iXML provenance chunk (issue #47). Built up front so its
    // size can be folded into the RIFF container size. Appended after `data`;
    // every server-side reader honors the `data` size and ignores trailing
    // chunks. Check both limits before opening the destination so a render
    // cannot silently lose the timing needed for subsequent motion repairs.
    std::vector<uint8_t> ixmlChunk;
    if (provenance && !provenance->empty()) {
        // Emit a complete 17-track TRACK_LIST (one per interleaved channel) so
        // Wave Agent / DAWs show the per-lane names (#51 follow-up).
        const auto document = buildIxml(*provenance, creatures::rtp::CHANNEL_COUNT);
        if (span)
            span->setAttribute("wav.ixml_payload_bytes", static_cast<int64_t>(document.size()));
        if (document.size() > kMaxIxmlPayloadBytes) {
            const auto msg = fmt::format("Dialog iXML size {} exceeds the {} byte reader limit", document.size(),
                                         kMaxIxmlPayloadBytes);
            error(msg);
            recordSpanError(span, msg, "DialogMetadataTooLarge", ServerError::InvalidData);
            return ServerError(ServerError::InvalidData, msg);
        }
        ixmlChunk = makeIxmlChunk(document);
        const std::uint64_t withIxml = 36ull + dataBytes64 + ixmlChunk.size();
        if (withIxml > std::numeric_limits<std::uint32_t>::max()) {
            const auto msg =
                fmt::format("Dialog WAV with {}-byte iXML chunk exceeds the RIFF size limit", ixmlChunk.size());
            error(msg);
            recordSpanError(span, msg, "DialogWavTooLarge", ServerError::InvalidData);
            return ServerError(ServerError::InvalidData, msg);
        }
    }
    const auto riffChunkSize = static_cast<std::uint32_t>(36 + dataBytes + ixmlChunk.size());

    // ---- Write the file.
    std::ofstream out(outPath, std::ios::binary | std::ios::trunc);
    if (!out) {
        std::string msg = fmt::format("writeDialogWav: failed to open {} for writing", outPath.string());
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InternalError, msg)};
    }

    // Canonical 44-byte PCM WAV header. The RIFF size covers the fmt + data
    // chunks and any trailing iXML chunk.
    out.write("RIFF", 4);
    writeU32LE(out, riffChunkSize);
    out.write("WAVE", 4);
    out.write("fmt ", 4);
    writeU32LE(out, 16); // PCM fmt chunk size
    writeU16LE(out, kWavFormatPCM);
    writeU16LE(out, static_cast<std::uint16_t>(creatures::rtp::CHANNEL_COUNT));
    writeU32LE(out, static_cast<std::uint32_t>(creatures::rtp::SAMPLE_RATE));
    writeU32LE(out, static_cast<std::uint32_t>(creatures::rtp::SAMPLE_RATE) * creatures::rtp::CHANNEL_COUNT *
                        kBytesPerSample);                                                         // byte rate
    writeU16LE(out, static_cast<std::uint16_t>(creatures::rtp::CHANNEL_COUNT * kBytesPerSample)); // block align
    writeU16LE(out, kBitsPerSample);
    out.write("data", 4);
    writeU32LE(out, dataBytes);

    // Sample data — interleave in bounded blocks so a long show does not need
    // a nearly 1 GiB 17-channel buffer. int16_t is host-endian, and every
    // supported host is LE.
    static_assert(sizeof(int16_t) == 2, "int16_t is exactly 2 bytes");
    std::vector<int16_t> interleaved(kInterleaveBlockFrames * creatures::rtp::CHANNEL_COUNT, 0);
    for (std::size_t blockStart = 0; blockStart < playbackSamples; blockStart += kInterleaveBlockFrames) {
        const auto blockFrames = std::min(kInterleaveBlockFrames, playbackSamples - blockStart);
        const auto blockValues = blockFrames * creatures::rtp::CHANNEL_COUNT;
        std::fill_n(interleaved.begin(), blockValues, 0);

        if (blockStart < assembled.totalSamples) {
            const auto dialogFrames = std::min(blockFrames, assembled.totalSamples - blockStart);
            for (const auto &vl : lanes) {
                const auto &src = assembled.perCreature[vl.perCreatureIndex].pcm;
                for (std::size_t frame = 0; frame < dialogFrames; ++frame) {
                    interleaved[frame * creatures::rtp::CHANNEL_COUNT + vl.lane] = src[blockStart + frame];
                }
            }
        }

        if (blockStart < backgroundMusic.size()) {
            const auto musicFrames = std::min(blockFrames, backgroundMusic.size() - blockStart);
            for (std::size_t frame = 0; frame < musicFrames; ++frame) {
                interleaved[frame * creatures::rtp::CHANNEL_COUNT + (creatures::rtp::CHANNEL_COUNT - 1)] =
                    backgroundMusic[blockStart + frame];
            }
        }

        out.write(reinterpret_cast<const char *>(interleaved.data()),
                  static_cast<std::streamsize>(blockValues * sizeof(int16_t)));
        if (!out) {
            break;
        }
    }

    // Trailing iXML provenance chunk, if any (#47).
    if (!ixmlChunk.empty()) {
        out.write(reinterpret_cast<const char *>(ixmlChunk.data()), static_cast<std::streamsize>(ixmlChunk.size()));
    }

    out.flush();
    if (!out) {
        std::string msg = fmt::format("writeDialogWav: write or flush failed for {}", outPath.string());
        error(msg);
        if (span)
            span->setError(msg);
        return Result<void>{ServerError(ServerError::InternalError, msg)};
    }

    const double durationS = static_cast<double>(playbackSamples) / static_cast<double>(creatures::rtp::SAMPLE_RATE);
    info("writeDialogWav: wrote {} ({} samples, {} voices on lanes, {:.2f}s, {} bytes data)", outPath.string(),
         playbackSamples, lanes.size(), durationS, dataBytes);

    if (span) {
        span->setAttribute("wav.bytes", static_cast<int64_t>(kWavHeaderBytes + dataBytes + ixmlChunk.size()));
        span->setAttribute("wav.duration_s", durationS);
        span->setAttribute("wav.lanes_used", static_cast<int64_t>(lanes.size()));
        span->setAttribute("wav.bgm_present", !backgroundMusic.empty());
        span->setAttribute("wav.ixml_bytes", static_cast<int64_t>(ixmlChunk.size()));
        span->setSuccess();
    }
    return Result<void>{};
}

} // namespace creatures::voice
