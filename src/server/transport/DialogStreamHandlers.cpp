#include "server/transport/DialogStreamHandlers.h"

#include <chrono>
#include <filesystem>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>
#include <vector>

#include <fmt/format.h>
#include <nlohmann/json.hpp>

#include "api/DialogStreamContracts.h"
#include "api/JsonResponse.h"
#include "server/animation/SessionManager.h"
#include "server/config.h"
#include "server/config/Configuration.h"
#include "server/database.h"
#include "server/storage/Storage.h"
#include "server/transport/AnimationHandlers.h"
#include "server/transport/HandlerSupport.h"
#include "server/voice/ExchangeAnimation.h"
#include "server/voice/StreamingAdHocSession.h"
#include "util/ObservabilityManager.h"
#include "util/cache.h"
#include "util/helpers.h"
#include "util/uuidUtils.h"

namespace creatures {
extern std::shared_ptr<Configuration> config;
extern std::shared_ptr<Database> db;
extern std::shared_ptr<ObservabilityManager> observability;
extern std::shared_ptr<SessionManager> sessionManager;
extern std::shared_ptr<ObjectCache<creatureId_t, universe_t>> creatureUniverseMap;
} // namespace creatures

namespace creatures::transport {
namespace {

// One rebuild at a time per exchange, so two replays of the same pre-#289
// exchange can't each publish their own copy of its animation, while
// rebuilds of different exchanges don't wait on each other.
std::mutex exchangeRebuildLocksMutex;
std::unordered_map<std::string, std::weak_ptr<std::mutex>> exchangeRebuildLocks;

std::shared_ptr<std::mutex> exchangeRebuildLock(const std::string &sessionId) {
    std::lock_guard<std::mutex> guard(exchangeRebuildLocksMutex);
    for (auto iterator = exchangeRebuildLocks.begin(); iterator != exchangeRebuildLocks.end();) {
        iterator = iterator->second.expired() ? exchangeRebuildLocks.erase(iterator) : std::next(iterator);
    }
    auto &slot = exchangeRebuildLocks[sessionId];
    auto lock = slot.lock();
    if (!lock) {
        lock = std::make_shared<std::mutex>();
        slot = lock;
    }
    return lock;
}

std::string exchangeLabel(const AdHocExchange &exchange) {
    return exchange.title.empty() ? fmt::format("exchange {}", exchange.session_id)
                                  : fmt::format("exchange '{}'", exchange.title);
}

/// Build, publish and record the whole-exchange animation for an exchange
/// finished before #289. Answers the response to send when it can't.
std::variant<Animation, PreparedResponse> rebuildExchangeAnimation(const AdHocExchange &exchange,
                                                                   const std::shared_ptr<OperationSpan> &operation,
                                                                   const std::shared_ptr<OperationSpan> &span) {
    const auto label = exchangeLabel(exchange);
    std::vector<Animation> partAnimations;
    partAnimations.reserve(exchange.parts.size());
    for (const auto &part : exchange.parts) {
        const auto partResult = creatures::db->getAdHocAnimation(part.animation_id, operation);
        if (!partResult.isSuccess()) {
            const auto error = partResult.getError().value();
            if (error.getCode() == ServerError::NotFound)
                return errorStatus(
                    410, fmt::format("The sentence animations for {} have expired, so it can't be replayed", label),
                    span, "ExchangeExpired");
            return serverErrorStatus(error, span);
        }
        partAnimations.push_back(partResult.getValue().value());
    }

    const auto stitchedResult = voice::readWavAudioInfo(exchange.sound_file);
    if (!stitchedResult.isSuccess())
        return errorStatus(
            500, fmt::format("Can't read the audio for {}: {}", label, stitchedResult.getError()->getMessage()), span,
            "ExchangeAudioUnreadable");
    const auto stitched = stitchedResult.getValue().value();

    std::vector<std::filesystem::path> partWavs;
    std::vector<uint64_t> partDurations;
    for (const auto &part : exchange.parts) {
        partWavs.push_back(voice::exchangePartWavPath(exchange.sound_file, part.index));
        partDurations.push_back(part.duration_ms);
    }
    const auto samplesResult = voice::exchangePartSamples(partWavs, partDurations, stitched);
    if (!samplesResult.isSuccess())
        return errorStatus(
            422, fmt::format("Can't time {} against its audio: {}", label, samplesResult.getError()->getMessage()),
            span, "ExchangeRebuildFailed");

    const auto built = voice::buildExchangeAnimation(exchange, partAnimations, samplesResult.getValue().value(),
                                                     stitched.sampleRate, util::generateUUID());
    if (!built.isSuccess())
        return errorStatus(422, fmt::format("Can't rebuild {} for replay: {}", label, built.getError()->getMessage()),
                           span, "ExchangeRebuildFailed");
    const auto animation = built.getValue().value();

    const auto published = creatures::storage::publishAdHocAnimation(animation, operation);
    if (!published.isSuccess()) {
        const auto error = published.getError().value();
        // The store refusing what we built (too long, say) is not the
        // client's fault, so it must not come back as a 400.
        if (error.getCode() == ServerError::InvalidData)
            return errorStatus(422,
                               fmt::format("Can't store the replay animation for {}: {}", label, error.getMessage()),
                               span, "ExchangeRebuildFailed");
        return serverErrorStatus(error, span);
    }

    // The animation is stored either way; failing to remember it only means
    // the next replay rebuilds it again, so this never stops the replay.
    const auto recorded =
        creatures::storage::recordAdHocExchangeAnimation(exchange.session_id, animation.id, operation);
    if (!recorded.isSuccess()) {
        warn("Replay of exchange {} built animation {} but couldn't record it: {}", exchange.session_id, animation.id,
             recorded.getError()->getMessage());
        if (span)
            span->setAttribute("exchange.animation.recorded", false);
    }
    if (span) {
        span->setAttribute("exchange.animation.rebuilt", true);
        span->setAttribute("animation.frames", static_cast<int64_t>(animation.metadata.number_of_frames));
    }
    info("Rebuilt the replay animation {} for exchange {} ({} parts)", animation.id, exchange.session_id,
         exchange.parts.size());
    return animation;
}

} // namespace

PreparedResponse startDialogStream(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    if (!creatures::config || !creatures::db)
        return errorStatus(500, "Streaming dialog unavailable: server dependencies missing", span);

    const auto parsed = parseBody(body, "dialog.stream.start", "dialog stream start request",
                                  api::dialogStreamStartRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span) {
        span->setAttribute("creature.id", canonicalUuid(request.creatureIds.front()));
        span->setAttribute("session.participants", static_cast<int64_t>(request.creatureIds.size()));
        span->setAttribute("stage.id", canonicalUuid(request.stageId));
    }

    voice::StreamingSessionConfig sessionConfig;
    sessionConfig.creatureIds = request.creatureIds;
    sessionConfig.stageId = request.stageId;
    sessionConfig.resumePlaylist = request.resumePlaylist;
    sessionConfig.dialog = true;
    auto &manager = voice::StreamingAdHocSessionManager::instance();
    const auto created = manager.createSession(std::move(sessionConfig), span);
    if (!created.isSuccess())
        return serverErrorStatus(created.getError().value(), span);
    const auto session = created.getValue().value();
    const auto started = session->start();
    if (!started.isSuccess()) {
        manager.removeSession(session->getSessionId());
        return serverErrorStatus(started.getError().value(), span);
    }

    const api::DialogStreamStartResponse response{session->getSessionId(), "started",
                                                  "Session started. Send turns via /turn, then call /finish.",
                                                  request.creatureIds, request.stageId};
    if (span) {
        span->setAttribute("session.id", session->getSessionId());
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::dialogStreamStartResponseToJson(response).dump());
}

PreparedResponse addDialogStreamTurn(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    const auto parsed =
        parseBody(body, "dialog.stream.turn", "dialog stream turn request", api::dialogStreamTurnRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span) {
        span->setAttribute("session.id", canonicalUuid(request.sessionId));
        span->setAttribute("creature.id", canonicalUuid(request.creatureId));
        span->setAttribute("text.length", static_cast<int64_t>(request.text.size()));
    }
    auto session = voice::StreamingAdHocSessionManager::instance().getSession(request.sessionId);
    if (!session)
        return errorStatus(404, "Session not found", span);
    const auto added = session->addTurn(request.creatureId, request.text, span);
    if (!added.isSuccess())
        return serverErrorStatus(added.getError().value(), span);
    const api::DialogStreamTurnResponse response{request.sessionId, "ok", session->getChunksReceived()};
    if (span) {
        span->setAttribute("text.chunks.received", static_cast<int64_t>(session->getChunksReceived()));
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::dialogStreamTurnResponseToJson(response).dump());
}

PreparedResponse finishDialogStream(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    const auto parsed = parseBody(body, "dialog.stream.finish", "dialog stream finish request",
                                  api::dialogStreamFinishRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span)
        span->setAttribute("session.id", canonicalUuid(request.sessionId));
    auto &manager = voice::StreamingAdHocSessionManager::instance();
    auto session = manager.getSession(request.sessionId);
    if (!session)
        return errorStatus(404, "Session not found", span);
    const auto completed = session->finish(span);
    if (!completed.isSuccess())
        return serverErrorStatus(completed.getError().value(), span);
    manager.removeSession(request.sessionId);
    const auto summary = completed.getValue().value();
    const api::DialogStreamFinishResponse response{request.sessionId,
                                                   "completed",
                                                   "Dialog played and stitched",
                                                   summary.exchangeAnimationId,
                                                   summary.lastAnimationId,
                                                   summary.partsRendered > 0,
                                                   summary.exchangeStatus,
                                                   summary.partsRendered,
                                                   summary.partsTotal};
    if (span) {
        span->setAttribute("exchange.status", summary.exchangeStatus);
        span->setAttribute("exchange.parts.rendered", static_cast<int64_t>(summary.partsRendered));
        span->setAttribute("exchange.parts.total", static_cast<int64_t>(summary.partsTotal));
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::dialogStreamFinishResponseToJson(response).dump());
}

PreparedResponse startStreamingAdHoc(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    if (!creatures::config || !creatures::db)
        return errorStatus(500, "Streaming ad-hoc speech unavailable: server dependencies missing", span);
    const auto parsed = parseBody(body, "ad-hoc.stream.start", "streaming ad-hoc start request",
                                  api::streamingAdHocStartRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span) {
        span->setAttribute("creature.id", canonicalUuid(request.creatureId));
        span->setAttribute("playback.resume.playlist", request.resumePlaylist);
    }
    auto &manager = voice::StreamingAdHocSessionManager::instance();
    const auto created = manager.createSession(request.creatureId, request.resumePlaylist, span);
    if (!created.isSuccess())
        return serverErrorStatus(created.getError().value(), span);
    const auto session = created.getValue().value();
    const auto started = session->start();
    if (!started.isSuccess()) {
        manager.removeSession(session->getSessionId());
        return serverErrorStatus(started.getError().value(), span);
    }
    const api::StreamingAdHocStartResponse response{session->getSessionId(), "started",
                                                    "Session started. Send text chunks via /text, then call /finish."};
    if (span) {
        span->setAttribute("session.id", session->getSessionId());
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::streamingAdHocStartResponseToJson(response).dump());
}

PreparedResponse addStreamingAdHocText(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    const auto parsed = parseBody(body, "ad-hoc.stream.text", "streaming ad-hoc text request",
                                  api::streamingAdHocTextRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span) {
        span->setAttribute("session.id", canonicalUuid(request.sessionId));
        span->setAttribute("text.length", static_cast<int64_t>(request.text.size()));
    }
    auto session = voice::StreamingAdHocSessionManager::instance().getSession(request.sessionId);
    if (!session)
        return errorStatus(404, "Session not found", span);
    const auto added = session->addText(request.text, span);
    if (!added.isSuccess())
        return serverErrorStatus(added.getError().value(), span);
    const api::StreamingAdHocTextResponse response{request.sessionId, "ok", session->getChunksReceived()};
    if (span) {
        span->setAttribute("text.chunks.received", static_cast<int64_t>(session->getChunksReceived()));
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::streamingAdHocTextResponseToJson(response).dump());
}

PreparedResponse finishStreamingAdHoc(const std::string &body, const std::shared_ptr<OperationSpan> &span) {
    const auto parsed = parseBody(body, "ad-hoc.stream.finish", "streaming ad-hoc finish request",
                                  api::streamingAdHocFinishRequestFromJson, span);
    if (!parsed.isSuccess())
        return serverErrorStatus(parsed.getError().value(), span);
    const auto request = parsed.getValue().value();
    if (span)
        span->setAttribute("session.id", canonicalUuid(request.sessionId));
    auto &manager = voice::StreamingAdHocSessionManager::instance();
    auto session = manager.getSession(request.sessionId);
    if (!session)
        return errorStatus(404, "Session not found", span);
    const auto completed = session->finish(span);
    if (!completed.isSuccess())
        return serverErrorStatus(completed.getError().value(), span);
    manager.removeSession(request.sessionId);
    const auto summary = completed.getValue().value();
    const api::StreamingAdHocFinishResponse response{request.sessionId,
                                                     "completed",
                                                     "Speech generated and playback triggered",
                                                     summary.lastAnimationId,
                                                     summary.partsRendered > 0,
                                                     summary.exchangeStatus,
                                                     summary.partsRendered,
                                                     summary.partsTotal};
    if (span) {
        span->setAttribute("exchange.status", summary.exchangeStatus);
        span->setAttribute("exchange.parts.rendered", static_cast<int64_t>(summary.partsRendered));
        span->setAttribute("exchange.parts.total", static_cast<int64_t>(summary.partsTotal));
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::streamingAdHocFinishResponseToJson(response).dump());
}

PreparedResponse listStreamingAdHocExchanges(const std::string &limitValue,
                                             const std::shared_ptr<OperationSpan> &span) {
    if (!creatures::db)
        return errorStatus(500, "Ad-hoc exchange listing unavailable: database missing", span);
    int limit = api::DEFAULT_AD_HOC_EXCHANGE_LIMIT;
    if (!limitValue.empty()) {
        const auto parsed = api::adHocExchangeLimitFromString(limitValue);
        if (!parsed.isSuccess())
            return serverErrorStatus(parsed.getError().value(), span);
        limit = parsed.getValue().value();
    }
    if (span)
        span->setAttribute("query.limit", static_cast<int64_t>(limit));
    auto operation =
        creatures::observability
            ? creatures::observability->createChildOperationSpan("StreamingAdHocController.listExchanges", span)
            : nullptr;
    const auto result = creatures::db->listAdHocExchanges(limit, operation);
    if (!result.isSuccess())
        return serverErrorStatus(result.getError().value(), span);
    const auto records = result.getValue().value();
    auto values = nlohmann::json::array();
    for (const auto &record : records) {
        std::optional<std::string> finishedAt;
        if (record.exchange.finished_at_ms > 0) {
            finishedAt = formatTimeISO8601(
                std::chrono::system_clock::time_point(std::chrono::milliseconds(record.exchange.finished_at_ms)));
        }
        values.push_back(
            api::adHocExchangeResponseToJson(record.exchange, formatTimeISO8601(record.createdAt), finishedAt));
    }
    if (operation)
        operation->setSuccess();
    if (span) {
        span->setAttribute("exchanges.count", static_cast<int64_t>(records.size()));
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::listResponseToJson(values, [](const auto &value) { return value; }).dump());
}

PreparedResponse getStreamingAdHocExchange(const std::string &sessionId, const std::shared_ptr<OperationSpan> &span) {
    if (!creatures::db)
        return errorStatus(500, "Ad-hoc exchange lookup unavailable: database missing", span);
    if (!isUuidShape(sessionId))
        return errorStatus(400, "sessionId must be a UUID", span);
    const auto canonicalSessionId = canonicalUuid(sessionId);
    if (span)
        span->setAttribute("session.id", canonicalSessionId);
    auto operation =
        creatures::observability
            ? creatures::observability->createChildOperationSpan("StreamingAdHocController.getExchange", span)
            : nullptr;
    const auto result = creatures::db->getAdHocExchange(canonicalSessionId, operation);
    if (!result.isSuccess())
        return serverErrorStatus(result.getError().value(), span);
    const auto record = result.getValue().value();
    std::optional<std::string> finishedAt;
    if (record.exchange.finished_at_ms > 0) {
        finishedAt = formatTimeISO8601(
            std::chrono::system_clock::time_point(std::chrono::milliseconds(record.exchange.finished_at_ms)));
    }
    if (operation)
        operation->setSuccess();
    if (span) {
        span->setAttribute("exchange.status", record.exchange.status);
        span->setSuccess();
    }
    return PreparedResponse::json(
        200, api::adHocExchangeResponseToJson(record.exchange, formatTimeISO8601(record.createdAt), finishedAt).dump());
}

PreparedResponse replayStreamingAdHocExchange(const std::string &sessionId, const std::string &body,
                                              const std::shared_ptr<OperationSpan> &span) {
    // Checked before anything is built, so a rebuild never publishes for a
    // replay that couldn't play.
    if (!creatures::db || !creatures::sessionManager || !creatures::creatureUniverseMap)
        return errorStatus(500, "Exchange replay unavailable: server dependencies missing", span);
    if (!isUuidShape(sessionId))
        return errorStatus(400, "sessionId must be a UUID", span);
    if (!body.empty()) {
        const auto parsed = parseBody(body, "ad-hoc.stream.exchange.play", "exchange replay request",
                                      api::exchangeReplayRequestFromJson, span);
        if (!parsed.isSuccess())
            return serverErrorStatus(parsed.getError().value(), span);
    }
    const auto canonicalSessionId = canonicalUuid(sessionId);
    if (span)
        span->setAttribute("session.id", canonicalSessionId);
    auto operation =
        creatures::observability
            ? creatures::observability->createChildOperationSpan("StreamingAdHocController.replayExchange", span)
            : nullptr;

    auto lookup = creatures::db->getAdHocExchange(canonicalSessionId, operation);
    if (!lookup.isSuccess()) {
        const auto error = lookup.getError().value();
        if (error.getCode() == ServerError::NotFound)
            return errorStatus(404, fmt::format("No exchange {}; it may have expired", canonicalSessionId), span,
                               "NotFound");
        return serverErrorStatus(error, span);
    }
    auto exchange = lookup.getValue().value().exchange;
    const auto label = exchangeLabel(exchange);
    if (span)
        span->setAttribute("exchange.status", exchange.status);

    if (exchange.status == EXCHANGE_STATUS_STREAMING)
        return errorStatus(409, fmt::format("The {} is still streaming; replay it once it finishes", label), span,
                           "ExchangeStillStreaming");
    if (exchange.parts.empty() || exchange.sound_file.empty())
        return errorStatus(422, fmt::format("The {} has no rendered speech to replay", label), span,
                           "ExchangeNotReplayable");
    std::error_code existsError;
    const bool audioExists = std::filesystem::exists(exchange.sound_file, existsError);
    if (existsError)
        return errorStatus(500, fmt::format("Can't check the audio for {}: {}", label, existsError.message()), span,
                           "ExchangeAudioUnreadable");
    if (!audioExists)
        return errorStatus(410, fmt::format("The audio for {} has been cleaned up, so it can't be replayed", label),
                           span, "ExchangeExpired");

    const auto loadStored = [&](const std::string &animationId) -> std::variant<Animation, PreparedResponse> {
        const auto stored = creatures::db->getAdHocAnimation(animationId, operation);
        if (!stored.isSuccess()) {
            const auto error = stored.getError().value();
            if (error.getCode() == ServerError::NotFound)
                return errorStatus(410, fmt::format("The animation for {} has expired, so it can't be replayed", label),
                                   span, "ExchangeExpired");
            return serverErrorStatus(error, span);
        }
        return stored.getValue().value();
    };

    std::optional<Animation> animation;
    if (!exchange.animation_id.empty()) {
        auto stored = loadStored(exchange.animation_id);
        if (auto *response = std::get_if<PreparedResponse>(&stored))
            return std::move(*response);
        animation = std::get<Animation>(std::move(stored));
    } else {
        // Finished before #289: build it now, once. Look again under the lock
        // in case a replay that was waiting on it has just built it.
        const auto rebuildMutex = exchangeRebuildLock(canonicalSessionId);
        std::lock_guard<std::mutex> rebuildLock(*rebuildMutex);
        auto again = creatures::db->getAdHocExchange(canonicalSessionId, operation);
        if (again.isSuccess() && !again.getValue()->exchange.animation_id.empty()) {
            exchange = again.getValue()->exchange;
            auto stored = loadStored(exchange.animation_id);
            if (auto *response = std::get_if<PreparedResponse>(&stored))
                return std::move(*response);
            animation = std::get<Animation>(std::move(stored));
        } else {
            auto rebuilt = rebuildExchangeAnimation(exchange, operation, span);
            if (auto *response = std::get_if<PreparedResponse>(&rebuilt))
                return std::move(*response);
            animation = std::get<Animation>(std::move(rebuilt));
        }
    }

    auto started = startAdHocPlayback(*animation, span);
    if (auto *response = std::get_if<PreparedResponse>(&started))
        return std::move(*response);
    const auto playback = std::get<AdHocPlaybackStarted>(started);
    if (operation)
        operation->setSuccess();
    if (span) {
        span->setAttribute("exchange.animation.id", animation->id);
        span->setSuccess();
    }
    return PreparedResponse::json(200, api::jsonToString(api::statusResponseToJson(api::makeStatusResponse(
                                           200,
                                           fmt::format("Replaying {} ({:.1f}s) for {} creature(s) on universe {}",
                                                       label, static_cast<double>(exchange.duration_ms) / 1000.0,
                                                       playback.creatureCount, playback.universe),
                                           api::STATUS_OK, playback.sessionId))));
}

} // namespace creatures::transport
