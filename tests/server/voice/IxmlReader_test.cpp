#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "server/voice/DialogPipeline.h"
#include "server/voice/IxmlReader.h"
#include "server/voice/IxmlWriter.h"

using creatures::voice::buildIxml;
using creatures::voice::extractIxmlField;
using creatures::voice::parseDialogScriptTurns;
using creatures::voice::parseIxmlLipsync;
using creatures::voice::parseIxmlProvenance;
using creatures::voice::parseIxmlTrackList;
using creatures::voice::parseIxmlWordAlignment;
using creatures::voice::readIxmlChunk;
using creatures::voice::WavProvenance;
using creatures::voice::wavProvenanceFromJson;
using creatures::voice::wavProvenanceToJson;

TEST(IxmlReaderExtract, ReturnsInnerTextOfATag) {
    const std::string xml = "<USER><SOURCE_SCRIPT_ID>abc-123</SOURCE_SCRIPT_ID></USER>";
    auto v = extractIxmlField(xml, "SOURCE_SCRIPT_ID");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, "abc-123");
}

TEST(IxmlReaderExtract, RejectsAChunkDeclaredPastEndOfFileBeforeAllocating) {
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path =
        std::filesystem::temp_directory_path() / ("creature-server-oversized-ixml-" + std::to_string(unique) + ".wav");
    {
        std::ofstream out(path, std::ios::binary);
        const auto writeU32 = [&](std::uint32_t value) {
            const std::array<char, 4> bytes{static_cast<char>(value), static_cast<char>(value >> 8),
                                            static_cast<char>(value >> 16), static_cast<char>(value >> 24)};
            out.write(bytes.data(), bytes.size());
        };
        out.write("RIFF", 4);
        writeU32(12);
        out.write("WAVE", 4);
        out.write("iXML", 4);
        writeU32(std::numeric_limits<std::uint32_t>::max());
    }

    EXPECT_FALSE(readIxmlChunk(path).has_value());
    std::error_code removeError;
    std::filesystem::remove(path, removeError);
}

TEST(IxmlReaderExtract, RoundTripsMusicProvenance) {
    WavProvenance p;
    p.fileUid = "file-1";
    p.take = "take-1";
    p.circled = true;
    p.title = "Music Scene";
    creatures::voice::MusicWavProvenance music;
    music.provider = "ElevenLabs";
    music.modelId = "music_v2";
    music.outputFormat = "pcm_48000";
    music.sourceChannels = 2;
    music.channelTransform = "stereo_to_mono_average";
    music.prompt = "quiet strings";
    music.sourceDialogDurationMs = 10345;
    music.durationExtensionMs = 2000;
    music.musicLengthMs = 12345;
    music.forceInstrumental = true;
    music.requestJson = R"({"prompt":"quiet strings"})";
    music.responseMetadataJson = R"({"composition_plan":{"chunks":[]},"future_field":"preserved"})";
    music.compositionPlanJson = R"({"chunks":[]})";
    music.musicGenerationId = "file-1";
    music.pcmSha256 = "abc";
    p.music = music;

    const auto parsed = parseIxmlProvenance(buildIxml(p));
    EXPECT_EQ(parsed.fileUid, p.fileUid);
    EXPECT_EQ(parsed.take, p.take);
    ASSERT_TRUE(parsed.circled.has_value());
    EXPECT_TRUE(*parsed.circled);
    ASSERT_TRUE(parsed.music.has_value());
    EXPECT_EQ(parsed.music->sourceChannels, music.sourceChannels);
    EXPECT_EQ(parsed.music->channelTransform, music.channelTransform);
    EXPECT_EQ(parsed.music->prompt, music.prompt);
    EXPECT_EQ(parsed.music->sourceDialogDurationMs, music.sourceDialogDurationMs);
    EXPECT_EQ(parsed.music->durationExtensionMs, music.durationExtensionMs);
    EXPECT_EQ(parsed.music->musicLengthMs, music.musicLengthMs);
    EXPECT_EQ(parsed.music->requestJson, music.requestJson);
    EXPECT_EQ(parsed.music->responseMetadataJson, music.responseMetadataJson);
    EXPECT_EQ(parsed.music->compositionPlanJson, music.compositionPlanJson);
    EXPECT_EQ(parsed.music->pcmSha256, music.pcmSha256);
}

/// #200 generation controls survive both the iXML chunk and the JSON sidecar,
/// with absent optionals staying absent (a missing seed must not read as 0).
TEST(IxmlReaderExtract, RoundTripsMusic200ControlsThroughIxmlAndJson) {
    WavProvenance p;
    p.fileUid = "file-2";
    creatures::voice::MusicWavProvenance music;
    music.provider = "ElevenLabs";
    music.modelId = "music_v2_5";
    music.requestKind = "composition_plan";
    music.seed = 4242;
    music.finetuneId = "ft_abc";
    music.finetuneStrength = 0.75;
    music.storedForInpainting = true;
    music.sectionsJson = R"([{"text":"[Intro]","duration_ms":8000}])";
    music.pieceId = "piece-1";
    music.baseVersionId = "version-0";
    music.forceInstrumental = false;
    music.requestJson = R"({"composition_plan":{"chunks":[]}})";
    music.compositionPlanJson = R"({"chunks":[]})";
    music.musicGenerationId = "file-2";
    p.music = music;

    const auto fromIxml = parseIxmlProvenance(buildIxml(p));
    ASSERT_TRUE(fromIxml.music.has_value());
    EXPECT_EQ(fromIxml.music->modelId, "music_v2_5");
    EXPECT_EQ(fromIxml.music->requestKind, "composition_plan");
    EXPECT_EQ(fromIxml.music->seed.value(), 4242);
    EXPECT_EQ(fromIxml.music->finetuneId, "ft_abc");
    EXPECT_DOUBLE_EQ(fromIxml.music->finetuneStrength.value(), 0.75);
    EXPECT_TRUE(fromIxml.music->storedForInpainting);
    EXPECT_FALSE(fromIxml.music->forceInstrumental);
    EXPECT_EQ(fromIxml.music->sectionsJson, music.sectionsJson);
    EXPECT_EQ(fromIxml.music->pieceId, "piece-1");
    EXPECT_EQ(fromIxml.music->baseVersionId, "version-0");

    const auto fromJson = wavProvenanceFromJson(wavProvenanceToJson(p));
    ASSERT_TRUE(fromJson.music.has_value());
    EXPECT_EQ(*fromJson.music, music);

    // Prompt-mode take with none of the optionals set.
    creatures::voice::MusicWavProvenance plain;
    plain.requestKind = "prompt";
    plain.requestJson = R"({"prompt":"x"})";
    plain.musicGenerationId = "file-3";
    p.music = plain;
    const auto plainIxml = parseIxmlProvenance(buildIxml(p));
    ASSERT_TRUE(plainIxml.music.has_value());
    EXPECT_FALSE(plainIxml.music->seed.has_value());
    EXPECT_FALSE(plainIxml.music->finetuneStrength.has_value());
    EXPECT_TRUE(plainIxml.music->finetuneId.empty());
    EXPECT_FALSE(plainIxml.music->storedForInpainting);
    const auto plainJson = wavProvenanceFromJson(wavProvenanceToJson(p));
    ASSERT_TRUE(plainJson.music.has_value());
    EXPECT_FALSE(plainJson.music->seed.has_value());
    EXPECT_FALSE(plainJson.music->finetuneStrength.has_value());
    // A pre-#200 sidecar has no request_kind at all; readers treat that as prompt mode.
    auto legacy = wavProvenanceToJson(p);
    legacy["music"].erase("request_kind");
    legacy["music"].erase("stored_for_inpainting");
    EXPECT_TRUE(wavProvenanceFromJson(legacy).music->requestKind.empty());
    EXPECT_FALSE(wavProvenanceFromJson(legacy).music->storedForInpainting);
}

TEST(IxmlReaderExtract, ReturnsNulloptForMissingTag) {
    const std::string xml = "<USER><TITLE>hi</TITLE></USER>";
    EXPECT_FALSE(extractIxmlField(xml, "SOURCE_SCRIPT_ID").has_value());
}

TEST(IxmlReaderExtract, UnescapesXmlEntities) {
    const std::string xml = "<DIALOG_SCRIPT>A&amp;B: &lt;&quot;hi&quot;&gt; &apos;x&apos;</DIALOG_SCRIPT>";
    auto v = extractIxmlField(xml, "DIALOG_SCRIPT");
    ASSERT_TRUE(v.has_value());
    EXPECT_EQ(*v, "A&B: <\"hi\"> 'x'");
}

TEST(IxmlReaderExtract, RoundTripsFieldsWrittenByBuildDialogIxml) {
    WavProvenance p;
    p.sourceScriptId = "sid-7";
    p.title = "Scene & <One>";
    p.script = {{"Beaky", "hello & welcome"}, {"Pip", "\"quoted\""}};
    const auto xml = buildIxml(p);

    EXPECT_EQ(extractIxmlField(xml, "SOURCE_SCRIPT_ID").value_or(""), "sid-7");
    EXPECT_EQ(extractIxmlField(xml, "TITLE").value_or(""), "Scene & <One>");
    // The DIALOG_SCRIPT round-trips to the joined, unescaped text.
    EXPECT_EQ(extractIxmlField(xml, "DIALOG_SCRIPT").value_or(""), "Beaky: hello & welcome\nPip: \"quoted\"");
}

// --- Structured parsers (issue #56) ---

TEST(IxmlReaderStructured, ParsesTrackListWrittenByBuildDialogIxml) {
    WavProvenance p;
    p.tracks = {{1, "Beaky"}, {17, "BGM"}};
    // totalChannels forces a complete contiguous 1..17 list with names by channel.
    const auto xml = buildIxml(p, 17);

    const auto tracks = parseIxmlTrackList(xml);
    ASSERT_EQ(tracks.size(), 17u);
    EXPECT_EQ(tracks[0].channel, 1);
    EXPECT_EQ(tracks[0].name, "Beaky");
    EXPECT_EQ(tracks[16].channel, 17);
    EXPECT_EQ(tracks[16].name, "BGM");
    EXPECT_EQ(tracks[5].name, ""); // a silent lane
}

TEST(IxmlReaderStructured, RoundTripsLipsyncCues) {
    WavProvenance p;
    p.lipsync = {{1, "Beaky", {{0.0, 0.25, "A"}, {0.25, 0.5, "B"}}}, {2, "Pip", {{0.1, 0.4, "X"}}}};
    const auto xml = buildIxml(p, 17);

    const auto lipsync = parseIxmlLipsync(xml);
    ASSERT_EQ(lipsync.size(), 2u);
    EXPECT_EQ(lipsync[0].channel, 1);
    EXPECT_EQ(lipsync[0].name, "Beaky");
    ASSERT_EQ(lipsync[0].cues.size(), 2u);
    EXPECT_DOUBLE_EQ(lipsync[0].cues[0].start, 0.0);
    EXPECT_DOUBLE_EQ(lipsync[0].cues[0].end, 0.25);
    EXPECT_EQ(lipsync[0].cues[0].shape, "A");
    EXPECT_EQ(lipsync[0].cues[1].shape, "B");
    EXPECT_EQ(lipsync[1].name, "Pip");
    ASSERT_EQ(lipsync[1].cues.size(), 1u);
    EXPECT_EQ(lipsync[1].cues[0].shape, "X");
}

TEST(IxmlReaderStructured, NoLipsyncOrTracksYieldsEmpty) {
    WavProvenance p;
    p.title = "Just a title";
    const auto xml = buildIxml(p); // no tracks, no lipsync
    EXPECT_TRUE(parseIxmlTrackList(xml).empty());
    EXPECT_TRUE(parseIxmlLipsync(xml).empty());
    EXPECT_TRUE(parseIxmlWordAlignment(xml).empty());
    // Also robust on an empty/garbage document.
    EXPECT_TRUE(parseIxmlTrackList("").empty());
    EXPECT_TRUE(parseIxmlLipsync("<BWFXML></BWFXML>").empty());
}

TEST(IxmlReaderStructured, ParsesWordAlignmentBlock) {
    const std::string xml = "<BWFXML><USER><WORD_ALIGNMENT>"
                            "<TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX><NAME>Beaky</NAME>"
                            "<WORDS>0.000 0.300 hello;0.300 0.600 world</WORDS></TRACK>"
                            "</WORD_ALIGNMENT></USER></BWFXML>";
    const auto words = parseIxmlWordAlignment(xml);
    ASSERT_EQ(words.size(), 1u);
    EXPECT_EQ(words[0].channel, 1);
    EXPECT_EQ(words[0].name, "Beaky");
    ASSERT_EQ(words[0].words.size(), 2u);
    EXPECT_EQ(words[0].words[0].word, "hello");
    EXPECT_DOUBLE_EQ(words[0].words[0].start, 0.0);
    EXPECT_DOUBLE_EQ(words[0].words[0].end, 0.3);
    EXPECT_EQ(words[0].words[1].word, "world");
}

TEST(IxmlReaderStructured, RoundTripsWordAlignmentThroughTheWriter) {
    // #56 Part 2: buildIxml now emits <WORD_ALIGNMENT>; parse it back.
    WavProvenance p;
    p.wordAlignment = {{1, "Beaky", {{"Hello,", 0.0, 0.3}, {"awake?", 0.3, 0.75}}}, {2, "Pip", {{"Yes.", 0.8, 1.1}}}};
    const auto xml = buildIxml(p, 17);

    const auto words = parseIxmlWordAlignment(xml);
    ASSERT_EQ(words.size(), 2u);
    EXPECT_EQ(words[0].channel, 1);
    EXPECT_EQ(words[0].name, "Beaky");
    ASSERT_EQ(words[0].words.size(), 2u);
    EXPECT_EQ(words[0].words[0].word, "Hello,"); // punctuation survives
    EXPECT_DOUBLE_EQ(words[0].words[0].end, 0.3);
    EXPECT_EQ(words[0].words[1].word, "awake?");
    EXPECT_DOUBLE_EQ(words[0].words[1].end, 0.75);
    EXPECT_EQ(words[1].name, "Pip");
    ASSERT_EQ(words[1].words.size(), 1u);
    EXPECT_EQ(words[1].words[0].word, "Yes.");
}

TEST(IxmlReaderStructured, SplitsDialogScriptIntoTurns) {
    const auto turns = parseDialogScriptTurns("Beaky: hello\nPip: bye now");
    ASSERT_EQ(turns.size(), 2u);
    EXPECT_EQ(turns[0].speaker, "Beaky");
    EXPECT_EQ(turns[0].text, "hello");
    EXPECT_EQ(turns[1].speaker, "Pip");
    EXPECT_EQ(turns[1].text, "bye now");
}

TEST(IxmlReaderStructured, ScriptTurnsSplitOnFirstColonSpaceOnly) {
    // A line body that itself contains ": " must survive intact.
    const auto turns = parseDialogScriptTurns("Beaky: well: actually, hi");
    ASSERT_EQ(turns.size(), 1u);
    EXPECT_EQ(turns[0].speaker, "Beaky");
    EXPECT_EQ(turns[0].text, "well: actually, hi");
}

TEST(IxmlReaderStructured, ScriptTurnsHandleNoSpeakerAndBlankLines) {
    const auto turns = parseDialogScriptTurns("no speaker here\n\nBeaky: hi\n");
    ASSERT_EQ(turns.size(), 2u); // blank line skipped
    EXPECT_EQ(turns[0].speaker, "");
    EXPECT_EQ(turns[0].text, "no speaker here");
    EXPECT_EQ(turns[1].speaker, "Beaky");
    EXPECT_EQ(turns[1].text, "hi");
    EXPECT_TRUE(parseDialogScriptTurns("").empty());
}

TEST(IxmlReaderStructured, ChannelNumbersCannotWrapOrMatchByPrefix) {
    for (const std::string channel : {"0", "17", "18", "65537", "1junk", "-1", " 1"}) {
        const auto xml = "<WORD_ALIGNMENT><TRACK><CHANNEL_INDEX>" + channel +
                         "</CHANNEL_INDEX><WORDS>0 1 hello</WORDS></TRACK></WORD_ALIGNMENT>";
        EXPECT_TRUE(parseIxmlWordAlignment(xml).empty()) << channel;
    }
}

TEST(IxmlReaderStructured, BrokenMiddleWordPreservesOriginalMotionAndOtherChannels) {
    using namespace creatures::voice;
    const auto words = parseIxmlWordAlignment(
        "<WORD_ALIGNMENT><TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX><WORDS>0 0.3 one;broken;0.8 1 two</WORDS></TRACK>"
        "<TRACK><CHANNEL_INDEX>2</CHANNEL_INDEX><WORDS>0 0.3 one;0.8 1 two</WORDS></TRACK></WORD_ALIGNMENT>");
    ASSERT_EQ(words.size(), 2u);
    const std::vector<DialogLipsyncTrack> lips{{1, "A", {{0, 0.3, "B"}, {0.3, 0.8, "A"}, {0.8, 1, "D"}}},
                                               {2, "B", {{0, 1, "D"}}}};
    auto first = savedDialogLane(1, lips, words);
    auto second = savedDialogLane(2, lips, words);
    DialogPerCreature fresh;
    DialogRepairSummary summary;
    TextToViseme viseme;
    summary.check(1, first, 1, viseme);
    summary.check(2, second, 1, viseme);
    summary.check(3, fresh, 1, viseme);
    ASSERT_TRUE(first.mouthCues);
    ASSERT_EQ(first.mouthCues->size(), 3u);
    EXPECT_EQ(first.mouthCues->at(1).value, "A");
    EXPECT_EQ(summary.checked, 2);
    EXPECT_EQ(summary.repaired, 1);
    EXPECT_EQ(summary.unverified, 1);
    EXPECT_EQ(summary.outcomes, "1=invalid_words,2=repaired");
}

TEST(IxmlReaderStructured, RefusesRepeatedSectionsAndFields) {
    const std::string row = "<TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX><WORDS>0 1 one</WORDS></TRACK>";
    const std::string section = "<WORD_ALIGNMENT>" + row + "</WORD_ALIGNMENT>";
    EXPECT_TRUE(parseIxmlWordAlignment(section + section).empty());
    const std::string lips = "<LIPSYNC><TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX><CUES>0 1 A</CUES></TRACK></LIPSYNC>";
    EXPECT_TRUE(parseIxmlLipsync(lips + lips).empty());
    EXPECT_TRUE(parseIxmlLipsync("<LIPSYNC><TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX><CHANNEL_INDEX>2</CHANNEL_INDEX>"
                                 "<CUES>0 1 A</CUES></TRACK></LIPSYNC>")
                    .empty());
    const auto words = parseIxmlWordAlignment("<WORD_ALIGNMENT><TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX>"
                                              "<WORDS>0 1 one</WORDS><WORDS>0 1 two</WORDS></TRACK></WORD_ALIGNMENT>");
    ASSERT_EQ(words.size(), 1u);
    EXPECT_TRUE(words.front().words.empty());
}

TEST(IxmlReaderStructured, MissingWordSeparatorCannotEraseInterveningMotion) {
    using namespace creatures::voice;
    const auto words =
        parseIxmlWordAlignment("<WORD_ALIGNMENT><TRACK><CHANNEL_INDEX>1</CHANNEL_INDEX>"
                               "<WORDS>0 0.3 one0.3 0.8 middle;0.8 1 two</WORDS></TRACK></WORD_ALIGNMENT>");
    ASSERT_EQ(words.size(), 1u);
    std::vector<creatures::RhubarbMouthCue> cues{{0, 1, "B"}};
    EXPECT_EQ(repairJoinedWords(cues, words.front().words, 1, TextToViseme{}), DialogRepairStatus::Unverified);
    ASSERT_EQ(cues.size(), 1u);
    EXPECT_EQ(cues.front().end, 1);
}

TEST(IxmlReaderExtract, IgnoresTimingOutsideDeclaredRiffSize) {
    const auto unique = std::chrono::steady_clock::now().time_since_epoch().count();
    const auto path = std::filesystem::temp_directory_path() / ("trailing-ixml-" + std::to_string(unique) + ".wav");
    {
        std::ofstream out(path, std::ios::binary);
        out.write("RIFF\004\0\0\0WAVEiXML\002\0\0\0xx", 22);
    }
    EXPECT_FALSE(readIxmlChunk(path));
    std::error_code ignored;
    std::filesystem::remove(path, ignored);
}
