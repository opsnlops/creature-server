#include "DialogPipeline.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>

#include <fmt/format.h>

#include "server/namespace-stuffs.h"
#include "server/voice/IxmlTimedTokens.h"

namespace creatures::voice {

namespace {

// The transcript separator is consumed before slicing. Restore a boundary
// on the destination lane, even when other voices occupied the intervening
// turns or whole chunks. Time alone doesn't split a word in TextToViseme.
void appendTiming(DialogPerCreature &dst, const std::vector<TextToViseme::CharTiming> &chars,
                  const std::vector<DialogWordTiming> &words, double shiftSeconds) {
    const double shiftMs = shiftSeconds * 1000.0;
    if (!dst.mouth.empty() && !chars.empty()) {
        dst.mouth.push_back({' ', chars.front().startTimeMs + shiftMs, 0.0});
    }
    for (auto c : chars) {
        c.startTimeMs += shiftMs;
        dst.mouth.push_back(c);
    }
    for (const auto &w : words) {
        dst.words.push_back({w.word, w.start + shiftSeconds, w.end + shiftSeconds});
    }
}

bool validShape(const std::string &shape) {
    return shape.size() == 1 && ((shape[0] >= 'A' && shape[0] <= 'F') || shape[0] == 'X');
}

/// Split on runs of whitespace and count non-empty tokens. Matches Python's
/// `str.split()` with no argument — the same primitive show.py uses.
std::size_t countWords(const std::string &s) {
    std::size_t n = 0;
    bool inWord = false;
    const auto offsets = DialogClient::utf8CodepointByteOffsets(s);
    for (std::size_t i = 0; i + 1 < offsets.size(); ++i) {
        const auto codepoint = std::string_view(s).substr(offsets[i], offsets[i + 1] - offsets[i]);
        const bool ws = DialogClient::isUnicodeWhitespace(codepoint);
        if (!ws && !inWord) {
            ++n;
            inWord = true;
        } else if (ws) {
            inWord = false;
        }
    }
    return n;
}

} // namespace

DialogPerCreature savedDialogLane(uint16_t channel, const std::vector<DialogLipsyncTrack> &lipsync,
                                  const std::vector<DialogWordTrack> &alignment) {
    DialogPerCreature lane;
    lane.mouthCues.emplace();
    const auto matches = [channel](const auto &track) { return track.channel == channel; };
    const auto cues = std::find_if(lipsync.begin(), lipsync.end(), matches);
    const auto words = std::find_if(alignment.begin(), alignment.end(), matches);
    if (words == alignment.end()) {
        lane.timingIssue = "missing_words";
    } else if (std::any_of(words + 1, alignment.end(), matches)) {
        lane.timingIssue = "duplicate_words";
    } else if (words->words.empty()) {
        lane.timingIssue = "invalid_words";
    } else {
        lane.words = words->words;
    }

    if (cues == lipsync.end()) {
        lane.timingIssue = "missing_cues";
    } else if (std::any_of(cues + 1, lipsync.end(), matches)) {
        lane.timingIssue = "duplicate_cues";
    } else if (cues->cues.empty() || std::any_of(cues->cues.begin(), cues->cues.end(),
                                                 [](const auto &cue) { return !validShape(cue.shape); })) {
        lane.timingIssue = "invalid_cues";
    } else {
        lane.mouthCues->reserve(cues->cues.size());
        for (const auto &cue : cues->cues) {
            lane.mouthCues->push_back({cue.start, cue.end, cue.shape});
        }
    }
    return lane;
}

void DialogRepairSummary::skip(uint16_t channel, const std::string &reason) {
    ++checked;
    ++unverified;
    addOutcome(channel, reason);
}

void DialogRepairSummary::addOutcome(uint16_t channel, const std::string &reason) {
    const auto entry = fmt::format("{}{}={}", outcomes.empty() ? "" : ",", channel, reason);
    if (outcomes.size() + entry.size() <= 512)
        outcomes += entry;
}

void DialogRepairSummary::check(uint16_t channel, DialogPerCreature &lane, double duration,
                                const TextToViseme &viseme) {
    if (!lane.mouthCues)
        return; // fresh character alignment
    if (!lane.timingIssue.empty()) {
        skip(channel, lane.timingIssue);
        return;
    }
    const auto status = repairJoinedWords(*lane.mouthCues, lane.words, duration, viseme);
    if (status == DialogRepairStatus::Unverified) {
        skip(channel, "invalid_timing");
        return;
    }
    ++checked;
    if (status == DialogRepairStatus::Repaired) {
        ++repaired;
        addOutcome(channel, "repaired");
    }
}

void DialogRepairSummary::record(OperationSpan &span, const std::string &prefix) const {
    span.setAttribute(prefix + ".checked_lanes", checked);
    span.setAttribute(prefix + ".repaired_lanes", repaired);
    span.setAttribute(prefix + ".unverified_lanes", unverified);
    if (!outcomes.empty())
        span.setAttribute(prefix + ".channel_outcomes", outcomes);
}

DialogRepairStatus repairJoinedWords(std::vector<RhubarbMouthCue> &cues, const std::vector<DialogWordTiming> &words,
                                     double duration, const TextToViseme &viseme) {
    // Old renders (#293) have a continuous run of voiced cues spanning
    // an entire turn-sized gap. A pause in WORD_ALIGNMENT alone isn't a
    // defect. Preserve healthy cues, including implicit silence between cues.
    if (words.empty() || cues.empty() || !std::isfinite(duration)) {
        return DialogRepairStatus::Unverified;
    }
    // These are file inputs. Bound the phoneme expansion and require
    // ordered, in-range times before using them to replace existing cues.
    // A missing token separator can pack multiple words into one record.
    std::size_t bytes = 0;
    double previousEnd = 0;
    for (const auto &word : words) {
        bytes += word.word.size();
        if (word.word.empty() || word.word.size() > dialog_pipeline::MAX_CHARS_PER_CHUNK ||
            bytes > dialog_limits::kMaxForcedAlignmentTranscriptBytes || word.end > duration + kIxmlTimeTick ||
            !std::isfinite(word.start) || !std::isfinite(word.end) || word.start < previousEnd ||
            word.end <= word.start || countWords(word.word) != 1) {
            return DialogRepairStatus::Unverified;
        }
        previousEnd = word.end;
    }

    // Walk both ordered streams once. Coalesce consecutive joins, e.g. A
    // returning three times with one word per turn.
    std::vector<std::pair<std::size_t, std::size_t>> joins;
    std::size_t next = 1;
    // Phoneme subdivision can place adjacent endpoints a few ulps apart.
    constexpr double epsilon = 1e-9;
    double runStart = 0, runEnd = 0;
    for (const auto &cue : cues) {
        if (!validShape(cue.value) || !std::isfinite(cue.start) || !std::isfinite(cue.end) ||
            cue.start + epsilon < runEnd || cue.end < cue.start || cue.end > duration + kIxmlTimeTick) {
            return DialogRepairStatus::Unverified;
        }
        if (cue.value == "X") {
            runStart = cue.end;
        } else if (cue.start > runEnd + epsilon) {
            runStart = cue.start;
        }
        runEnd = cue.end;
        while (next < words.size() && words[next].start < runEnd) {
            const auto &left = words[next - 1];
            const auto &right = words[next];
            // iXML stores times rounded to milliseconds.
            if (runStart < left.end && TextToViseme::isWordCharacter(left.word.back()) &&
                TextToViseme::isWordCharacter(right.word.front()) &&
                right.start - left.end >= dialog_pipeline::INTER_TURN_GAP_SECS - kIxmlTimeTick) {
                if (!joins.empty() && joins.back().second == next - 1) {
                    joins.back().second = next;
                } else {
                    joins.emplace_back(next - 1, next);
                }
            }
            ++next;
        }
    }
    if (joins.empty()) {
        return DialogRepairStatus::Unchanged;
    }

    // Keep the original character-derived shapes outside the joined words.
    // A shape merged across an edge needs clipping on that side only.
    std::vector<RhubarbMouthCue> fixed;
    auto original = cues.begin();
    for (const auto &[first, last] : joins) {
        const double start = words[first].start, end = words[last].end;
        while (original != cues.end() && original->start < start) {
            fixed.push_back({original->start, std::min(original->end, start), original->value});
            if (original->end > start) {
                break;
            }
            ++original;
        }

        std::vector<TextToViseme::WordTiming> timings;
        for (auto i = first; i <= last; ++i) {
            timings.push_back({words[i].word, words[i].start, words[i].end});
        }
        for (const auto &cue : viseme.wordsToMouthCues(timings)) {
            if (cue.end > start) { // skip the converter's leading rest from time zero
                fixed.push_back(cue);
            }
        }
        while (original != cues.end() && original->end <= end) {
            ++original;
        }
        if (original != cues.end() && original->start < end) {
            original->start = end;
        }
    }
    fixed.insert(fixed.end(), original, cues.end());
    cues = std::move(fixed);
    return DialogRepairStatus::Repaired;
}

Result<std::vector<std::vector<DialogInput>>> chunkTurns(const std::vector<DialogInput> &turns, std::size_t maxChars) {
    if (turns.empty()) {
        return Result<std::vector<std::vector<DialogInput>>>{
            ServerError(ServerError::InvalidData, "chunkTurns requires at least one turn")};
    }
    if (maxChars == 0) {
        return Result<std::vector<std::vector<DialogInput>>>{
            ServerError(ServerError::InvalidData, "chunkTurns: maxChars must be > 0")};
    }

    std::vector<std::vector<DialogInput>> chunks;
    std::vector<DialogInput> current;
    std::size_t currentChars = 0;

    for (std::size_t i = 0; i < turns.size(); ++i) {
        const auto &t = turns[i];
        if (t.text.size() > maxChars) {
            // A single turn that exceeds the cap can't be split without losing
            // joint generation — the author needs to break it up themselves.
            return Result<std::vector<std::vector<DialogInput>>>{ServerError(
                ServerError::InvalidData,
                fmt::format("chunkTurns: turn {} is {} chars (max {}); split the text at a sentence boundary", i,
                            t.text.size(), maxChars))};
        }
        if (!current.empty() && currentChars + t.text.size() > maxChars) {
            chunks.push_back(std::move(current));
            current.clear();
            currentChars = 0;
        }
        currentChars += t.text.size();
        current.push_back(t);
    }
    if (!current.empty()) {
        chunks.push_back(std::move(current));
    }
    return chunks;
}

Result<DialogAssembled> assembleChunk(const std::vector<DialogInput> &turns, const DialogResult &dialog,
                                      const ForcedAlignmentResult &alignment, uint32_t sampleRate) {
    if (turns.empty()) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData, "assembleChunk requires at least one turn")};
    }
    if (dialog.audioData.empty()) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData, "assembleChunk requires non-empty dialog audio")};
    }
    if (dialog.audioData.size() % 2 != 0) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData,
                        "assembleChunk: dialog audio size is not 2-byte aligned (mono S16 PCM expected)")};
    }
    if (alignment.words.empty() || alignment.characters.empty()) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData, "assembleChunk: forced alignment has no words or characters")};
    }
    if (sampleRate == 0) {
        return Result<DialogAssembled>{ServerError(ServerError::InvalidData, "assembleChunk: sampleRate must be > 0")};
    }

    // PCM here is mono S16LE. On macOS / Linux that's the host byte order, so
    // memcpy of the byte buffer into an int16_t vector is the cheapest correct
    // way to get an aligned sample buffer to read from.
    const std::size_t srcSamples = dialog.audioData.size() / 2;
    std::vector<int16_t> src(srcSamples);
    std::memcpy(src.data(), dialog.audioData.data(), dialog.audioData.size());

    const auto srD = static_cast<double>(sampleRate);
    auto secsToSamples = [&](double t) -> std::ptrdiff_t {
        const std::ptrdiff_t r = static_cast<std::ptrdiff_t>(std::llround(t * srD));
        return std::clamp<std::ptrdiff_t>(r, 0, static_cast<std::ptrdiff_t>(srcSamples));
    };

    // ---- Step 1: walk turns; bind each to its FA word range (for time
    // boundaries) and FA char range (for mouth timing). Maintain a voice ↦
    // perCreature-index map as we go (first-seen order).
    struct TurnInfo {
        std::size_t voiceIndex;
        double startSecs;
        double endSecs;
        std::vector<TextToViseme::CharTiming> chars; // pre-shift (still on the ORIGINAL timeline)
        std::vector<DialogWordTiming> words;         // pre-shift words (ORIGINAL timeline, seconds)
    };
    std::vector<TurnInfo> turnInfos;
    turnInfos.reserve(turns.size());

    std::vector<std::string> voiceIds;
    std::unordered_map<std::string, std::size_t> voiceIndex;
    auto indexFor = [&](const std::string &vid) -> std::size_t {
        auto it = voiceIndex.find(vid);
        if (it != voiceIndex.end()) {
            return it->second;
        }
        const std::size_t idx = voiceIds.size();
        voiceIds.push_back(vid);
        voiceIndex.emplace(vid, idx);
        return idx;
    };

    // ElevenLabs forced-alignment returns words[] with the inter-word
    // whitespace tokens INTERLEAVED as separate entries (a 4-word turn comes
    // back as 7 entries: "Beaky," " " "are" " " "you" " " "awake?"). show.py
    // filters those out before consuming; do the same here so the wordCursor
    // math indexes real words.
    std::vector<const ForcedAlignmentWord *> spokenWords;
    spokenWords.reserve(alignment.words.size());
    for (const auto &w : alignment.words) {
        if (countWords(w.text) > 0) { // non-whitespace token
            spokenWords.push_back(&w);
        }
    }

    std::size_t wordCursor = 0;
    std::size_t charCursor = 0;
    for (std::size_t i = 0; i < turns.size(); ++i) {
        const auto &turn = turns[i];
        const std::string stripped = DialogClient::stripTags(turn.text);

        const std::size_t k = countWords(stripped);
        if (k == 0) {
            return Result<DialogAssembled>{ServerError(
                ServerError::InvalidData,
                fmt::format("assembleChunk: turn {} has no words after tag stripping: '{}'", i, turn.text))};
        }
        if (wordCursor + k > spokenWords.size()) {
            return Result<DialogAssembled>{ServerError(
                ServerError::InvalidData,
                fmt::format("assembleChunk: forced alignment ran out of words at turn {} (need {} more, have {})", i, k,
                            spokenWords.size() - wordCursor))};
        }
        const std::size_t wordBase = wordCursor;
        const auto &wFirst = *spokenWords[wordCursor];
        const auto &wLast = *spokenWords[wordCursor + k - 1];
        wordCursor += k;

        TurnInfo ti;
        ti.voiceIndex = indexFor(turn.voiceId);
        ti.startSecs = wFirst.startSeconds;
        ti.endSecs = wLast.endSeconds;

        // Keep this turn's words (ORIGINAL-timeline seconds) for the word-alignment
        // block; they get the same tightened-timeline shift as the chars in step 3.
        ti.words.reserve(k);
        for (std::size_t j = 0; j < k; ++j) {
            const auto &w = *spokenWords[wordBase + j];
            ti.words.push_back(DialogWordTiming{w.text, w.startSeconds, w.endSeconds});
        }

        // Forced alignment returns one entry per Unicode character. Do not use
        // std::string::size() here: it counts UTF-8 bytes, which over-runs the
        // alignment stream for text such as curly apostrophes or emoji.
        const std::size_t cn = DialogClient::utf8CodepointCount(stripped);
        if (charCursor + cn > alignment.characters.size()) {
            return Result<DialogAssembled>{
                ServerError(ServerError::InvalidData,
                            fmt::format("assembleChunk: forced alignment ran out of characters at turn {} "
                                        "(need {} more, have {})",
                                        i, cn, alignment.characters.size() - charCursor))};
        }
        ti.chars.reserve(cn);
        for (std::size_t c = 0; c < cn; ++c) {
            const auto &fc = alignment.characters[charCursor + c];
            TextToViseme::CharTiming ct{};
            ct.character = fc.text.empty() ? ' ' : fc.text[0];
            ct.startTimeMs = fc.startSeconds * 1000.0; // shift applied below, in step 2
            ct.durationMs = (fc.endSeconds - fc.startSeconds) * 1000.0;
            ti.chars.push_back(ct);
        }
        charCursor += cn;
        // Skip the single " " separator joining turns in the forced-alignment
        // transcript. show.py's exact rule.
        if (charCursor < alignment.characters.size()) {
            ++charCursor;
        }

        turnInfos.push_back(std::move(ti));
    }

    // Drift checks — warn but don't fail. show.py's same posture: a small
    // off-by-one means the mouth tracks slightly off in one turn, not a
    // pipeline crash.
    if (wordCursor != spokenWords.size()) {
        warn("assembleChunk: word cursor drift — consumed {} of {} spoken-word forced-alignment entries (raw "
             "alignment had {} tokens including whitespace)",
             wordCursor, spokenWords.size(), alignment.words.size());
    }
    if (charCursor != alignment.characters.size()) {
        warn("assembleChunk: char cursor drift — consumed {} of {} forced-alignment characters", charCursor,
             alignment.characters.size());
    }

    // ---- Step 2: slice. Per show.py: clamp each turn's slice to the midpoint
    // of its inter-turn gap (so we never grab the neighbor's audio), keep
    // PAD_IN onset + PAD_OUT release, apply linear ~8ms fade in/out to
    // de-click the cut.
    const std::ptrdiff_t padIn = static_cast<std::ptrdiff_t>(std::llround(dialog_pipeline::PAD_IN_SECS * srD));
    const std::ptrdiff_t padOut = static_cast<std::ptrdiff_t>(std::llround(dialog_pipeline::PAD_OUT_SECS * srD));
    const std::ptrdiff_t gap = static_cast<std::ptrdiff_t>(std::llround(dialog_pipeline::INTER_TURN_GAP_SECS * srD));
    const std::ptrdiff_t fade = static_cast<std::ptrdiff_t>(std::llround(dialog_pipeline::SEAM_FADE_SECS * srD));

    struct Slice {
        std::size_t voiceIndex;
        std::vector<int16_t> seg;
        std::ptrdiff_t origStart; // 'a' — needed to shift mouth timing later
        std::vector<TextToViseme::CharTiming> chars;
        std::vector<DialogWordTiming> words;
    };
    std::vector<Slice> slices;
    slices.reserve(turnInfos.size());

    for (std::size_t i = 0; i < turnInfos.size(); ++i) {
        // Non-const so the per-turn char/word vectors can be moved into the slice
        // below — neighbor lookups only read scalar start/end secs, so moving the
        // current turn's vectors is safe, and turnInfos is unused after this loop.
        auto &ti = turnInfos[i];
        const std::ptrdiff_t sSample = secsToSamples(ti.startSecs);
        const std::ptrdiff_t eSample = secsToSamples(ti.endSecs);

        const std::ptrdiff_t lo = (i == 0) ? 0 : secsToSamples((turnInfos[i - 1].endSecs + ti.startSecs) / 2.0);
        const std::ptrdiff_t hi = (i + 1 == turnInfos.size())
                                      ? static_cast<std::ptrdiff_t>(srcSamples)
                                      : secsToSamples((ti.endSecs + turnInfos[i + 1].startSecs) / 2.0);

        const std::ptrdiff_t a = std::max(lo, sSample - padIn);
        const std::ptrdiff_t b = std::min(hi, eSample + padOut);
        if (b <= a) {
            warn("assembleChunk: empty slice for turn {} (a={}, b={}); skipping", i, static_cast<long long>(a),
                 static_cast<long long>(b));
            continue;
        }

        Slice sl;
        sl.voiceIndex = ti.voiceIndex;
        sl.origStart = a;
        sl.chars = std::move(ti.chars);
        sl.words = std::move(ti.words);
        sl.seg.assign(src.begin() + a, src.begin() + b);

        // Linear fade in + fade out across `fade` samples (clamped to seg length).
        const std::ptrdiff_t segLen = static_cast<std::ptrdiff_t>(sl.seg.size());
        const std::ptrdiff_t maxFade = std::min(fade, segLen);
        if (fade > 0) {
            for (std::ptrdiff_t j = 0; j < maxFade; ++j) {
                const double g = static_cast<double>(j) / static_cast<double>(fade);
                sl.seg[j] = static_cast<int16_t>(static_cast<double>(sl.seg[j]) * g);
                sl.seg[segLen - 1 - j] = static_cast<int16_t>(static_cast<double>(sl.seg[segLen - 1 - j]) * g);
            }
        }

        slices.push_back(std::move(sl));
    }

    if (slices.empty()) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData, "assembleChunk: every turn produced an empty slice")};
    }

    // ---- Step 3: place slices on the tightened timeline. Total length =
    // sum(slice lengths) + (N-1) * gap. Each slice writes into its voice's
    // buffer at the running pos; char timings shift by (pos - a)/SR.
    std::size_t total = 0;
    for (const auto &sl : slices) {
        total += sl.seg.size();
    }
    if (slices.size() > 1) {
        total += static_cast<std::size_t>(gap) * (slices.size() - 1);
    }

    DialogAssembled out;
    out.sampleRate = sampleRate;
    out.totalSamples = total;
    out.perCreature.resize(voiceIds.size());
    for (std::size_t i = 0; i < voiceIds.size(); ++i) {
        out.perCreature[i].voiceId = voiceIds[i];
        out.perCreature[i].pcm.assign(total, 0);
    }

    std::size_t pos = 0;
    for (std::size_t i = 0; i < slices.size(); ++i) {
        const auto &sl = slices[i];
        auto &dst = out.perCreature[sl.voiceIndex];

        std::copy(sl.seg.begin(), sl.seg.end(), dst.pcm.begin() + static_cast<std::ptrdiff_t>(pos));

        // shift = (pos - a) / SR. Same amount for chars (ms) and words (seconds),
        // since both live on the ORIGINAL forced-alignment timeline.
        const double shiftSec = (static_cast<double>(pos) - static_cast<double>(sl.origStart)) / srD;
        appendTiming(dst, sl.chars, sl.words, shiftSec);

        pos += sl.seg.size();
        if (i + 1 < slices.size()) {
            pos += static_cast<std::size_t>(gap);
        }
    }

    debug("assembleChunk: {} turns -> {} voices, {} samples ({:.2f}s) at {} Hz", turns.size(), voiceIds.size(), total,
          static_cast<double>(total) / srD, sampleRate);
    return out;
}

Result<DialogAssembled> concatChunks(const std::vector<DialogAssembled> &chunks) {
    if (chunks.empty()) {
        return Result<DialogAssembled>{
            ServerError(ServerError::InvalidData, "concatChunks requires at least one chunk")};
    }
    if (chunks.size() == 1) {
        return chunks.front();
    }

    const uint32_t sr = chunks.front().sampleRate;
    for (std::size_t i = 1; i < chunks.size(); ++i) {
        if (chunks[i].sampleRate != sr) {
            return Result<DialogAssembled>{
                ServerError(ServerError::InvalidData,
                            fmt::format("concatChunks: sample rate mismatch (chunk 0 = {}, chunk {} = {})", sr, i,
                                        chunks[i].sampleRate))};
        }
    }

    // Union the voice IDs across chunks, preserving first-seen order so the
    // output's perCreature[] matches the natural reading order of the scene.
    std::vector<std::string> voiceIds;
    std::unordered_map<std::string, std::size_t> voiceIndex;
    for (const auto &c : chunks) {
        for (const auto &pc : c.perCreature) {
            if (voiceIndex.find(pc.voiceId) == voiceIndex.end()) {
                voiceIndex.emplace(pc.voiceId, voiceIds.size());
                voiceIds.push_back(pc.voiceId);
            }
        }
    }

    const std::size_t gapSamples =
        static_cast<std::size_t>(std::llround(dialog_pipeline::INTER_CHUNK_GAP_SECS * static_cast<double>(sr)));

    std::size_t total = 0;
    for (std::size_t i = 0; i < chunks.size(); ++i) {
        total += chunks[i].totalSamples;
        if (i + 1 < chunks.size()) {
            total += gapSamples;
        }
    }

    DialogAssembled out;
    out.sampleRate = sr;
    out.totalSamples = total;
    out.perCreature.resize(voiceIds.size());
    for (std::size_t i = 0; i < voiceIds.size(); ++i) {
        out.perCreature[i].voiceId = voiceIds[i];
        out.perCreature[i].pcm.assign(total, 0);
    }

    std::size_t offset = 0;
    for (std::size_t ci = 0; ci < chunks.size(); ++ci) {
        const auto &chunk = chunks[ci];
        const double offsetSec = static_cast<double>(offset) / static_cast<double>(sr);

        for (const auto &pc : chunk.perCreature) {
            const std::size_t idx = voiceIndex.at(pc.voiceId);
            auto &dst = out.perCreature[idx];

            // Sanity: each chunk's per-voice PCM has length == chunk.totalSamples.
            // Tolerate shorter (zero-pad the tail) but log; longer would be a bug.
            const std::size_t copyLen = std::min(pc.pcm.size(), chunk.totalSamples);
            std::copy(pc.pcm.begin(), pc.pcm.begin() + static_cast<std::ptrdiff_t>(copyLen),
                      dst.pcm.begin() + static_cast<std::ptrdiff_t>(offset));
            if (pc.pcm.size() != chunk.totalSamples) {
                warn("concatChunks: voice {} in chunk {} has {} samples (expected {})", pc.voiceId, ci, pc.pcm.size(),
                     chunk.totalSamples);
            }

            appendTiming(dst, pc.mouth, pc.words, offsetSec);
        }
        offset += chunk.totalSamples;
        if (ci + 1 < chunks.size()) {
            offset += gapSamples;
        }
    }

    debug("concatChunks: {} chunks -> {} voices, {} samples ({:.2f}s) at {} Hz", chunks.size(), voiceIds.size(), total,
          static_cast<double>(total) / static_cast<double>(sr), sr);
    return out;
}

} // namespace creatures::voice
