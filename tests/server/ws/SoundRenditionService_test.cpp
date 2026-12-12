
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "server/audio/MonoWavDownmixer.h"
#include "server/voice/IxmlReader.h"
#include "server/voice/PcmWavWriter.h"
#include "server/ws/service/SoundRenditionService.h"

namespace {

using creatures::voice::WavProvenance;
using creatures::ws::SoundRenditionFormat;
using creatures::ws::SoundRenditionService;

std::string tagValue(const SoundRenditionService::Comments &comments, const std::string &key) {
    for (const auto &[k, v] : comments) {
        if (k == key) {
            return v;
        }
    }
    return {};
}

TEST(SoundRenditionService, ScriptSpeakersBecomeTheArtist) {
    WavProvenance provenance;
    provenance.title = "The Great Seed Heist";
    provenance.script = {
        {"Beaky", "Where did the seeds go?"}, {"Pip", "I have no idea."}, {"Beaky", "You're covered in millet."}};

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    EXPECT_EQ("The Great Seed Heist", tagValue(comments, "TITLE"));
    // Distinct speakers, in order of first appearance.
    EXPECT_EQ("Beaky, Pip", tagValue(comments, "ARTIST"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ALBUMARTIST"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ALBUM"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "PUBLISHER"));
    EXPECT_EQ("Spoken Word", tagValue(comments, "GENRE"));
    // The transcript doubles as lyrics for players with a lyrics pane.
    EXPECT_EQ("Beaky: Where did the seeds go?\nPip: I have no idea.\nBeaky: You're covered in millet.",
              tagValue(comments, "LYRICS"));
}

TEST(SoundRenditionService, TrackLanesBecomeTheArtistWhenThereIsNoScript) {
    WavProvenance provenance;
    // A complete lane map like a stitched exchange carries: mostly-empty lanes.
    provenance.tracks = {{1, "Beaky"}, {2, "Kenny"}, {3, ""}, {4, ""}, {17, "BGM"}};

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    // The BGM music lane is not a performer.
    EXPECT_EQ("Beaky, Kenny", tagValue(comments, "ARTIST"));
    // No script and no music recipe: no genre to claim.
    EXPECT_EQ("", tagValue(comments, "GENRE"));
    // The channel map rides along, but silent (unnamed) lanes stay out of it.
    EXPECT_EQ("1: Beaky; 2: Kenny; 17: BGM", tagValue(comments, "TRACK_LIST"));
}

TEST(SoundRenditionService, MirrorsTakeProvenanceIntoTags) {
    WavProvenance provenance;
    provenance.fileUid = "uid-42";
    provenance.take = "take-7";
    provenance.circled = true;
    provenance.generationIds = {"gen-1", "gen-2"};

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    EXPECT_EQ("uid-42", tagValue(comments, "FILE_UID"));
    EXPECT_EQ("take-7", tagValue(comments, "TAKE"));
    EXPECT_EQ("true", tagValue(comments, "CIRCLED"));
    EXPECT_EQ("gen-1, gen-2", tagValue(comments, "GENERATION_IDS"));
}

TEST(SoundRenditionService, WorkshopIsTheArtistOfLastResort) {
    const WavProvenance provenance;

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ARTIST"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ALBUMARTIST"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ALBUM"));
}

TEST(SoundRenditionService, DialogsWithMusicAreTaggedAsSoundtrackNotSpokenWord) {
    WavProvenance provenance;
    provenance.script = {{"Beaky", "How many UUs does it take?"}, {"Mango", "Let's form a committee."}};
    provenance.music.emplace();
    provenance.music->prompt = "gentle hymn underscore";

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    // Music wins the genre even when there's a script (#148).
    EXPECT_EQ("Soundtrack", tagValue(comments, "GENRE"));
    // Everything else still reflects the dialog.
    EXPECT_EQ("Beaky, Mango", tagValue(comments, "ARTIST"));
}

TEST(SoundRenditionService, MusicOnlyRendersAreTaggedAsSoundtrack) {
    WavProvenance provenance;
    provenance.music.emplace();
    provenance.music->prompt = "spooky carnival waltz";
    provenance.music->modelId = "music_v2";
    provenance.tracks = {{1, "BGM"}};

    const auto comments = SoundRenditionService::provenanceTags(provenance);
    EXPECT_EQ("Soundtrack", tagValue(comments, "GENRE"));
    EXPECT_EQ("April's Creature Workshop", tagValue(comments, "ARTIST"));
    EXPECT_EQ("ElevenLabs Music (music_v2)", tagValue(comments, "COMPOSER"));
}

// Write a small mono 48kHz WAV (optionally carrying iXML provenance) to a temp file.
std::filesystem::path writeTempWav(const std::string &name, const WavProvenance *provenance) {
    const std::vector<uint8_t> pcm(9600, 0); // 100ms of silence, S16 mono at 48kHz
    const auto bytes = creatures::voice::wrapMonoPcmAsWav(pcm, 48000, provenance);
    const auto path = std::filesystem::temp_directory_path() / name;
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    return path;
}

bool containsBytes(const std::vector<uint8_t> &haystack, const std::string &needle) {
    return std::search(haystack.begin(), haystack.end(), needle.begin(), needle.end()) != haystack.end();
}

TEST(SoundRenditionService, BorrowsTheFallbackTitleWhenTheWavHasNoProvenance) {
    const auto path = writeTempWav("creature-server-rendition-untitled.wav", nullptr);

    SoundRenditionService service;
    bool consulted = false;
    auto rendition =
        service.renderWav(path, SoundRenditionFormat::Mp3, [&consulted]() -> SoundRenditionService::FallbackMetadata {
            consulted = true;
            return {"Borrowed Animation Title", ""};
        });
    std::filesystem::remove(path);

    ASSERT_TRUE(rendition.isSuccess());
    EXPECT_TRUE(consulted);
    EXPECT_TRUE(containsBytes(rendition.getValue().value().bytes, "Borrowed Animation Title"));
}

// The #153 bug: an iXML TRACK_LIST is a channel map, so a legacy file may name
// lanes whose creatures don't perform. The animation document's cast wins.
TEST(SoundRenditionService, AnimationCastOverridesLaneNamesWhenThereIsNoScript) {
    WavProvenance provenance;
    provenance.title = "Skit - Bird Flu and Swine Flu";
    provenance.tracks = {{1, "Beaky"}, {2, "Mango"}, {3, "Kenny"}, {4, "Dev Board"}, {17, "BGM"}};

    const auto comments = SoundRenditionService::provenanceTags(provenance, "Beaky, Mango");
    EXPECT_EQ("Beaky, Mango", tagValue(comments, "ARTIST"));
    // The channel map itself is truthful and stays complete.
    EXPECT_EQ("1: Beaky; 2: Mango; 3: Kenny; 4: Dev Board; 17: BGM", tagValue(comments, "TRACK_LIST"));
}

TEST(SoundRenditionService, ScriptSpeakersStillBeatTheAnimationCastOverride) {
    WavProvenance provenance;
    provenance.script = {{"Beaky", "It's my show."}};

    const auto comments = SoundRenditionService::provenanceTags(provenance, "Kenny, Dev Board");
    EXPECT_EQ("Beaky", tagValue(comments, "ARTIST"));
}

TEST(SoundRenditionService, LaneNamesStillApplyWhenNoOverrideIsAvailable) {
    WavProvenance provenance;
    provenance.tracks = {{1, "Beaky"}, {17, "BGM"}};

    const auto comments = SoundRenditionService::provenanceTags(provenance, "");
    EXPECT_EQ("Beaky", tagValue(comments, "ARTIST"));
}

// A stitched exchange WAV (17-channel, iXML provenance) flows through the same
// rendition path as everything else and comes out fully tagged (issue #150).
TEST(SoundRenditionService, StitchedExchangeWavRendersAsATaggedMp3) {
    const std::vector<uint8_t> pcm(9600, 0); // 100ms of S16 silence
    const auto partPath = std::filesystem::temp_directory_path() / "creature-server-exchange-part.wav";
    ASSERT_TRUE(creatures::voice::writePcmToMultichannelWav(pcm, partPath, 3, 48000).isSuccess());

    WavProvenance provenance;
    provenance.title = "Beaky - Front Door Report";
    provenance.fileUid = "session-uuid-42";
    provenance.script = {{"Beaky", "Somebody's at the door!"}};
    provenance.tracks = {{3, "Beaky"}};

    const auto stitchedPath = std::filesystem::temp_directory_path() / "creature-server-exchange-stitched.wav";
    ASSERT_TRUE(creatures::voice::stitchMultichannelWavs({partPath}, stitchedPath, provenance).isSuccess());

    SoundRenditionService service;
    auto rendition = service.renderWav(stitchedPath, SoundRenditionFormat::Mp3);
    std::filesystem::remove(partPath);
    std::filesystem::remove(stitchedPath);

    ASSERT_TRUE(rendition.isSuccess()) << rendition.getError()->getMessage();
    // Result::getValue() returns the optional BY VALUE — copy, never bind a
    // reference through it.
    const auto bytes = rendition.getValue().value().bytes;
    EXPECT_TRUE(containsBytes(bytes, "Beaky - Front Door Report")); // TIT2
    EXPECT_TRUE(containsBytes(bytes, "Somebody's at the door!"));   // USLT lyrics
    EXPECT_TRUE(containsBytes(bytes, "April's Creature Workshop")); // album/publisher
}

TEST(SoundRenditionService, PrefersTheWavsOwnTitleOverTheFallback) {
    WavProvenance provenance;
    provenance.title = "The Real Title";
    const auto path = writeTempWav("creature-server-rendition-titled.wav", &provenance);

    SoundRenditionService service;
    bool consulted = false;
    auto rendition =
        service.renderWav(path, SoundRenditionFormat::Mp3, [&consulted]() -> SoundRenditionService::FallbackMetadata {
            consulted = true;
            return {"The Wrong Title", ""};
        });
    std::filesystem::remove(path);

    ASSERT_TRUE(rendition.isSuccess());
    // The WAV has a title but no script, so the fallback IS consulted (for the
    // cast) — but its title must not replace the WAV's own.
    EXPECT_TRUE(consulted);
    EXPECT_TRUE(containsBytes(rendition.getValue().value().bytes, "The Real Title"));
}

// --- Mono WAV rendition (#287) ---------------------------------------------

uint32_t readLe32(const std::vector<uint8_t> &bytes, size_t offset) {
    return static_cast<uint32_t>(bytes[offset]) | (static_cast<uint32_t>(bytes[offset + 1]) << 8) |
           (static_cast<uint32_t>(bytes[offset + 2]) << 16) | (static_cast<uint32_t>(bytes[offset + 3]) << 24);
}

uint16_t readLe16(const std::vector<uint8_t> &bytes, size_t offset) {
    return static_cast<uint16_t>(bytes[offset] | (bytes[offset + 1] << 8));
}

// A 17-channel, 48 kHz take with a ramp on Beaky's lane and full iXML.
std::filesystem::path writeSeventeenChannelTake(const std::string &name, const WavProvenance &provenance) {
    std::vector<uint8_t> pcm;
    for (int i = 0; i < 4800; i++) { // 100ms
        const auto sample = static_cast<uint16_t>(static_cast<int16_t>((i % 200) * 100 - 10000));
        pcm.push_back(static_cast<uint8_t>(sample & 0xFF));
        pcm.push_back(static_cast<uint8_t>(sample >> 8));
    }
    const auto partPath = std::filesystem::temp_directory_path() / (name + "-part.wav");
    EXPECT_TRUE(creatures::voice::writePcmToMultichannelWav(pcm, partPath, 3, 48000).isSuccess());
    const auto takePath = std::filesystem::temp_directory_path() / (name + ".wav");
    EXPECT_TRUE(creatures::voice::stitchMultichannelWavs({partPath}, takePath, provenance).isSuccess());
    std::filesystem::remove(partPath);
    return takePath;
}

TEST(SoundRenditionService, MonoWavIsTheSameDownmixAsTheMp3PathAt48kHz) {
    WavProvenance provenance;
    provenance.title = "Beaky - Front Door Report";
    provenance.script = {{"Beaky", "Somebody's at the door!"}};
    provenance.tracks = {{3, "Beaky"}};
    const auto takePath = writeSeventeenChannelTake("creature-server-mono-wav-take", provenance);

    SoundRenditionService service;
    auto rendition = service.renderWav(takePath, SoundRenditionFormat::Wav);
    // The MP3/Ogg encoders are fed exactly this downmix.
    auto downmix = creatures::audio::loadWavAsMono(takePath.string());
    std::filesystem::remove(takePath);

    ASSERT_TRUE(rendition.isSuccess()) << rendition.getError()->getMessage();
    ASSERT_TRUE(downmix.isSuccess());
    const auto value = rendition.getValue().value();
    EXPECT_EQ("audio/wav", value.mimeType);
    EXPECT_EQ(".wav", value.extension);

    const auto &bytes = value.bytes;
    ASSERT_GE(bytes.size(), 44U);
    EXPECT_EQ("RIFF", std::string(bytes.begin(), bytes.begin() + 4));
    EXPECT_EQ("WAVE", std::string(bytes.begin() + 8, bytes.begin() + 12));
    EXPECT_EQ(1, readLe16(bytes, 20));      // PCM
    EXPECT_EQ(1, readLe16(bytes, 22));      // mono
    EXPECT_EQ(48000U, readLe32(bytes, 24)); // never resampled
    EXPECT_EQ(16, readLe16(bytes, 34));
    EXPECT_EQ("data", std::string(bytes.begin() + 36, bytes.begin() + 40));

    const auto expected = downmix.getValue().value().samples;
    ASSERT_FALSE(expected.empty());
    ASSERT_EQ(expected.size() * 2, readLe32(bytes, 40));
    std::vector<int16_t> actual;
    for (size_t i = 0; i < expected.size(); i++) {
        actual.push_back(static_cast<int16_t>(readLe16(bytes, 44 + i * 2)));
    }
    EXPECT_EQ(expected, actual);
}

TEST(SoundRenditionService, MonoWavCarriesTheProvenanceWithAnHonestTrackList) {
    WavProvenance provenance;
    provenance.title = "Beaky - Front Door Report";
    provenance.fileUid = "session-uuid-42";
    provenance.script = {{"Beaky", "Somebody's at the door!"}};
    provenance.tracks = {{3, "Beaky"}, {17, "BGM"}};
    const auto takePath = writeSeventeenChannelTake("creature-server-mono-wav-ixml", provenance);

    SoundRenditionService service;
    auto rendition = service.renderWav(takePath, SoundRenditionFormat::Wav);
    std::filesystem::remove(takePath);
    ASSERT_TRUE(rendition.isSuccess()) << rendition.getError()->getMessage();

    const auto outPath = std::filesystem::temp_directory_path() / "creature-server-mono-wav-out.wav";
    {
        const auto bytes = rendition.getValue().value().bytes;
        std::ofstream out(outPath, std::ios::binary);
        out.write(reinterpret_cast<const char *>(bytes.data()), static_cast<std::streamsize>(bytes.size()));
    }
    const auto ixml = creatures::voice::readIxmlChunk(outPath);
    std::filesystem::remove(outPath);
    ASSERT_TRUE(ixml.has_value());

    const auto embedded = creatures::voice::parseIxmlProvenance(*ixml);
    EXPECT_EQ("Beaky - Front Door Report", embedded.title);
    EXPECT_EQ("session-uuid-42", embedded.fileUid);
    EXPECT_EQ(provenance.script, embedded.script);
    // One channel, the mix — not the source's lanes.
    const std::vector<creatures::voice::DialogTrackInfo> mono{{1, "Mono mix: Beaky"}};
    EXPECT_EQ(mono, embedded.tracks);
}

TEST(SoundRenditionService, MonoWavBorrowsTheAnimationTitleAndCast) {
    const auto path = writeTempWav("creature-server-mono-wav-untitled.wav", nullptr);

    SoundRenditionService service;
    auto rendition =
        service.renderWav(path, SoundRenditionFormat::Wav, []() -> SoundRenditionService::FallbackMetadata {
            return {"Borrowed Animation Title", "Beaky, Mango"};
        });
    std::filesystem::remove(path);

    ASSERT_TRUE(rendition.isSuccess());
    const auto bytes = rendition.getValue().value().bytes;
    EXPECT_TRUE(containsBytes(bytes, "<SCENE>Borrowed Animation Title</SCENE>"));
    EXPECT_TRUE(containsBytes(bytes, "Mono mix: Beaky, Mango"));
}

TEST(SoundRenditionService, MonoWavProvenanceFollowsTheCastRules) {
    WavProvenance lanesOnly;
    lanesOnly.tracks = {{1, "Beaky"}, {2, "Kenny"}, {17, "BGM"}};
    EXPECT_EQ("Mono mix: Beaky, Kenny", SoundRenditionService::monoWavProvenance(lanesOnly).tracks.at(0).name);
    EXPECT_EQ("Mono mix: Beaky",
              SoundRenditionService::monoWavProvenance(lanesOnly, "Beaky").tracks.at(0).name); // #153

    WavProvenance anonymous;
    const auto mono = SoundRenditionService::monoWavProvenance(anonymous);
    ASSERT_EQ(1U, mono.tracks.size());
    EXPECT_EQ(1, mono.tracks.at(0).channel);
    EXPECT_EQ("Mono mix", mono.tracks.at(0).name);
}

} // namespace
