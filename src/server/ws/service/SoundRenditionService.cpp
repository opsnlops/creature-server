#include "server/ws/service/SoundRenditionService.h"

#include <algorithm>

#include <fmt/format.h>

#include "server/audio/MonoWavDownmixer.h"
#include "server/audio/Mp3Writer.h"
#include "server/audio/OggOpusWriter.h"
#include "server/voice/IxmlReader.h"
#include "server/voice/PcmWavWriter.h"

namespace creatures::ws {

namespace {

// Everything we make comes from the workshop — used for the album and the "band"
// (ALBUMARTIST/TPE2), and as the artist when no performers are identifiable (#148).
constexpr const char *kWorkshopName = "April's Creature Workshop";

// The performing characters, in order of first appearance: script speakers when we have a
// script, otherwise the creature track lanes (skipping the BGM music lane).
std::string performerList(const creatures::voice::WavProvenance &provenance) {
    std::vector<std::string> names;
    const auto addName = [&names](const std::string &name) {
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end()) {
            names.push_back(name);
        }
    };
    for (const auto &line : provenance.script) {
        addName(line.speaker);
    }
    if (names.empty()) {
        for (const auto &track : provenance.tracks) {
            if (track.name != "BGM") {
                addName(track.name);
            }
        }
    }
    std::string joined;
    for (const auto &name : names) {
        if (!joined.empty()) {
            joined += ", ";
        }
        joined += name;
    }
    return joined;
}

} // namespace

SoundRenditionService::Comments SoundRenditionService::provenanceTags(const creatures::voice::WavProvenance &provenance,
                                                                      const std::string &artistOverride) {
    Comments comments;
    const auto add = [&](const char *key, const std::string &value) {
        if (!value.empty()) {
            comments.emplace_back(key, value);
        }
    };
    add("TITLE", provenance.title);
    // Display metadata so players don't show "Unknown Artist" (#148). The MP3 writer maps
    // these keys onto the standard ID3 frames; the Ogg writer passes them through as
    // standard Vorbis comments.
    //
    // Script speakers are the cast when a script exists. Without one, an
    // animation-document override beats lane inference — the iXML TRACK_LIST
    // is a channel map, and legacy files name lanes whose creatures don't
    // perform in this piece (#153).
    std::string performers = performerList(provenance);
    if (provenance.script.empty() && !artistOverride.empty()) {
        performers = artistOverride;
    }
    add("ARTIST", performers.empty() ? std::string{kWorkshopName} : performers);
    add("ALBUMARTIST", kWorkshopName);
    add("ALBUM", kWorkshopName);
    add("PUBLISHER", kWorkshopName);
    // Music wins the genre: a dialog with a score is a soundtrack, not plain
    // spoken word (April's call on #148).
    if (provenance.music) {
        add("GENRE", "Soundtrack");
    } else if (!provenance.script.empty()) {
        add("GENRE", "Spoken Word");
    }
    if (provenance.music) {
        const auto &modelId = provenance.music->modelId;
        add("COMPOSER", modelId.empty() ? std::string{"ElevenLabs Music"} : "ElevenLabs Music (" + modelId + ")");
    }
    add("SOURCE_SCRIPT_ID", provenance.sourceScriptId);
    // The rest of the WAV's iXML provenance rides along as TXXX frames / Vorbis
    // comments, so a shared file is fully traceable back to its render (#148).
    add("FILE_UID", provenance.fileUid);
    add("TAKE", provenance.take);
    if (provenance.circled) {
        add("CIRCLED", *provenance.circled ? "true" : "false");
    }
    if (!provenance.generationIds.empty()) {
        std::string ids;
        for (const auto &id : provenance.generationIds) {
            if (!ids.empty())
                ids += ", ";
            ids += id;
        }
        add("GENERATION_IDS", ids);
    }
    if (!provenance.tracks.empty()) {
        // The iXML may carry a complete 17-lane TRACK_LIST (recorders want the
        // full layout); the display tag only lists the lanes someone is on.
        std::string trackList;
        for (const auto &track : provenance.tracks) {
            if (track.name.empty())
                continue;
            if (!trackList.empty())
                trackList += "; ";
            trackList += std::to_string(track.channel) + ": " + track.name;
        }
        add("TRACK_LIST", trackList);
    }
    if (!provenance.script.empty()) {
        std::string script;
        for (const auto &line : provenance.script) {
            if (!script.empty())
                script += '\n';
            script += line.speaker + ": " + line.text;
        }
        add("DESCRIPTION", script);
        // The transcript doubles as lyrics (USLT in the MP3), so players with a lyrics
        // pane can show the dialog as it plays (#148).
        add("LYRICS", script);
    }
    if (provenance.music) {
        const auto &music = *provenance.music;
        add("MUSIC_PROMPT", music.prompt);
        add("MUSIC_MODEL_ID", music.modelId);
        if (music.sourceChannels > 0) {
            add("MUSIC_SOURCE_CHANNELS", std::to_string(music.sourceChannels));
        }
        add("MUSIC_CHANNEL_TRANSFORM", music.channelTransform);
        add("MUSIC_GENERATION_MODE", music.generationMode);
        add("MUSIC_REQUEST_KIND", music.requestKind);
        if (music.seed)
            add("MUSIC_SEED", std::to_string(*music.seed));
        add("MUSIC_FINETUNE_ID", music.finetuneId);
        if (music.finetuneStrength)
            add("MUSIC_FINETUNE_STRENGTH", fmt::format("{}", *music.finetuneStrength));
        add("MUSIC_STORED_FOR_INPAINTING", music.storedForInpainting ? "true" : "false");
        add("MUSIC_PIECE_ID", music.pieceId);
        add("MUSIC_BASE_VERSION_ID", music.baseVersionId);
        add("MUSIC_SECTIONS_JSON", music.sectionsJson);
        add("SOURCE_DIALOG_DURATION_MS", std::to_string(music.sourceDialogDurationMs));
        add("MUSIC_DURATION_EXTENSION_MS", std::to_string(music.durationExtensionMs));
        add("MUSIC_LENGTH_MS", std::to_string(music.musicLengthMs));
        add("MUSIC_GENERATION_ID", music.musicGenerationId);
        add("SOURCE_DIALOG_CACHE_KEY", music.sourceDialogCacheKey);
        if (music.sourceScriptUpdatedAt > 0) {
            add("SOURCE_SCRIPT_UPDATED_AT", std::to_string(music.sourceScriptUpdatedAt));
        }
        add("ELEVENLABS_SONG_ID", music.songId);
        add("ELEVENLABS_REQUEST_ID", music.requestId);
        add("MUSIC_REQUEST_JSON", music.requestJson);
        add("MUSIC_RESPONSE_METADATA_JSON", music.responseMetadataJson);
        add("MUSIC_COMPOSITION_PLAN_JSON", music.compositionPlanJson);
        add("MUSIC_SONG_METADATA_JSON", music.songMetadataJson);
        add("PCM_SHA256", music.pcmSha256);
        if (provenance.script.empty()) {
            add("DESCRIPTION", music.prompt);
        }
    }
    return comments;
}

creatures::voice::WavProvenance SoundRenditionService::monoWavProvenance(const creatures::voice::WavProvenance &source,
                                                                         const std::string &artistOverride) {
    auto provenance = source;
    // Same cast rule as the ARTIST tag (#153): script speakers, else the
    // animation's cast, else the lane names.
    std::string performers = performerList(source);
    if (source.script.empty() && !artistOverride.empty()) {
        performers = artistOverride;
    }
    provenance.tracks = {{1, performers.empty() ? std::string{"Mono mix"} : "Mono mix: " + performers}};
    return provenance;
}

creatures::Result<SoundRendition>
SoundRenditionService::renderMonoPcm(const std::vector<int16_t> &samples, int sampleRate,
                                     const creatures::voice::WavProvenance &provenance, SoundRenditionFormat format,
                                     const std::string &artistOverride) const {
    SoundRendition rendition;
    switch (format) {
    case SoundRenditionFormat::Wav: {
        // Lossless: the downmix as-is, never resampled, with the provenance
        // carried as iXML rather than ID3/Vorbis tags (#287).
        std::vector<uint8_t> pcm;
        pcm.reserve(samples.size() * 2);
        for (const auto sample : samples) {
            const auto bits = static_cast<uint16_t>(sample);
            pcm.push_back(static_cast<uint8_t>(bits & 0xFF));
            pcm.push_back(static_cast<uint8_t>((bits >> 8) & 0xFF));
        }
        const auto monoProvenance = monoWavProvenance(provenance, artistOverride);
        rendition.bytes = creatures::voice::wrapMonoPcmAsWav(pcm, static_cast<uint32_t>(sampleRate), &monoProvenance);
        rendition.mimeType = "audio/wav";
        rendition.extension = ".wav";
        return creatures::Result<SoundRendition>{std::move(rendition)};
    }
    case SoundRenditionFormat::Mp3:
    case SoundRenditionFormat::OggOpus:
        break;
    }

    const auto comments = provenanceTags(provenance, artistOverride);
    const bool mp3 = format == SoundRenditionFormat::Mp3;
    creatures::Result<std::vector<uint8_t>> encoded =
        mp3 ? creatures::audio::encodeMonoToMp3(samples, sampleRate, creatures::audio::kShareableMp3Bitrate, comments)
            : creatures::audio::encodeMonoToOggOpus(samples, sampleRate, creatures::audio::kShareableOpusBitrate,
                                                    comments);
    if (!encoded.isSuccess()) {
        return creatures::Result<SoundRendition>{encoded.getError().value()};
    }
    rendition.bytes = encoded.getValue().value();
    rendition.mimeType = mp3 ? "audio/mpeg" : "audio/ogg";
    rendition.extension = mp3 ? ".mp3" : ".ogg";
    return creatures::Result<SoundRendition>{std::move(rendition)};
}

creatures::Result<SoundRendition> SoundRenditionService::renderWav(const std::filesystem::path &wavPath,
                                                                   SoundRenditionFormat format,
                                                                   const MetadataProvider &fallback) const {
    auto mono = creatures::audio::loadWavAsMono(wavPath.string());
    if (!mono.isSuccess()) {
        return creatures::Result<SoundRendition>{mono.getError().value()};
    }
    creatures::voice::WavProvenance provenance;
    if (const auto ixml = creatures::voice::readIxmlChunk(wavPath)) {
        provenance = creatures::voice::parseIxmlProvenance(*ixml);
    }
    // Consult the fallback only when the iXML leaves a gap — fully-tagged
    // files (every modern render) never pay for the lookup.
    std::string artistOverride;
    if (fallback && (provenance.title.empty() || provenance.script.empty())) {
        const auto metadata = fallback();
        if (provenance.title.empty()) {
            provenance.title = metadata.title;
        }
        artistOverride = metadata.artist;
    }
    const auto value = mono.getValue().value();
    return renderMonoPcm(value.samples, value.sampleRate, provenance, format, artistOverride);
}

} // namespace creatures::ws
