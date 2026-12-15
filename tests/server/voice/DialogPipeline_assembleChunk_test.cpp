#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "server/voice/DialogClient.h"
#include "server/voice/DialogPipeline.h"
#include "server/voice/GazeTrack.h"
#include "server/voice/SoundDataProcessor.h"

using creatures::voice::assembleChunk;
using creatures::voice::DialogClient;
using creatures::voice::DialogInput;
using creatures::voice::DialogResult;
using creatures::voice::ForcedAlignmentChar;
using creatures::voice::ForcedAlignmentResult;
using creatures::voice::ForcedAlignmentWord;

// These tests synthesize fake DialogResult + ForcedAlignmentResult to exercise
// the slice + mouth-shift logic without hitting any API. The key invariants
// the pipeline guarantees:
//
//  1. One perCreature entry per unique voice; PCM length == totalSamples.
//  2. A voice's PCM is non-zero in its own turns' time slots and zero where
//     other voices speak (silent isolation — the whole point of Path A).
//  3. Char timings get shifted from the original (raw v3) timeline onto the
//     tightened output timeline so the mouth tracks the audio that plays.
//
// Test strategy: build a synthetic chunk where each turn's audio is a
// distinct constant value (turn 1 = 1000, turn 2 = 2000, turn 3 = 3000) and
// the FA timing is well-spaced, then assert the constants land in the
// expected voice + position.

namespace {

constexpr uint32_t kSR = 48000;

/// Pack an int16_t mono PCM buffer into a uint8_t byte vector (LE).
std::vector<uint8_t> packPcm(const std::vector<int16_t> &samples) {
    std::vector<uint8_t> bytes(samples.size() * 2);
    for (std::size_t i = 0; i < samples.size(); ++i) {
        bytes[2 * i] = static_cast<uint8_t>(samples[i] & 0xFF);
        bytes[2 * i + 1] = static_cast<uint8_t>((samples[i] >> 8) & 0xFF);
    }
    return bytes;
}

/// Build a single-word turn region in the PCM buffer at [startSec, endSec)
/// filled with `value`. Outside the region the buffer keeps its prior content.
void fillRange(std::vector<int16_t> &pcm, double startSec, double endSec, int16_t value) {
    const auto a = static_cast<std::size_t>(std::llround(startSec * kSR));
    const auto b = static_cast<std::size_t>(std::llround(endSec * kSR));
    for (std::size_t i = a; i < b && i < pcm.size(); ++i) {
        pcm[i] = value;
    }
}

ForcedAlignmentWord word(std::string text, double s, double e) { return {std::move(text), s, e}; }
ForcedAlignmentChar charT(std::string text, double s, double e) { return {std::move(text), s, e}; }

} // namespace

TEST(AssembleChunk, RejectsEmptyTurns) {
    DialogResult dr;
    dr.audioData.resize(100); // even-sized
    ForcedAlignmentResult fa;
    fa.words = {word("hi", 0.0, 0.1)};
    fa.characters = {charT("h", 0.0, 0.05), charT("i", 0.05, 0.1)};
    auto r = assembleChunk({}, dr, fa, kSR);
    ASSERT_FALSE(r.isSuccess());
}

TEST(AssembleChunk, RejectsOddAudioBytes) {
    DialogResult dr;
    dr.audioData.resize(7); // not 2-byte aligned
    ForcedAlignmentResult fa;
    fa.words = {word("hi", 0.0, 0.1)};
    fa.characters = {charT("h", 0.0, 0.05), charT("i", 0.05, 0.1)};
    std::vector<DialogInput> turns{{"v", "hi"}};
    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_FALSE(r.isSuccess());
}

TEST(AssembleChunk, RejectsZeroSampleRate) {
    DialogResult dr;
    dr.audioData.resize(100);
    ForcedAlignmentResult fa;
    fa.words = {word("hi", 0.0, 0.1)};
    fa.characters = {charT("h", 0.0, 0.05), charT("i", 0.05, 0.1)};
    std::vector<DialogInput> turns{{"v", "hi"}};
    auto r = assembleChunk(turns, dr, fa, 0);
    ASSERT_FALSE(r.isSuccess());
}

TEST(AssembleChunk, RejectsTurnWithNoWordsAfterStripping) {
    DialogResult dr;
    dr.audioData.resize(100);
    ForcedAlignmentResult fa;
    fa.words = {word("a", 0.0, 0.1)};
    fa.characters = {charT("a", 0.0, 0.1)};
    // Tag-only text strips to nothing → 0 words → rejected.
    std::vector<DialogInput> turns{{"v", "[whispering]"}};
    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_FALSE(r.isSuccess());
}

TEST(AssembleChunk, ProducesOnePerCreaturePerUniqueVoiceInFirstSeenOrder) {
    // Three turns, voices A → B → A. Expect 2 perCreature entries with A first.
    //   turn 1 "X" at 0.0-1.0  (voice A)
    //   turn 2 "Y" at 1.5-2.5  (voice B)
    //   turn 3 "Z" at 3.0-4.0  (voice A)
    //
    // PCM buffer: 5 seconds at 48 kHz = 240000 samples.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);
    fillRange(pcm, 3.0, 4.0, 3000);

    DialogResult dr;
    dr.audioData = packPcm(pcm);
    dr.audioFormat = "pcm_48000";

    ForcedAlignmentResult fa;
    fa.words = {word("X", 0.0, 1.0), word("Y", 1.5, 2.5), word("Z", 3.0, 4.0)};
    // Joined transcript "X Y Z" → 5 characters (turn chars + space separators).
    fa.characters = {charT("X", 0.0, 1.0), charT(" ", 1.0, 1.5), charT("Y", 1.5, 2.5), charT(" ", 2.5, 3.0),
                     charT("Z", 3.0, 4.0)};

    std::vector<DialogInput> turns{{"voice-A", "X"}, {"voice-B", "Y"}, {"voice-A", "Z"}};
    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess()) << (r.getError() ? r.getError().value().getMessage() : "");
    const auto out = r.getValue().value();

    ASSERT_EQ(out.perCreature.size(), 2u) << "two unique voices in the scene";
    EXPECT_EQ(out.perCreature[0].voiceId, "voice-A");
    EXPECT_EQ(out.perCreature[1].voiceId, "voice-B");
    EXPECT_EQ(out.sampleRate, kSR);
    EXPECT_GT(out.totalSamples, 0u);
    EXPECT_EQ(out.perCreature[0].pcm.size(), out.totalSamples);
    EXPECT_EQ(out.perCreature[1].pcm.size(), out.totalSamples);
}

TEST(AssembleChunk, PerCreaturePcmIsolatesEachVoiceToItsOwnTurnsOnly) {
    // Same fixture as above. Verify isolation: voice-A has non-zero samples
    // somewhere in its turns (turn 1 region and turn 3 region on the tightened
    // timeline), zero outside; voice-B has non-zero only in turn 2's region.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);
    fillRange(pcm, 3.0, 4.0, 3000);

    DialogResult dr;
    dr.audioData = packPcm(pcm);
    ForcedAlignmentResult fa;
    fa.words = {word("X", 0.0, 1.0), word("Y", 1.5, 2.5), word("Z", 3.0, 4.0)};
    fa.characters = {charT("X", 0.0, 1.0), charT(" ", 1.0, 1.5), charT("Y", 1.5, 2.5), charT(" ", 2.5, 3.0),
                     charT("Z", 3.0, 4.0)};
    std::vector<DialogInput> turns{{"voice-A", "X"}, {"voice-B", "Y"}, {"voice-A", "Z"}};

    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess());
    const auto out = r.getValue().value();

    auto countNonZero = [](const std::vector<int16_t> &v) {
        std::size_t n = 0;
        for (auto s : v) {
            if (s != 0)
                ++n;
        }
        return n;
    };

    const auto aNonZero = countNonZero(out.perCreature[0].pcm);
    const auto bNonZero = countNonZero(out.perCreature[1].pcm);

    // Voice A speaks in turns 1 + 3 (total ~2 seconds of source audio + onset/
    // release pads). Voice B speaks in turn 2 only (~1 second).
    EXPECT_GT(aNonZero, kSR) << "voice-A should have >1s of non-zero samples";
    EXPECT_GT(bNonZero, kSR / 2) << "voice-B should have >0.5s of non-zero samples";

    // ISOLATION: at any sample index, only one of A/B can be non-zero (or both
    // zero in the inter-turn gaps). They never overlap, because each slice
    // writes into a single voice's lane and the gaps are silence on both.
    for (std::size_t i = 0; i < out.totalSamples; ++i) {
        const bool aLoud = out.perCreature[0].pcm[i] != 0;
        const bool bLoud = out.perCreature[1].pcm[i] != 0;
        ASSERT_FALSE(aLoud && bLoud) << "both voices loud at sample " << i;
    }
}

TEST(AssembleChunk, MouthTimingsAreShiftedOntoTheTightenedTimeline) {
    // Each turn's first char should land near (but not before) the start of
    // the assembled audio. The first turn lands at ~0 ms (modulo a small
    // PAD_IN offset). Later turns get shifted to the running position on the
    // tightened timeline — NOT their original v3 timeline positions.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);

    DialogResult dr;
    dr.audioData = packPcm(pcm);
    ForcedAlignmentResult fa;
    fa.words = {word("X", 0.0, 1.0), word("Y", 1.5, 2.5)};
    fa.characters = {charT("X", 0.0, 1.0), charT(" ", 1.0, 1.5), charT("Y", 1.5, 2.5)};
    std::vector<DialogInput> turns{{"voice-A", "X"}, {"voice-B", "Y"}};

    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess());
    const auto out = r.getValue().value();

    ASSERT_EQ(out.perCreature.size(), 2u);
    ASSERT_FALSE(out.perCreature[0].mouth.empty()) << "voice-A has a mouth char";
    ASSERT_FALSE(out.perCreature[1].mouth.empty()) << "voice-B has a mouth char";

    // The TIGHTENED total is shorter than the original ~2.5s (the inter-turn
    // gap is squeezed down to INTER_TURN_GAP_SECS = 0.12s vs the original
    // 0.5s). So voice-B's char start on the output timeline is well below
    // 1.5s — the original v3 time.
    const auto &bFirstChar = out.perCreature[1].mouth.front();
    EXPECT_LT(bFirstChar.startTimeMs, 1500.0) << "tightened timeline should shrink the gap";
    EXPECT_GE(bFirstChar.startTimeMs, 0.0) << "still non-negative";

    // Voice-A's first char starts near 0 — its original start was 0.0, the
    // PAD_IN before the first slice happens to ALSO start at sample 0 (lo
    // clamps to 0 for the first turn), so the shift to the tightened timeline
    // is small or zero. Just sanity-check non-negative.
    EXPECT_GE(out.perCreature[0].mouth.front().startTimeMs, 0.0);
}

TEST(AssembleChunk, HandlesElevenLabsInterleavedWhitespaceWordTokens) {
    // Regression: live testing on 2026-05-30 revealed that ElevenLabs forced-
    // alignment returns words[] with inter-word whitespace tokens interleaved
    // (a 4-word turn comes back as 7 entries: "Beaky," " " "are" " " "you"
    // " " "awake?"). assembleChunk must filter those out before counting,
    // matching show.py's `if w["text"].strip() != ""` pre-filter. Without
    // the filter the wordCursor advances past spaces and consumes the wrong
    // word entries, mis-bracketing turn audio.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);
    DialogResult dr;
    dr.audioData = packPcm(pcm);

    // Two turns, 2 words each, with interleaved space tokens (mimics real
    // ElevenLabs FA output shape).
    ForcedAlignmentResult fa;
    fa.words = {
        word("Beaky,", 0.0, 0.5), word(" ", 0.5, 0.55), word("hello", 0.55, 1.0),  word(" ", 1.0, 1.5),
        word("Hi", 1.5, 2.0),     word(" ", 2.0, 2.05), word("Mango.", 2.05, 2.5),
    };
    fa.characters = {charT("B", 0.0, 0.1),  charT("e", 0.1, 0.2),  charT("a", 0.2, 0.3),  charT("k", 0.3, 0.4),
                     charT("y", 0.4, 0.45), charT(",", 0.45, 0.5), charT(" ", 0.5, 0.55), charT("h", 0.55, 0.6),
                     charT("e", 0.6, 0.65), charT("l", 0.65, 0.7), charT("l", 0.7, 0.75), charT("o", 0.75, 1.0),
                     charT(" ", 1.0, 1.5), // inter-turn separator
                     charT("H", 1.5, 1.7),  charT("i", 1.7, 2.0),  charT(" ", 2.0, 2.05), charT("M", 2.05, 2.1),
                     charT("a", 2.1, 2.15), charT("n", 2.15, 2.2), charT("g", 2.2, 2.4),  charT("o", 2.4, 2.45),
                     charT(".", 2.45, 2.5)};
    std::vector<DialogInput> turns{{"voice-A", "Beaky, hello"}, {"voice-B", "Hi Mango."}};

    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess()) << (r.getError() ? r.getError().value().getMessage() : "");
    const auto out = r.getValue().value();
    ASSERT_EQ(out.perCreature.size(), 2u);

    // Voice-A's mouth should include the full first turn's chars ("Beaky,
    // hello" = 12 chars including the comma + space). If the word filter were
    // missing, the cursor math would mis-bracket and we'd skip chars or
    // grab the inter-turn separator into the wrong turn.
    ASSERT_EQ(out.perCreature[0].mouth.size(), 12u);
    ASSERT_EQ(out.perCreature[1].mouth.size(), 9u); // "Hi Mango."
}

TEST(AssembleChunk, WordTimingsAreCapturedAndShiftedLikeTheMouthTimings) {
    // #56 Part 2: per-creature word timings must be captured from the FA words
    // and shifted onto the tightened timeline by the SAME amount as the chars,
    // so a word start lines up with its first char.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);
    DialogResult dr;
    dr.audioData = packPcm(pcm);
    ForcedAlignmentResult fa;
    fa.words = {word("X", 0.0, 1.0), word("Y", 1.5, 2.5)};
    fa.characters = {charT("X", 0.0, 1.0), charT(" ", 1.0, 1.5), charT("Y", 1.5, 2.5)};
    std::vector<DialogInput> turns{{"voice-A", "X"}, {"voice-B", "Y"}};

    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess());
    const auto out = r.getValue().value();
    ASSERT_EQ(out.perCreature.size(), 2u);

    ASSERT_EQ(out.perCreature[0].words.size(), 1u);
    EXPECT_EQ(out.perCreature[0].words[0].word, "X");
    ASSERT_EQ(out.perCreature[1].words.size(), 1u);
    EXPECT_EQ(out.perCreature[1].words[0].word, "Y");

    // Voice-B's word Y was at 1.5s originally; on the tightened timeline the gap
    // shrinks so it lands earlier — same as the char shift.
    EXPECT_LT(out.perCreature[1].words[0].start, 1.5);
    EXPECT_GE(out.perCreature[1].words[0].start, 0.0);
    EXPECT_LT(out.perCreature[1].words[0].start, out.perCreature[1].words[0].end);

    // The word's start (seconds → ms) must match its first char's shifted start,
    // proving both got the identical tightened-timeline shift.
    EXPECT_NEAR(out.perCreature[1].words[0].start * 1000.0, out.perCreature[1].mouth.front().startTimeMs, 1.0);
}

TEST(AssembleChunk, WordCaptureFiltersInterleavedWhitespaceTokens) {
    // Same interleaved-whitespace fixture as the char test: word capture must
    // land only the real words, not the " " separator tokens.
    std::vector<int16_t> pcm(static_cast<std::size_t>(5.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    fillRange(pcm, 1.5, 2.5, 2000);
    DialogResult dr;
    dr.audioData = packPcm(pcm);
    ForcedAlignmentResult fa;
    fa.words = {
        word("Beaky,", 0.0, 0.5), word(" ", 0.5, 0.55), word("hello", 0.55, 1.0),  word(" ", 1.0, 1.5),
        word("Hi", 1.5, 2.0),     word(" ", 2.0, 2.05), word("Mango.", 2.05, 2.5),
    };
    fa.characters = {charT("B", 0.0, 0.1),  charT("e", 0.1, 0.2),  charT("a", 0.2, 0.3),  charT("k", 0.3, 0.4),
                     charT("y", 0.4, 0.45), charT(",", 0.45, 0.5), charT(" ", 0.5, 0.55), charT("h", 0.55, 0.6),
                     charT("e", 0.6, 0.65), charT("l", 0.65, 0.7), charT("l", 0.7, 0.75), charT("o", 0.75, 1.0),
                     charT(" ", 1.0, 1.5),  charT("H", 1.5, 1.7),  charT("i", 1.7, 2.0),  charT(" ", 2.0, 2.05),
                     charT("M", 2.05, 2.1), charT("a", 2.1, 2.15), charT("n", 2.15, 2.2), charT("g", 2.2, 2.4),
                     charT("o", 2.4, 2.45), charT(".", 2.45, 2.5)};
    std::vector<DialogInput> turns{{"voice-A", "Beaky, hello"}, {"voice-B", "Hi Mango."}};

    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(r.isSuccess());
    const auto out = r.getValue().value();
    ASSERT_EQ(out.perCreature.size(), 2u);

    ASSERT_EQ(out.perCreature[0].words.size(), 2u);
    EXPECT_EQ(out.perCreature[0].words[0].word, "Beaky,");
    EXPECT_EQ(out.perCreature[0].words[1].word, "hello");
    ASSERT_EQ(out.perCreature[1].words.size(), 2u);
    EXPECT_EQ(out.perCreature[1].words[0].word, "Hi");
    EXPECT_EQ(out.perCreature[1].words[1].word, "Mango.");
}

TEST(AssembleChunk, CountsUtf8CharactersAfterStrippingStyleTags) {
    const std::string text = "[grumble] I don’t care";
    const std::string stripped = DialogClient::stripTags(text);
    const auto offsets = DialogClient::utf8CodepointByteOffsets(stripped);

    std::vector<int16_t> pcm(static_cast<std::size_t>(1.0 * kSR), 0);
    DialogResult dr;
    dr.audioData = packPcm(pcm);

    ForcedAlignmentResult fa;
    fa.words = {word("I", 0.0, 0.1), word("don’t", 0.1, 0.2), word("care", 0.2, 0.3)};
    for (std::size_t i = 0; i + 1 < offsets.size(); ++i) {
        fa.characters.push_back(charT(stripped.substr(offsets[i], offsets[i + 1] - offsets[i]),
                                      static_cast<double>(i) * 0.01, static_cast<double>(i + 1) * 0.01));
    }

    const std::vector<DialogInput> turns{{"voice-A", text}};
    const auto result = assembleChunk(turns, dr, fa, kSR);
    ASSERT_TRUE(result.isSuccess()) << (result.getError() ? result.getError().value().getMessage() : "");
    ASSERT_EQ(result.getValue()->perCreature.size(), 1u);
    EXPECT_EQ(result.getValue()->perCreature[0].mouth.size(), DialogClient::utf8CodepointCount(stripped));
}

TEST(AssembleChunk, FailsCleanlyWhenForcedAlignmentRunsOutOfWords) {
    std::vector<int16_t> pcm(static_cast<std::size_t>(2.0 * kSR), 0);
    fillRange(pcm, 0.0, 1.0, 1000);
    DialogResult dr;
    dr.audioData = packPcm(pcm);

    ForcedAlignmentResult fa;
    fa.words = {word("only-one-word", 0.0, 1.0)};
    fa.characters = {charT("o", 0.0, 1.0)};
    // Two turns but FA only has one word total → must fail.
    std::vector<DialogInput> turns{{"v", "first"}, {"v", "second"}};
    auto r = assembleChunk(turns, dr, fa, kSR);
    ASSERT_FALSE(r.isSuccess());
    EXPECT_EQ(r.getError().value().getCode(), creatures::ServerError::InvalidData);
}

namespace {
std::vector<uint8_t> mouthBytes(const std::vector<creatures::RhubarbMouthCue> &cues, std::size_t frames) {
    creatures::RhubarbSoundData sound{{"", frames * 0.02}, cues};
    return creatures::SoundDataProcessor{}.processSoundData(sound, 20, frames);
}

void checkReturningSpeaker(bool punctuated, bool splitChunks) {
    using namespace creatures::voice;
    const std::string first = punctuated ? "service." : "service";
    const std::vector<DialogInput> turns{{"A", first}, {"B", "Fillmore"}, {"A", "you"}};
    std::vector<DialogAssembled> chunks;
    const std::size_t count = splitChunks ? 1 : turns.size();
    for (std::size_t offset = 0; offset < turns.size(); offset += count) {
        std::vector<DialogInput> inputs(turns.begin() + offset, turns.begin() + offset + count);
        std::vector<int16_t> pcm(count * kSR, 0);
        ForcedAlignmentResult alignment;
        for (std::size_t i = 0; i < count; ++i) {
            const auto &text = inputs[i].text;
            const double start = i + 0.1;
            const double end = i + 0.7;
            fillRange(pcm, start, end, 1000 * (offset + i + 1));
            alignment.words.push_back(word(text, start, end));
            if (i > 0) {
                alignment.characters.push_back(charT(" ", start - 0.4, start));
            }
            for (std::size_t j = 0; j < text.size(); ++j) {
                const auto t = start + 0.6 * j / text.size();
                alignment.characters.push_back(charT(text.substr(j, 1), t, start + 0.6 * (j + 1) / text.size()));
            }
        }
        DialogResult dialog;
        dialog.audioData = packPcm(pcm);
        const auto chunk = assembleChunk(inputs, dialog, alignment, kSR);
        ASSERT_TRUE(chunk.isSuccess());
        chunks.push_back(chunk.getValue().value());
    }

    const auto result = concatChunks(chunks);
    ASSERT_TRUE(result.isSuccess());
    const auto scene = result.getValue().value();
    ASSERT_EQ(scene.perCreature.size(), 2u);
    const auto &a = scene.perCreature[0];
    const auto &b = scene.perCreature[1];
    ASSERT_EQ(a.words.size(), 2u);
    ASSERT_EQ(b.words.size(), 1u);
    EXPECT_EQ(a.words.front().word, first);
    EXPECT_EQ(a.words.back().word, "you");
    EXPECT_NEAR(a.words.front().start, 0.08, 1e-6);
    EXPECT_NEAR(a.words.front().end, 0.68, 1e-6);
    const double middle = b.words.front().start + 0.3;
    EXPECT_EQ(a.pcm[std::lround(middle * kSR)], 0);
    EXPECT_EQ(b.pcm[std::lround(middle * kSR)], 2000);
    EXPECT_EQ(a.pcm[std::lround((a.words.back().start + 0.3) * kSR)], 3000);

    TextToViseme viseme;
    const auto cues = mouthCuesFor(a, viseme);
    ASSERT_TRUE(std::any_of(cues.begin(), cues.end(), [&](const auto &cue) {
        return cue.value == "X" && std::abs(cue.end - a.words.back().start) < 1e-6 &&
               cue.start <= a.words.front().end + 1e-6;
    }));
    const auto frames = scene.totalSamples / (kSR / 50);
    const auto aBytes = mouthBytes(cues, frames);
    const auto bBytes = mouthBytes(mouthCuesFor(b, viseme), frames);
    EXPECT_TRUE(std::all_of(aBytes.begin() + 34, aBytes.begin() + std::lround(a.words.back().start * 50),
                            [](auto byte) { return byte == 0; }));
    const auto timeline = buildSpeakerTimeline({"A", "B"}, {aBytes, bBytes}, frames, speakerGapFrames(20));
    ASSERT_EQ(timeline.size(), 3u);
    EXPECT_EQ(timeline[0].creatureId, "A");
    EXPECT_EQ(timeline[1].creatureId, "B");
    EXPECT_EQ(timeline[2].creatureId, "A");
    EXPECT_NEAR(timeline[2].startFrame, a.words.back().start * 50, 1);
}
} // namespace

TEST(AssembleChunk, ReturningSpeakerRestsThroughOtherTurn) { checkReturningSpeaker(false, false); }
TEST(AssembleChunk, PunctuatedTurnStillRests) { checkReturningSpeaker(true, false); }
TEST(ConcatChunks, ReturningSpeakerRestsThroughAbsentChunk) { checkReturningSpeaker(false, true); }

TEST(DialogRepair, RestoresMissingRestAndGazeWithoutChangingOtherShapes) {
    using namespace creatures::voice;
    // #293, Mango's "service" and "you" with another speaker in between.
    DialogPerCreature lane;
    lane.words = {{"Sunday", 4.76, 5.08}, {"service", 5.18, 5.68}, {"you", 20.9, 20.96}};
    lane.mouthCues = {{{4.76, 5.08, "F"}, {5.08, 5.18, "X"}, {5.18, 13.0, "E"}, {13.0, 20.96, "B"}}};
    const TextToViseme viseme;
    ASSERT_EQ(repairJoinedWords(*lane.mouthCues, lane.words, 24, viseme), DialogRepairStatus::Repaired);
    auto fixed = mouthCuesFor(lane, viseme);
    ASSERT_FALSE(fixed.empty());
    EXPECT_EQ(fixed.front().value, "F");
    EXPECT_EQ(repairJoinedWords(fixed, lane.words, 24, viseme), DialogRepairStatus::Unchanged);
    const auto a = mouthBytes(fixed, 1200);
    const auto b = mouthBytes({{6.1, 11.32, "E"}}, 1200);
    EXPECT_NE(a[270], 0);
    EXPECT_TRUE(std::all_of(a.begin() + 284, a.begin() + 1045, [](auto byte) { return byte == 0; }));
    EXPECT_NE(a[1046], 0);

    const auto timeline = buildSpeakerTimeline({"A", "B"}, {a, b}, 1200, speakerGapFrames(20));
    ASSERT_EQ(timeline.size(), 3u);
    EXPECT_EQ(timeline.back().creatureId, "A");
    EXPECT_EQ(timeline.back().startFrame, 1045u);

    GazeGeometry listener, left, right;
    listener.creatureId = "listener";
    listener.pan = ResolvedGazeAxis{0, -60, 60};
    left.creatureId = "A";
    left.x = -1;
    left.z = 1;
    right.creatureId = "B";
    right.x = 1;
    right.z = 1;
    GazeOptions options;
    options.ignoreTurnChance = 0;
    std::mt19937 rng(293);
    const auto gaze = buildGazeTrack(listener, {left, right}, timeline, 1200, 20, rng, options);
    ASSERT_EQ(gaze.panBytes.size(), 1200u);
    EXPECT_LT(gaze.panBytes[400], 128);
    EXPECT_GT(gaze.panBytes[1100], 128);
}

TEST(DialogRepair, LeavesIntactOrUnverifiableCuesAlone) {
    using namespace creatures::voice;
    const TextToViseme viseme;
    const std::vector<DialogWordTiming> words{{"one", 0, 0.3}, {"two", 2, 2.3}};
    std::vector<creatures::RhubarbMouthCue> cues{{0, 0.3, "B"}, {2, 2.3, "D"}};
    EXPECT_EQ(repairJoinedWords(cues, words, 2.3, viseme), DialogRepairStatus::Unchanged);
    cues.insert(cues.begin() + 1, {0.3, 2, "X"});
    EXPECT_EQ(repairJoinedWords(cues, words, 2.3, viseme), DialogRepairStatus::Unchanged);
    cues = {{0, 2.3, "B"}};
    EXPECT_EQ(repairJoinedWords(cues, {}, 2.3, viseme), DialogRepairStatus::Unverified);
    EXPECT_EQ(repairJoinedWords(cues, {{"one.", 0, 0.3}, words.back()}, 2.3, viseme), DialogRepairStatus::Unchanged);
    EXPECT_EQ(repairJoinedWords(cues, {words.front(), {"two", 2, 1e100}}, 2.3, viseme), DialogRepairStatus::Unverified);
    EXPECT_EQ(repairJoinedWords(cues, {words.back(), words.front()}, 2.3, viseme), DialogRepairStatus::Unverified);
    ASSERT_EQ(cues.size(), 1u);
    EXPECT_EQ(cues.front().value, "B");
}

TEST(DialogRepair, RepairsAdjacentAndSeparateJoinsAcrossMergedCueEdges) {
    using namespace creatures::voice;
    std::vector<creatures::RhubarbMouthCue> cues{{0, 5.5, "D"}};
    const std::vector<DialogWordTiming> words{
        {"one", 0.1, 0.4}, {"two", 1, 1.4}, {"three", 2, 2.4}, {"four", 2.41, 2.8}, {"five", 5, 5.4}};
    const TextToViseme viseme;
    ASSERT_EQ(repairJoinedWords(cues, words, 5.5, viseme), DialogRepairStatus::Repaired);
    const auto bytes = mouthBytes(cues, 275);
    EXPECT_EQ(bytes[0], 255);
    EXPECT_EQ(bytes[35], 0);
    EXPECT_NE(bytes[60], 0);
    EXPECT_EQ(bytes[80], 0);
    EXPECT_NE(bytes[110], 0);
    EXPECT_EQ(bytes[200], 0);
    EXPECT_NE(bytes[260], 0);
    EXPECT_EQ(bytes.back(), 255);
    EXPECT_EQ(repairJoinedWords(cues, words, 5.5, viseme), DialogRepairStatus::Unchanged);
}

TEST(AssembleChunk, ShortInterruptionReturnsGazeToTheFirstSpeaker) {
    using namespace creatures::voice;
    const std::vector<DialogInput> turns{{"A", "a"}, {"B", "I"}, {"A", "back"}};
    DialogResult dialog;
    dialog.audioData.resize(kSR * 2 * 4);
    ForcedAlignmentResult fa;
    fa.words = {{"a", 0, 0.5}, {"I", 0.5, 0.6}, {"back", 0.6, 3.4}};
    fa.characters = {{"a", 0, 0.5},   {" ", 0.5, 0.5}, {"I", 0.5, 0.6}, {" ", 0.6, 0.6},
                     {"b", 0.6, 1.3}, {"a", 1.3, 2},   {"c", 2, 2.7},   {"k", 2.7, 3.4}};
    auto result = assembleChunk(turns, dialog, fa);
    ASSERT_TRUE(result.isSuccess());
    const auto scene = result.getValue().value();
    ASSERT_EQ(scene.perCreature.size(), 2u);
    const auto frames = scene.totalSamples / (kSR / 50);
    const TextToViseme viseme;
    const auto a = mouthBytes(mouthCuesFor(scene.perCreature[0], viseme), frames);
    const auto b = mouthBytes(mouthCuesFor(scene.perCreature[1], viseme), frames);
    // 120 ms gap + a 100 ms reply + 120 ms gap is shorter than the normal pause tolerance.
    const auto timeline = buildSpeakerTimeline({"A", "B"}, {a, b}, frames, speakerGapFrames(20));
    ASSERT_EQ(timeline.size(), 3u);
    EXPECT_EQ(timeline[0].endFrame, 25u);
    EXPECT_EQ(timeline[1].creatureId, "B");
    EXPECT_EQ(timeline[2].creatureId, "A");
    EXPECT_EQ(timeline[2].startFrame, 42u);
    GazeGeometry listener, left, right;
    listener.creatureId = "listener";
    listener.pan = ResolvedGazeAxis{0, -60, 60};
    left.creatureId = "A";
    left.x = -1;
    left.z = 1;
    right.creatureId = "B";
    right.x = 1;
    right.z = 1;
    GazeOptions options;
    options.ignoreTurnChance = 0;
    std::mt19937 rng(293);
    auto gaze = buildGazeTrack(listener, {left, right}, timeline, frames, 20, rng, options);
    ASSERT_GT(gaze.panBytes.size(), 110u);
    EXPECT_GT(gaze.panBytes[110], 128);
}

TEST(DialogRepair, RejectsInvalidShapeBeforeSplitting) {
    using namespace creatures::voice;
    const std::vector<DialogWordTiming> words{
        {"one", 0, 0.2}, {"two", 0.4, 0.5}, {"three", 0.51, 0.6}, {"four", 0.9, 1}};
    for (const auto &shape : std::vector<std::string>{"", "G", "XX", std::string(4096, 'B')}) {
        std::vector<creatures::RhubarbMouthCue> cues{{0, 1, shape}};
        EXPECT_EQ(repairJoinedWords(cues, words, 1, TextToViseme{}), DialogRepairStatus::Unverified);
        ASSERT_EQ(cues.size(), 1u);
        EXPECT_EQ(cues.front().value, shape);
        const auto lane = savedDialogLane(1, {{1, "A", {{0, 1, shape}}}}, {{1, "A", words}});
        ASSERT_TRUE(lane.mouthCues);
        EXPECT_TRUE(lane.mouthCues->empty());
        EXPECT_EQ(lane.timingIssue, "invalid_cues");
    }
}

TEST(DialogRepair, BoundsTimesBeforeFrameConversion) {
    const double huge = std::numeric_limits<double>::max();
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();
    creatures::RhubarbSoundData sound{
        {"", 0.1}, {{-huge, 0.02, "A"}, {0.04, huge, "B"}, {huge, huge, "E"}, {nan, 0.1, "C"}, {0, inf, "D"}}};
    const creatures::SoundDataProcessor processor;
    EXPECT_EQ(processor.processSoundData(sound, 20, 5), (std::vector<uint8_t>{5, 0, 180, 180, 180}));
    EXPECT_EQ(processor.processSoundData(sound, 0, 5), std::vector<uint8_t>(5, 0));
    EXPECT_TRUE(processor.processSoundData(sound, 20, 0).empty());
}
