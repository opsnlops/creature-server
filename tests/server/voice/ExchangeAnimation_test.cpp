#include <gtest/gtest.h>

#include <cstdint>
#include <filesystem>
#include <string>
#include <vector>

#include "model/AdHocExchange.h"
#include "model/Animation.h"
#include "server/voice/ExchangeAnimation.h"
#include "server/voice/PcmWavWriter.h"
#include "util/uuidUtils.h"

namespace creatures::voice {
namespace {

// 48 kHz, 20 ms/frame → 960 samples per frame.
constexpr uint32_t kRate = 48000;
constexpr uint32_t kMsPerFrame = 20;
constexpr const char *kBeaky = "aaaaaaaa-bbbb-4ccc-8ddd-eeeeeeeeeeee";
constexpr const char *kMango = "bbbbbbbb-bbbb-4ccc-8ddd-eeeeeeeeeeee";

class ExchangeAnimationTest : public ::testing::Test {
  protected:
    void SetUp() override {
        dir_ = std::filesystem::temp_directory_path() / ("creature-exchange-" + util::generateUUID());
        std::filesystem::create_directories(dir_);
    }
    void TearDown() override {
        std::error_code ec;
        std::filesystem::remove_all(dir_, ec);
    }

    // Write s<index>.wav holding `samples` mono samples, as a session would.
    std::filesystem::path writePart(uint32_t index, uint64_t samples) {
        const auto path = dir_ / ("s" + std::to_string(index) + ".wav");
        std::vector<uint8_t> pcm(samples * 2, 0);
        EXPECT_TRUE(writePcmToMultichannelWav(pcm, path, 1, kRate).isSuccess());
        return path;
    }

    WavAudioInfo stitch(const std::vector<std::filesystem::path> &parts) {
        const auto out = dir_ / "exchange.wav";
        EXPECT_TRUE(stitchMultichannelWavs(parts, out, {}).isSuccess());
        return readWavAudioInfo(out).getValue().value();
    }

    std::filesystem::path dir_;
};

Track trackFor(const std::string &creatureId, int part, std::size_t frames) {
    Track track;
    track.creature_id = creatureId;
    for (std::size_t f = 0; f < frames; ++f)
        track.frames.push_back(creatureId.substr(0, 1) + ":" + std::to_string(part) + ":" + std::to_string(f));
    return track;
}

Animation sentence(int part, std::size_t frames, std::vector<std::string> creatures,
                   uint32_t msPerFrame = kMsPerFrame) {
    Animation animation;
    animation.id = util::generateUUID();
    animation.metadata.animation_id = animation.id;
    animation.metadata.title = "Beaky - s" + std::to_string(part);
    animation.metadata.milliseconds_per_frame = msPerFrame;
    animation.metadata.sound_file = "/somewhere/s" + std::to_string(part) + ".wav";
    animation.metadata.number_of_frames = static_cast<uint32_t>(frames);
    animation.metadata.render_seed = 1234;
    for (const auto &creature : creatures)
        animation.tracks.push_back(trackFor(creature, part, frames));
    return animation;
}

AdHocExchange exchangeOf(std::size_t parts) {
    AdHocExchange exchange;
    exchange.session_id = "11111111-2222-4333-8444-555555555555";
    exchange.creature_id = kBeaky;
    exchange.creature_name = "Beaky";
    exchange.status = EXCHANGE_STATUS_READY;
    exchange.title = "Beaky - Somebody's at the door!";
    exchange.transcript = "Somebody's at the door! I can see them!";
    exchange.sound_file = "/var/cache/creature-server/adhoc/1111/1111.wav";
    for (std::size_t i = 0; i < parts; ++i)
        exchange.parts.push_back({static_cast<uint32_t>(i + 1), util::generateUUID(), "words", 0, "", ""});
    return exchange;
}

TEST_F(ExchangeAnimationTest, PartWavsSitBesideTheStitchedWav) {
    EXPECT_EQ(exchangePartWavPath("/cache/adhoc/abc/abc.wav", 3), std::filesystem::path("/cache/adhoc/abc/s3.wav"));
}

TEST_F(ExchangeAnimationTest, ReadsExactPartLengthsFromThePartWavs) {
    // 1.5 frames and 2.25 frames of audio: lengths no millisecond count holds.
    const std::vector<std::filesystem::path> parts{writePart(1, 1440), writePart(2, 2160 + 7)};
    const auto stitched = stitch(parts);

    // Deliberately wrong durations, so only the WAVs can produce this answer.
    const auto samples = exchangePartSamples(parts, {1, 1}, stitched);
    ASSERT_TRUE(samples.isSuccess()) << samples.getError()->getMessage();
    EXPECT_EQ(samples.getValue().value(), (std::vector<uint64_t>{1440, 2167}));
}

TEST_F(ExchangeAnimationTest, FallsBackToDurationsAndEndsExactlyOnTheStitchedWav) {
    const std::vector<std::filesystem::path> parts{writePart(1, 1440 + 20), writePart(2, 2167)};
    const auto stitched = stitch(parts);
    std::filesystem::remove(parts[0]); // pruned since

    // duration_ms is the floor: 1460 samples is 30.4 ms, recorded as 30.
    const auto samples = exchangePartSamples(parts, {30, 45}, stitched);
    ASSERT_TRUE(samples.isSuccess()) << samples.getError()->getMessage();
    const auto value = samples.getValue().value();
    ASSERT_EQ(value.size(), 2u);
    EXPECT_EQ(value[0], 1440u);
    EXPECT_EQ(value[0] + value[1], stitched.sampleFrames()); // the last part takes the remainder
}

TEST_F(ExchangeAnimationTest, FallsBackWhenPartWavsDoNotAddUpToTheStitchedWav) {
    const std::vector<std::filesystem::path> parts{writePart(1, 960), writePart(2, 960)};
    const auto stitched = stitch(parts);
    writePart(2, 4800); // overwritten since: no longer what was stitched

    const auto samples = exchangePartSamples(parts, {20, 20}, stitched);
    ASSERT_TRUE(samples.isSuccess());
    EXPECT_EQ(samples.getValue().value(), (std::vector<uint64_t>{960, 960}));
}

TEST_F(ExchangeAnimationTest, RefusesDurationsLongerThanTheStitchedWav) {
    const std::vector<std::filesystem::path> parts{writePart(1, 960), writePart(2, 960)};
    const auto stitched = stitch(parts);
    std::filesystem::remove(parts[0]);
    EXPECT_FALSE(exchangePartSamples(parts, {500, 20}, stitched).isSuccess());
    EXPECT_FALSE(exchangePartSamples({}, {}, stitched).isSuccess());
    EXPECT_FALSE(exchangePartSamples(parts, {20}, stitched).isSuccess());
}

TEST_F(ExchangeAnimationTest, BuildsOneAnimationTimedToTheStitchedAudio) {
    // Each sentence rendered ceil() frames: 2 frames for 1.5 frames of audio.
    // Stitched, three of them are 4.5 frames of audio, so 4 frames, not 6.
    const auto exchange = exchangeOf(3);
    const std::vector<Animation> sentences{sentence(1, 2, {kBeaky}), sentence(2, 2, {kBeaky}),
                                           sentence(3, 2, {kBeaky})};
    const std::string id = "30000000-0000-4000-8000-000000000001";

    const auto built = buildExchangeAnimation(exchange, sentences, {1440, 1440, 1440}, kRate, id);
    ASSERT_TRUE(built.isSuccess()) << built.getError()->getMessage();
    const auto animation = built.getValue().value();
    EXPECT_EQ(animation.id, id);
    EXPECT_EQ(animation.metadata.animation_id, id);
    EXPECT_EQ(animation.metadata.title, exchange.title);
    EXPECT_EQ(animation.metadata.sound_file, exchange.sound_file);
    EXPECT_EQ(animation.metadata.note, exchange.transcript);
    EXPECT_EQ(animation.metadata.milliseconds_per_frame, kMsPerFrame);
    EXPECT_TRUE(animation.metadata.multitrack_audio);
    EXPECT_EQ(animation.metadata.render_seed, 1234u); // provenance from the first sentence
    EXPECT_EQ(animation.metadata.number_of_frames, 4u);
    ASSERT_EQ(animation.tracks.size(), 1u);
    EXPECT_EQ(animation.tracks[0].creature_id, kBeaky);
    EXPECT_EQ(animation.tracks[0].animation_id, id);
    // frames [0,1) from s1, [1,3) from s2, [3,4) from s3
    EXPECT_EQ(animation.tracks[0].frames, (std::vector<std::string>{"a:1:0", "a:2:0", "a:2:1", "a:3:0"}));
}

TEST_F(ExchangeAnimationTest, KeepsEveryPerformerOfADialogOnItsOwnTrack) {
    const auto exchange = exchangeOf(2);
    const std::vector<Animation> sentences{sentence(1, 3, {kBeaky, kMango}), sentence(2, 2, {kMango, kBeaky})};

    const auto built = buildExchangeAnimation(exchange, sentences, {3 * 960, 2 * 960}, kRate, util::generateUUID());
    ASSERT_TRUE(built.isSuccess()) << built.getError()->getMessage();
    const auto animation = built.getValue().value();
    ASSERT_EQ(animation.tracks.size(), 2u);
    EXPECT_EQ(animation.tracks[1].creature_id, kMango);
    EXPECT_EQ(animation.tracks[1].frames.back(), "b:2:1");
    EXPECT_EQ(animation.metadata.number_of_frames, 5u);
}

TEST_F(ExchangeAnimationTest, FallsBackToTheSessionForAnUntitledExchange) {
    auto exchange = exchangeOf(1);
    exchange.title.clear();
    const auto built = buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky})}, {960}, kRate, util::generateUUID());
    ASSERT_TRUE(built.isSuccess());
    EXPECT_EQ(built.getValue()->metadata.title, "Exchange 11111111-2222-4333-8444-555555555555");
}

TEST_F(ExchangeAnimationTest, RefusesPartsThatDoNotLineUp) {
    const auto exchange = exchangeOf(2);
    const auto id = util::generateUUID();
    EXPECT_FALSE(buildExchangeAnimation(exchange, {}, {}, kRate, id).isSuccess());
    EXPECT_FALSE(buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky})}, {960}, kRate, id).isSuccess());
    EXPECT_FALSE(
        buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky}), sentence(2, 1, {kBeaky})}, {960}, kRate, id)
            .isSuccess());
    // Mixed frame rates can't share one timeline.
    EXPECT_FALSE(buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky}), sentence(2, 1, {kBeaky}, 10)}, {960, 960},
                                        kRate, id)
                     .isSuccess());
    EXPECT_FALSE(buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky}, 0), sentence(2, 1, {kBeaky}, 0)},
                                        {960, 960}, kRate, id)
                     .isSuccess());
    // A later sentence missing a performer the first one had.
    EXPECT_FALSE(buildExchangeAnimation(exchange, {sentence(1, 1, {kBeaky, kMango}), sentence(2, 1, {kBeaky})},
                                        {960, 960}, kRate, id)
                     .isSuccess());
}

} // namespace
} // namespace creatures::voice
