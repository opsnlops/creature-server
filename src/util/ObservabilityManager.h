#pragma once

#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>

// Disable shadow warnings for OpenTelemetry headers (third-party code)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"

#include <opentelemetry/context/context.h>
#include <opentelemetry/nostd/shared_ptr.h>
#include <opentelemetry/nostd/unique_ptr.h>
#include <opentelemetry/trace/provider.h>
#include <opentelemetry/trace/span.h>
#include <opentelemetry/trace/tracer.h>

// Metrics headers for v1.21.0
#include <opentelemetry/metrics/meter.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/metrics/sync_instruments.h>

#pragma GCC diagnostic pop

#include "server/namespace-stuffs.h"
#include "util/Result.h"

namespace creatures {

// Forward declarations
class RequestSpan;
class OperationSpan;
class SpanParent;
class SamplingSpan;

/**
 * A wrapper around OpenTelemetry for the Creature Server
 *
 * This class provides a clean interface for creating traces and spans,
 * and also handles metrics export through the existing event loop system.
 * Integrates with existing patterns and infrastructure.
 */
class ObservabilityManager {
  public:
    ObservabilityManager();
    ~ObservabilityManager() = default;

    /**
     * Initialize the OpenTelemetry provider with Honeycomb endpoint
     *
     * @param serviceName The name of this service (e.g., "creature-server")
     * @param serviceVersion The version string
     * @param honeycombApiKey Your Honeycomb API key
     * @param honeycombDataset The Honeycomb dataset name
     */
    void initialize(const std::string &serviceName, const std::string &serviceVersion,
                    const std::string &honeycombApiKey = "", const std::string &honeycombDataset = "creature-server");

    /**
     * Create a new span for an HTTP request
     *
     * @param operationName The name of the operation (e.g., "GET
     * /api/v1/animation")
     * @param httpMethod The HTTP method (GET, POST, etc.)
     * @param httpUrl The full URL path
     * @return A unique pointer to the span (RAII cleanup)
     */
    std::shared_ptr<RequestSpan> createRequestSpan(const std::string &operationName, const std::string &httpMethod,
                                                   const std::string &httpUrl, const std::string &traceparent = "");

    /**
     * Create a child span for database operations, service calls, etc.
     *
     * @param operationName The name of the operation
     * @param parentSpan The parent span (optional)
     * @return A unique pointer to the span
     */
    std::shared_ptr<OperationSpan> createOperationSpan(const std::string &operationName,
                                                       std::shared_ptr<RequestSpan> parentSpan = nullptr);

    /**
     * Create an operation span that shares the same trace as a request span but
     * is not a child of it. The span appears in the same trace in Honeycomb with
     * a link back to the originating request, but its lifetime is independent.
     *
     * Use this for long-running async work (like jobs) triggered by a short-lived
     * HTTP request. A parent-child relationship would show "(missing)" in Honeycomb
     * because the request span ends before the job completes.
     *
     * @param operationName The name of the operation
     * @param linkedSpan The request span to link to (shares its trace ID)
     * @return A shared pointer to the new span, or a plain root span if linkedSpan is null
     */
    std::shared_ptr<OperationSpan> createLinkedOperationSpan(const std::string &operationName,
                                                             std::shared_ptr<RequestSpan> linkedSpan);

    /**
     * Create a child operation span from another operation span
     *
     * @param operationName The name of the operation
     * @param parentSpan The parent operation span
     * @return A unique pointer to the span
     */
    std::shared_ptr<OperationSpan> createChildOperationSpan(const std::string &operationName,
                                                            std::shared_ptr<OperationSpan> parentSpan = nullptr);

    /**
     * Create a child operation span from a request span
     */
    std::shared_ptr<OperationSpan> createChildOperationSpan(const std::string &operationName,
                                                            std::shared_ptr<RequestSpan> parentSpan);

    /**
     * Transport-neutral variants. A SpanParent carries whichever span the caller
     * has (an oat++ RequestSpan or a uWS OperationSpan), so service APIs can be
     * called from either transport without a cast. An empty parent starts a
     * root span, as the typed overloads do.
     */
    std::shared_ptr<OperationSpan> createOperationSpan(const std::string &operationName, const SpanParent &parent);
    std::shared_ptr<OperationSpan> createChildOperationSpan(const std::string &operationName, const SpanParent &parent);
    std::shared_ptr<OperationSpan> createLinkedOperationSpan(const std::string &operationName,
                                                             const SpanParent &parent);

    /**
     * Create a sampling span that only exports traces under certain conditions
     *
     * @param operationName The name of the operation (e.g., "eventloop.frame")
     * @param samplingRate The percentage (0.0-1.0) of normal spans to export
     * @return A unique pointer to the sampling span
     */
    std::shared_ptr<SamplingSpan> createSamplingSpan(const std::string &operationName, double samplingRate = 0.0005);
    std::shared_ptr<SamplingSpan> createSamplingSpan(const std::string &operationName,
                                                     std::shared_ptr<OperationSpan> parentSpan,
                                                     double samplingRate = 0.0005);

    // Select one whole trace in N. Children inherit the decision even across
    // threads, while individual errors always export at their actual count.
    std::shared_ptr<OperationSpan> createSampledTrace(const std::string &operationName, uint32_t oneIn);

    /**
     * Export all metrics from the SystemCounters to OTel
     * This is designed to be called from your existing counter-send event!
     *
     * @param metrics The SystemCounters instance containing all current metric
     * values
     */
    void exportMetrics(const std::shared_ptr<class SystemCounters> &metrics);

    /**
     * Export current sensor data from all creatures to OTel as gauge metrics
     * This includes temperature and power readings with creature-specific attributes
     *
     * @param sensorDataCache The SensorDataCache instance containing current readings
     */
    void exportSensorMetrics(const std::shared_ptr<class SensorDataCache> &sensorDataCache);

    /**
     * Check if the manager is initialized and ready for use.
     */
    [[nodiscard]] bool isInitialized() const { return initialized_; }

  private:
    // Allow the event-loop test to supply an in-memory tracer without starting OTLP.
    friend class EventLoopTracingTest;

    // Tracing members
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Tracer> tracer_;

    // Metrics members
    opentelemetry::nostd::shared_ptr<opentelemetry::metrics::Meter> meter_;

    // Individual counter instruments - we'll create these once and reuse them
    // This avoids the overhead of looking them up every time we export
    // Connection admission. Active pinned at the configured limit while
    // refused climbs is the signature of issue #216.
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> httpConnectionsActiveGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> httpConnectionsRefusedGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> totalFramesCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> eventsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> framesStreamedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> dmxEventsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> animationsPlayedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> soundsPlayedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> playlistsStartedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> playlistsStoppedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> playlistsEventsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> playlistStatusRequestsCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> restRequestsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpEventsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpSendFailuresCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpSendFailuresSuppressedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpSendRecoveriesCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpCircuitBreakerTripsCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> rtpAudioLoadersActiveGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> rtpAudioLoadsQueuedGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpAudioLoadsAcceptedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpAudioLoadsCompletedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpAudioLoadsRejectedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpAudioLoadsCancelledCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> rtpAudioLoadsFailedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> localAudioPlaybacksActiveGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> localAudioPlaybacksQueuedGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksAcceptedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksCompletedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksReplacedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksRejectedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksStoppedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksFailedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> localAudioPlaybacksTimedOutCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> soundFilesServedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> websocketConnectionsProcessedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> websocketMessagesReceivedCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> websocketMessagesSentCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> websocketPingsSentCounter_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Counter<uint64_t>> websocketPongsReceivedCounter_;

    // Sensor metric instruments - gauges for current readings
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> boardTemperatureGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> sensorVoltageGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> sensorCurrentGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> sensorPowerGauge_;

    // Dynamixel servo telemetry gauges - keyed per servo (dxl.id)
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> dynamixelTemperatureGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> dynamixelLoadGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> dynamixelVoltageGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> dynamixelPositionGauge_;
    // 1 when the servo answered on the bus, 0 when it did not. Carried as
    // its own series because the other gauges are SKIPPED for an offline
    // servo, and an absent series alone cannot say whether the servo is
    // offline or the controller stopped reporting at all (issue #229).
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> dynamixelOnlineGauge_;

    // Host (controller computer) gauges, issue #276. Separate metric names
    // from the board's sensor gauges: the host's channel names come from its
    // device tree and could collide with a board channel's sensor.name.
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostTemperatureGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostVoltageGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostCurrentGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostPowerGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostUndervoltageGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostFanRpmGauge_;
    opentelemetry::nostd::unique_ptr<opentelemetry::metrics::Gauge<double>> hostFanPwmGauge_;

    bool initialized_;

    /**
     * Parse a W3C traceparent header into a SpanContext for remote parent propagation.
     *
     * @param traceparent The traceparent header value (e.g., "00-traceId-spanId-flags")
     * @return A valid SpanContext if parsing succeeded, an invalid one otherwise
     */
    static opentelemetry::trace::SpanContext parseTraceparent(const std::string &traceparent);

    /**
     * Initialize all the metric instruments
     * Called once during initialize() to set up all the counters
     */
    void initializeMetricInstruments();
};

/**
 * RAII wrapper for request spans with automatic status setting
 */
class RequestSpan {
  public:
    RequestSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span, const std::string &httpMethod,
                const std::string &httpUrl);
    ~RequestSpan();

    // No copy, move only
    RequestSpan(const RequestSpan &) = delete;
    RequestSpan &operator=(const RequestSpan &) = delete;
    RequestSpan(RequestSpan &&) = default;
    RequestSpan &operator=(RequestSpan &&) = default;

    /**
     * Set the HTTP response status
     */
    void setHttpStatus(int statusCode);

    /**
     * Add an attribute to the span
     */
    void setAttribute(const std::string &key, const std::string &value);
    void setAttribute(const std::string &key, int64_t value);
    void setAttribute(const std::string &key, bool value);
    // Without an explicit const char* overload, string literals decay to const char*
    // and the *bool* overload wins (standard pointer-to-bool conversion beats the
    // user-defined std::string conversion). Result: every setAttribute(key, "string")
    // call silently records `true`. Forward to the std::string version.
    void setAttribute(const std::string &key, const char *value) { setAttribute(key, std::string(value ? value : "")); }

    /**
     * Mark the request as failed with an error message
     */
    void setError(const std::string &errorMessage);

    /**
     * Record an exception that occurred during processing
     */
    void recordException(const std::exception &ex);

    /**
     * Get the underlying span for creating child spans
     */
    [[nodiscard]] opentelemetry::trace::Span *getSpan() const { return span_.get(); }

    /**
     * Get the span context for parent-child relationships
     */
    [[nodiscard]] opentelemetry::context::Context getContext() const { return context_; }

    // Make span_ accessible to ObservabilityManager for parent-child
    // relationships
    friend class ObservabilityManager;

  private:
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span_;
    opentelemetry::context::Context context_;
    bool statusSet_;
};

/**
 * RAII wrapper for operation spans (database calls, etc.)
 */
class OperationSpan {
  public:
    explicit OperationSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span);
    virtual ~OperationSpan();

    // No copy, move only
    OperationSpan(const OperationSpan &) = delete;
    OperationSpan &operator=(const OperationSpan &) = delete;
    OperationSpan(OperationSpan &&) = default;
    OperationSpan &operator=(OperationSpan &&) = default;

    /**
     * Mark the operation as successful
     */
    void setSuccess();

    /**
     * End (export) the span now, rather than waiting for the destructor.
     *
     * Idempotent — safe to call more than once; the destructor's End() becomes a
     * no-op afterward. Needed for spans whose owning object outlives the operation
     * (e.g. a job span held in JobManager's map for the process lifetime): without
     * an explicit end() at the terminal state, the span would never export.
     */
    void end();

    /**
     * Mark the operation as failed with an error message
     */
    virtual void setError(const std::string &errorMessage);

    /**
     * Add attributes
     */
    virtual void setAttribute(const std::string &key, const std::string &value);
    virtual void setAttribute(const std::string &key, int64_t value);
    virtual void setAttribute(const std::string &key, double value);
    void setAttribute(const std::string &key, int value);
    void setAttribute(const std::string &key, uint8_t value);
    void setAttribute(const std::string &key, uint16_t value);
    void setAttribute(const std::string &key, uint32_t value);
    virtual void setAttribute(const std::string &key, bool value);
    virtual void setAttribute(const std::string &key, framenum_t value);
    // const char* overload — see comment on RequestSpan::setAttribute above. Without
    // this, string literals fall through to the bool overload and record `true`.
    void setAttribute(const std::string &key, const char *value) { setAttribute(key, std::string(value ? value : "")); }

    /**
     * Record an exception
     */
    virtual void recordException(const std::exception &ex);

    /**
     * Get the span context for parent-child relationships
     */
    [[nodiscard]] opentelemetry::context::Context getContext() const { return context_; }

    /**
     * Get the underlying span for creating child spans
     */
    [[nodiscard]] opentelemetry::trace::Span *getSpan() const { return span_.get(); }

    /**
     * Return the trace_id of this span as a lowercase-hex string (32 chars), or empty
     * string if the span is invalid. Useful for stashing trace context on long-lived
     * runtime state (e.g. an ActivePattern that outlives the request) so later spans
     * can be linked back to the originating trace via attributes.
     */
    [[nodiscard]] std::string getTraceIdHex() const;

    /**
     * Return the span_id of this span as a lowercase-hex string (16 chars), or empty
     * string if the span is invalid.
     */
    [[nodiscard]] std::string getSpanIdHex() const;

  protected:
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span_;
    opentelemetry::context::Context context_;
    bool statusSet_;
    bool ended_ = false;

    // Independent of span_: promoting a failure cannot turn on later siblings.
    int64_t traceWeight_ = 1;
    bool traceSelected_ = true;
    bool forcedExport_ = false;
    friend class ObservabilityManager;
};

/**
 * The parent for a span that either transport may create. oat++ handlers hold
 * a RequestSpan; uWS application workers hold the OperationSpan that wraps
 * their request. Service and session APIs take this by value, so both compile
 * without a cross-framework cast, and `->` forwards the few attribute calls a
 * service makes on its caller's span. Empty means "no parent": a root span.
 */
class SpanParent {
  public:
    SpanParent() = default;
    SpanParent(std::nullptr_t) {}
    SpanParent(std::shared_ptr<RequestSpan> span) : request_(std::move(span)) {}
    SpanParent(std::shared_ptr<OperationSpan> span) : operation_(std::move(span)) {}

    explicit operator bool() const { return request_ != nullptr || operation_ != nullptr; }
    [[nodiscard]] const std::shared_ptr<RequestSpan> &request() const { return request_; }
    [[nodiscard]] const std::shared_ptr<OperationSpan> &operation() const { return operation_; }

    /** Lets `parentSpan->setAttribute(...)` read the same as it did with a shared_ptr. */
    const SpanParent *operator->() const { return this; }

    template <typename Value> void setAttribute(const std::string &key, Value &&value) const {
        if (request_) {
            request_->setAttribute(key, std::forward<Value>(value));
        } else if (operation_) {
            operation_->setAttribute(key, std::forward<Value>(value));
        }
    }
    void setError(const std::string &message) const {
        if (request_) {
            request_->setError(message);
        } else if (operation_) {
            operation_->setError(message);
        }
    }
    void recordException(const std::exception &ex) const {
        if (request_) {
            request_->recordException(ex);
        } else if (operation_) {
            operation_->recordException(ex);
        }
    }
    /** The OpenTelemetry span behind whichever side is set, or null. */
    [[nodiscard]] opentelemetry::trace::Span *getSpan() const {
        if (request_) {
            return request_->getSpan();
        }
        if (operation_) {
            return operation_->getSpan();
        }
        return nullptr;
    }

  private:
    std::shared_ptr<RequestSpan> request_;
    std::shared_ptr<OperationSpan> operation_;
};

/**
 * RAII wrapper for sampling spans that conditionally export traces
 *
 * This span type is designed for high-frequency operations like event loops.
 * It only exports traces when:
 * 1. An error occurs (always exported)
 * 2. Random sampling criteria is met (configurable percentage)
 * 3. Explicitly forced to export
 */
class SamplingSpan : public OperationSpan {
  public:
    SamplingSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span, double samplingRate,
                 bool shouldExport, opentelemetry::nostd::shared_ptr<opentelemetry::trace::Tracer> tracer = {},
                 std::string operationName = "sampling");
    ~SamplingSpan() override;

    // No copy, move only
    SamplingSpan(const SamplingSpan &) = delete;
    SamplingSpan &operator=(const SamplingSpan &) = delete;
    SamplingSpan(SamplingSpan &&) = default;
    SamplingSpan &operator=(SamplingSpan &&) = default;

    /**
     * Mark the operation as successful (may or may not export based on sampling)
     */
    void setSuccess();

    /**
     * Mark the operation as failed (always exports)
     */
    void setError(const std::string &errorMessage) override;

    /**
     * Force this span to be exported regardless of sampling
     */
    void forceExport();

    /**
     * Add attributes to the span
     */
    using OperationSpan::setAttribute;
    void setAttribute(const std::string &key, const std::string &value) override;
    void setAttribute(const std::string &key, int64_t value) override;
    void setAttribute(const std::string &key, double value) override;
    void setAttribute(const std::string &key, bool value) override;
    void setAttribute(const std::string &key, framenum_t value) override;

    /**
     * Record an exception (always exports)
     */
    void recordException(const std::exception &ex) override;

  private:
    using BufferedAttribute = std::variant<std::string, int64_t, double, bool>;

    friend class EventLoopTracingTest;
    void inheritSampling(int64_t weight);
    void reifySpan(const char *reason);
    void replayBufferedAttributes();

    std::optional<opentelemetry::trace::StartSpanOptions> deferredStart_;
    double samplingRate_;
    bool shouldExport_;
    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Tracer> tracer_;
    // Cached so the late-reify path on error / forceExport / recordException
    // can name the lazily created span correctly instead of falling back to
    // a single hardcoded "eventloop.frame".
    std::string operationName_;
    std::unordered_map<std::string, BufferedAttribute> bufferedAttributes_;

    // Allow access to ObservabilityManager for creating error spans
    friend class ObservabilityManager;
};

// Convenience macro for creating request spans
#define CREATE_REQUEST_SPAN(observability_manager, method, url)                                                        \
    auto span = observability_manager->createRequestSpan(method + " " + url, method, url)

/// Record an error on a span (message + error.type + error.code attributes) — the one
/// shared implementation of the pattern previously copy-pasted as a `setSpanError`
/// lambda in every database helper. Safe to call with a null span.
template <typename SpanT>
inline void recordSpanError(const std::shared_ptr<SpanT> &span, const std::string &msg, const std::string &type,
                            ServerError::Code code) {
    if (span) {
        span->setError(msg);
        span->setAttribute("error.type", type);
        span->setAttribute("error.code", static_cast<int64_t>(code));
        span->setAttribute("error.message", msg);
    }
}

} // namespace creatures
