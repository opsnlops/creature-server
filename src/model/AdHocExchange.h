#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "util/Result.h"
#include <nlohmann/json.hpp>

namespace creatures {

inline constexpr std::size_t MAX_AD_HOC_EXCHANGE_PARTS = 100;
inline constexpr std::size_t MAX_AD_HOC_EXCHANGE_TEXT_BYTES = 32 * 1024;
inline constexpr std::size_t MAX_AD_HOC_EXCHANGE_TRANSCRIPT_BYTES = 256 * 1024;
inline constexpr std::size_t MAX_AD_HOC_EXCHANGE_PARTICIPANTS = 8;

// Status values for an ad-hoc exchange (issue #150). Plain strings rather than
// an enum — they go straight into Mongo and API responses, and clients treat them as
// opaque labels.
inline constexpr const char *EXCHANGE_STATUS_STREAMING = "streaming"; // session open, sentences arriving
inline constexpr const char *EXCHANGE_STATUS_READY = "ready";         // finished, every sentence stitched
inline constexpr const char *EXCHANGE_STATUS_PARTIAL = "partial";     // finished, some sentences failed
inline constexpr const char *EXCHANGE_STATUS_FAILED = "failed";       // finished, nothing rendered

/// One sentence of a streamed ad-hoc exchange, in playback order.
struct AdHocExchangePart {
    uint32_t index{0}; // 1-based sentence index (matches the sN.wav filename)
    std::string animation_id;
    std::string text;
    uint64_t duration_ms{0};
    // Who said it (issue #186). Empty on records written before streamed
    // dialogs existed — those are single-creature, so the exchange's own
    // creature_id/creature_name apply.
    std::string creature_id;
    std::string creature_name;

    bool operator==(const AdHocExchangePart &) const = default;
};

/// One creature taking part in a streamed dialog (issue #186).
struct AdHocExchangeParticipant {
    std::string creature_id;
    std::string creature_name;
    uint16_t audio_channel{0}; // 1-based lane in the 17-channel WAV

    bool operator==(const AdHocExchangeParticipant &) const = default;
};

/// One completed (or in-flight) streaming ad-hoc session: everything a creature
/// said in one creature-agent-driven conversation turn. The durable record the
/// exchange-export endpoints serve from (issue #150). TTL'd alongside the
/// ad-hoc animations it references.
struct AdHocExchange {
    std::string session_id; // natural key; also the session directory name
    // The first participant. Kept single-valued (and required) so every
    // existing reader of the exchange list keeps decoding; `participants`
    // carries the whole cast of a streamed dialog (issue #186).
    std::string creature_id;
    std::string creature_name;
    std::vector<AdHocExchangeParticipant> participants; // empty on single-creature records written before #186
    std::string stage_id;                               // stage the dialog was aimed on; empty when none was bound
    std::string status{EXCHANGE_STATUS_STREAMING};
    std::string title;      // "<creature> - <timestamp> - <slug>"; empty until finalized
    std::string transcript; // full text, empty until finalized
    std::string sound_file; // ABSOLUTE path to the stitched WAV (AdHoc bucket rule)
    uint64_t duration_ms{0};
    int64_t finished_at_ms{0}; // epoch millis; 0 while streaming
    std::vector<AdHocExchangePart> parts;
    // The whole exchange as one ad-hoc animation whose sound_file is the
    // stitched WAV, so replaying it lines the birds up with that WAV exactly
    // (issue #289). Empty until one is built: on records written before
    // #289, and when the stitch or its publish failed.
    std::string animation_id;

    bool operator==(const AdHocExchange &) const = default;
};

nlohmann::json adHocExchangeToJson(const AdHocExchange &exchange);
Result<AdHocExchange> adHocExchangeFromJson(const nlohmann::json &json);

} // namespace creatures
