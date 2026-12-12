#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <variant>

#include "server/transport/HttpTypes.h"

namespace creatures {
class OperationSpan;
struct Animation;
} // namespace creatures

namespace creatures::transport {
PreparedResponse listAnimations(const std::shared_ptr<OperationSpan> &span);
PreparedResponse listAdHocAnimations(const std::shared_ptr<OperationSpan> &span);
PreparedResponse getAnimation(const std::string &id, bool adHoc, const std::shared_ptr<OperationSpan> &span);
PreparedResponse upsertAnimation(const std::string &body, const std::shared_ptr<OperationSpan> &span);
PreparedResponse deleteAnimation(const std::string &id, const std::shared_ptr<OperationSpan> &span);
PreparedResponse playAnimation(const std::string &body, const std::shared_ptr<OperationSpan> &span);
PreparedResponse regenerateAnimationLipSync(const std::string &body, const std::shared_ptr<OperationSpan> &span);
PreparedResponse createAdHocAnimation(const std::string &body, bool autoPlay,
                                      const std::shared_ptr<OperationSpan> &span);
PreparedResponse interruptAnimation(const std::string &body, const std::shared_ptr<OperationSpan> &span);
PreparedResponse playPreparedAdHocAnimation(const std::string &body, const std::shared_ptr<OperationSpan> &span);

/// An ad-hoc animation that has started on the birds.
struct AdHocPlaybackStarted {
    std::string sessionId;
    uint32_t universe{0};
    std::size_t creatureCount{0};
};

/// Play a stored ad-hoc animation the way POST /animation/ad-hoc/play does:
/// resolve the universe from its tracks and take over only idle sessions,
/// starting on the next frame. Answers the error response to send when it
/// cannot (409 busy or unregistered, 422 no tracks or several universes).
std::variant<AdHocPlaybackStarted, PreparedResponse> startAdHocPlayback(const Animation &animation,
                                                                        const std::shared_ptr<OperationSpan> &span);
} // namespace creatures::transport
