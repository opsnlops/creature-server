//
// Created by April White on 5/31/25.
//

#include "ObservabilityManager.h"
#include "MetricReaderOptions.h"

// Disable shadow warnings for OpenTelemetry headers (third-party code)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"

#include <opentelemetry/context/runtime_context.h>
#include <opentelemetry/exporters/otlp/otlp_http_exporter_factory.h>
#include <opentelemetry/exporters/otlp/otlp_http_exporter_options.h>
#include <opentelemetry/exporters/otlp/otlp_http_metric_exporter_factory.h>
#include <opentelemetry/exporters/otlp/otlp_http_metric_exporter_options.h>
#include <opentelemetry/metrics/provider.h>
#include <opentelemetry/sdk/metrics/export/periodic_exporting_metric_reader_factory.h>
#include <opentelemetry/sdk/metrics/meter_provider_factory.h>
#include <opentelemetry/sdk/metrics/push_metric_exporter.h>
#include <opentelemetry/sdk/resource/resource.h>
#include <opentelemetry/sdk/trace/batch_span_processor_factory.h>
#include <opentelemetry/sdk/trace/simple_processor_factory.h>
#include <opentelemetry/sdk/trace/tracer_provider_factory.h>
#include <opentelemetry/semconv/service_attributes.h>
#include <opentelemetry/trace/provider.h>

#pragma GCC diagnostic pop

#include <array>
#include <chrono>
#include <cmath>
#include <random>

#include "server/metrics/counters.h"
#include "server/namespace-stuffs.h"
#include "server/sensors/SensorDataCache.h"

namespace otlp = opentelemetry::exporter::otlp;
namespace trace_api = opentelemetry::trace;
namespace trace_sdk = opentelemetry::sdk::trace;
namespace metrics_api = opentelemetry::metrics;
namespace metrics_sdk = opentelemetry::sdk::metrics;
namespace resource = opentelemetry::sdk::resource;

namespace creatures {

ObservabilityManager::ObservabilityManager() : initialized_(false) {}

void ObservabilityManager::initialize(const std::string &serviceName, const std::string &serviceVersion,
                                      const std::string &honeycombApiKey, const std::string &honeycombDataset) {

    // Create resource attributes using semantic conventions
    auto resource_attributes =
        resource::ResourceAttributes{{opentelemetry::semconv::service::kServiceName, serviceName},
                                     {opentelemetry::semconv::service::kServiceVersion, serviceVersion}};
    auto resource = resource::Resource::Create(resource_attributes);

    // ============= TRACING SETUP =============

    // Configure OTLP HTTP exporter for Honeycomb traces
    otlp::OtlpHttpExporterOptions trace_exporter_options;
    if (!honeycombApiKey.empty()) {
        trace_exporter_options.url = "https://api.honeycomb.io/v1/traces";
        trace_exporter_options.http_headers.insert({"x-honeycomb-team", honeycombApiKey});
        trace_exporter_options.http_headers.insert({"x-honeycomb-dataset", honeycombDataset});
    } else {
        trace_exporter_options.url = "http://localhost:4318/v1/traces";
    }

    auto trace_exporter = otlp::OtlpHttpExporterFactory::Create(trace_exporter_options);
    auto trace_processor =
        trace_sdk::BatchSpanProcessorFactory::Create(std::move(trace_exporter), trace_sdk::BatchSpanProcessorOptions{});

    auto trace_provider_unique = trace_sdk::TracerProviderFactory::Create(std::move(trace_processor), resource);
    std::shared_ptr<trace_api::TracerProvider> trace_provider_std = std::move(trace_provider_unique);
    auto trace_provider_shared = opentelemetry::nostd::shared_ptr<trace_api::TracerProvider>(trace_provider_std);

    trace_api::Provider::SetTracerProvider(trace_provider_shared);
    tracer_ = trace_api::Provider::GetTracerProvider()->GetTracer(serviceName, serviceVersion);

    // ============= METRICS SETUP =============

    // Configure OTLP HTTP exporter for Honeycomb metrics
    otlp::OtlpHttpMetricExporterOptions metric_exporter_options;
    if (!honeycombApiKey.empty()) {
        metric_exporter_options.url = "https://api.honeycomb.io/v1/metrics";
        metric_exporter_options.http_headers.insert({"x-honeycomb-team", honeycombApiKey});
        // Append -metrics to the dataset name for metrics data
        metric_exporter_options.http_headers.insert({"x-honeycomb-dataset", honeycombDataset + "-metrics"});
    } else {
        metric_exporter_options.url = "http://localhost:4318/v1/metrics";
    }

    auto metric_exporter = otlp::OtlpHttpMetricExporterFactory::Create(metric_exporter_options);

    auto metric_reader =
        metrics_sdk::PeriodicExportingMetricReaderFactory::Create(std::move(metric_exporter), metricReaderOptions());

    // Create MeterProvider with proper API for v1.21.0
    auto view_registry = std::make_unique<metrics_sdk::ViewRegistry>();
    auto metric_provider = metrics_sdk::MeterProviderFactory::Create(std::move(view_registry), resource);

    // Add the reader to the provider
    auto *provider_ptr = static_cast<metrics_sdk::MeterProvider *>(metric_provider.get());
    provider_ptr->AddMetricReader(std::move(metric_reader));

    // Convert std::unique_ptr to opentelemetry::nostd::shared_ptr
    std::shared_ptr<metrics_api::MeterProvider> provider_std = std::move(metric_provider);
    auto provider_shared = opentelemetry::nostd::shared_ptr<metrics_api::MeterProvider>(provider_std);

    metrics_api::Provider::SetMeterProvider(provider_shared);
    meter_ = metrics_api::Provider::GetMeterProvider()->GetMeter(serviceName, serviceVersion);

    // Initialize all metric instruments
    initializeMetricInstruments();

    initialized_ = true;

    info("ObservabilityManager initialized successfully");
}

void ObservabilityManager::initializeMetricInstruments() {
    if (!meter_) {
        warn("Meter not initialized, can't create metric instruments");
        return;
    }

    // Create all the counter instruments
    // Using Counter since these are monotonic increasing values
    totalFramesCounter_ = meter_->CreateUInt64Counter("creature_server_total_frames",
                                                      "Total number of frames processed by the event loop", "{frames}");

    eventsProcessedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_events_processed", "Total number of events processed by the event loop", "{events}");

    framesStreamedCounter_ = meter_->CreateUInt64Counter("creature_server_frames_streamed",
                                                         "Total number of frames streamed from clients", "{frames}");

    dmxEventsProcessedCounter_ = meter_->CreateUInt64Counter("creature_server_dmx_events_processed",
                                                             "Total number of DMX events processed", "{events}");

    animationsPlayedCounter_ = meter_->CreateUInt64Counter("creature_server_animations_played",
                                                           "Total number of animations played", "{animations}");

    soundsPlayedCounter_ =
        meter_->CreateUInt64Counter("creature_server_sounds_played", "Total number of sounds played", "{sounds}");

    playlistsStartedCounter_ = meter_->CreateUInt64Counter("creature_server_playlists_started",
                                                           "Total number of playlists started", "{playlists}");

    playlistsStoppedCounter_ = meter_->CreateUInt64Counter("creature_server_playlists_stopped",
                                                           "Total number of playlists stopped", "{playlists}");

    playlistsEventsProcessedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_playlist_events_processed", "Total number of playlist events processed", "{events}");

    playlistStatusRequestsCounter_ = meter_->CreateUInt64Counter(
        "creature_server_playlist_status_requests", "Total number of playlist status requests", "{requests}");

    restRequestsProcessedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_rest_requests_processed", "Total number of REST requests processed", "{requests}");

    rtpEventsProcessedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_rtp_events_processed", "Total number of RTP audio chunk events processed", "{events}");

    rtpSendFailuresCounter_ = meter_->CreateUInt64Counter("creature_server_rtp_send_failures",
                                                          "Total number of failed RTP output sends", "{failures}");

    rtpSendFailuresSuppressedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_rtp_send_failures_suppressed",
        "Total RTP send failures whose detailed log/span was rate-limited away", "{failures}");

    rtpSendRecoveriesCounter_ =
        meter_->CreateUInt64Counter("creature_server_rtp_send_recoveries",
                                    "Total times RTP output sends recovered after a run of failures", "{recoveries}");

    rtpCircuitBreakerTripsCounter_ = meter_->CreateUInt64Counter(
        "creature_server_rtp_circuit_breaker_trips",
        "Total times the RTP send-failure circuit breaker terminated an output generation", "{trips}");

    httpConnectionsActiveGauge_ = meter_->CreateDoubleGauge(
        "creature_server_http_connections_active",
        "Inbound connections currently charged against the admission limits, WebSockets included", "{connections}");

    httpConnectionsRefusedGauge_ = meter_->CreateDoubleGauge(
        "creature_server_http_connections_refused",
        "Connections closed by admission before their request was read, since start", "{connections}");

    rtpAudioLoadersActiveGauge_ = meter_->CreateDoubleGauge(
        "creature_server_rtp_audio_loaders_active", "Cooperative RTP audio loader jobs currently running", "{jobs}");

    rtpAudioLoadsQueuedGauge_ = meter_->CreateDoubleGauge(
        "creature_server_rtp_audio_loads_queued", "Cooperative RTP audio loader jobs waiting for a worker", "{jobs}");

    rtpAudioLoadsAcceptedCounter_ = meter_->CreateUInt64Counter("creature_server_rtp_audio_loads_accepted",
                                                                "Total cooperative RTP audio loads admitted", "{jobs}");

    rtpAudioLoadsCompletedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_rtp_audio_loads_completed", "Total cooperative RTP audio loads completed", "{jobs}");

    rtpAudioLoadsRejectedCounter_ =
        meter_->CreateUInt64Counter("creature_server_rtp_audio_loads_rejected",
                                    "Total cooperative RTP audio loads rejected at admission", "{jobs}");

    rtpAudioLoadsCancelledCounter_ =
        meter_->CreateUInt64Counter("creature_server_rtp_audio_loads_cancelled",
                                    "Total queued cooperative RTP audio loads abandoned before running", "{jobs}");

    rtpAudioLoadsFailedCounter_ =
        meter_->CreateUInt64Counter("creature_server_rtp_audio_loads_failed",
                                    "Total cooperative RTP audio loader jobs that threw an exception", "{jobs}");

    localAudioPlaybacksActiveGauge_ = meter_->CreateDoubleGauge("creature_server_local_audio_playbacks_active",
                                                                "Local audio device jobs currently running", "{jobs}");

    localAudioPlaybacksQueuedGauge_ =
        meter_->CreateDoubleGauge("creature_server_local_audio_playbacks_queued",
                                  "Local audio jobs waiting in the last-request-wins slot", "{jobs}");

    localAudioPlaybacksAcceptedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_local_audio_playbacks_accepted", "Total local audio playback jobs admitted", "{jobs}");

    localAudioPlaybacksCompletedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_local_audio_playbacks_completed", "Total local audio playback jobs completed", "{jobs}");

    localAudioPlaybacksReplacedCounter_ =
        meter_->CreateUInt64Counter("creature_server_local_audio_playbacks_replaced",
                                    "Total local audio playback jobs replaced by newer work", "{jobs}");

    localAudioPlaybacksRejectedCounter_ =
        meter_->CreateUInt64Counter("creature_server_local_audio_playbacks_rejected",
                                    "Total local audio playback jobs rejected during admission", "{jobs}");

    localAudioPlaybacksStoppedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_local_audio_playbacks_stopped",
        "Total local audio playback jobs explicitly stopped or stopped at shutdown", "{jobs}");

    localAudioPlaybacksFailedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_local_audio_playbacks_failed", "Total local audio playback jobs that failed", "{jobs}");

    localAudioPlaybacksTimedOutCounter_ = meter_->CreateUInt64Counter(
        "creature_server_local_audio_playbacks_timed_out", "Total local audio playback jobs that timed out", "{jobs}");

    soundFilesServedCounter_ = meter_->CreateUInt64Counter("creature_server_sound_files_served",
                                                           "Total number of sound files served", "{files}");

    websocketConnectionsProcessedCounter_ =
        meter_->CreateUInt64Counter("creature_server_websocket_connections_processed",
                                    "Total number of WebSocket connections processed", "{connections}");

    websocketMessagesReceivedCounter_ = meter_->CreateUInt64Counter(
        "creature_server_websocket_messages_received", "Total number of WebSocket messages received", "{messages}");

    websocketMessagesSentCounter_ = meter_->CreateUInt64Counter(
        "creature_server_websocket_messages_sent", "Total number of WebSocket messages sent", "{messages}");

    websocketPingsSentCounter_ = meter_->CreateUInt64Counter("creature_server_websocket_pings_sent",
                                                             "Total number of WebSocket pings sent", "{pings}");

    websocketPongsReceivedCounter_ = meter_->CreateUInt64Counter("creature_server_websocket_pongs_received",
                                                                 "Total number of WebSocket pongs received", "{pongs}");

    // Initialize sensor metric instruments (gauges for current readings)
    boardTemperatureGauge_ = meter_->CreateDoubleGauge("creature_server_board_temperature",
                                                       "Current board temperature for each creature", "[degF]");

    sensorVoltageGauge_ = meter_->CreateDoubleGauge("creature_server_sensor_voltage",
                                                    "Current voltage reading for each power sensor", "V");

    sensorCurrentGauge_ = meter_->CreateDoubleGauge("creature_server_sensor_current",
                                                    "Current amperage reading for each power sensor", "A");

    sensorPowerGauge_ =
        meter_->CreateDoubleGauge("creature_server_sensor_power", "Current power reading for each power sensor", "W");

    // Dynamixel servo telemetry gauges (one series per servo, keyed by dxl.id)
    dynamixelTemperatureGauge_ = meter_->CreateDoubleGauge("creature_server_dynamixel_temperature",
                                                           "Current temperature for each Dynamixel servo", "[degF]");

    dynamixelLoadGauge_ = meter_->CreateDoubleGauge(
        "creature_server_dynamixel_load", "Current present load for each Dynamixel servo (raw, signed)", "{load}");

    dynamixelVoltageGauge_ = meter_->CreateDoubleGauge("creature_server_dynamixel_voltage",
                                                       "Current input voltage for each Dynamixel servo", "V");

    dynamixelPositionGauge_ = meter_->CreateDoubleGauge(
        "creature_server_dynamixel_position", "Current raw encoder position for each Dynamixel servo", "{ticks}");

    dynamixelOnlineGauge_ =
        meter_->CreateDoubleGauge("creature_server_dynamixel_online",
                                  "1 when the Dynamixel servo answered on the bus, 0 when it did not", "{bool}");

    // Host (controller computer) gauges, keyed by creature and sensor.name
    hostTemperatureGauge_ =
        meter_->CreateDoubleGauge("creature_server_host_temperature",
                                  "Current temperature for each sensor on the controller's host computer", "[degF]");

    hostVoltageGauge_ =
        meter_->CreateDoubleGauge("creature_server_host_voltage",
                                  "Current voltage for each power channel on the controller's host computer", "V");

    hostCurrentGauge_ =
        meter_->CreateDoubleGauge("creature_server_host_current",
                                  "Current amperage for each power channel on the controller's host computer", "A");

    hostPowerGauge_ = meter_->CreateDoubleGauge(
        "creature_server_host_power", "Current power for each power channel on the controller's host computer", "W");

    hostUndervoltageGauge_ =
        meter_->CreateDoubleGauge("creature_server_host_undervoltage",
                                  "1 when the controller's host computer reports undervoltage, 0 when not", "{bool}");

    hostFanRpmGauge_ = meter_->CreateDoubleGauge(
        "creature_server_host_fan_rpm", "Current speed of each fan on the controller's host computer", "{rpm}");

    hostFanPwmGauge_ = meter_->CreateDoubleGauge(
        "creature_server_host_fan_pwm", "Current drive level of each fan on the controller's host computer", "%");

    debug("All metric instruments initialized successfully");
}

void ObservabilityManager::exportMetrics(const std::shared_ptr<SystemCounters> &metrics) {
    if (!initialized_ || !metrics) {
        return;
    }

    trace("Exporting metrics to OTel");

    // Since these are cumulative counters and OTel expects delta values,
    // we need to track the previous values and only send the difference.
    // (Gauges below need none of this — they Record() the absolute value.)
    static std::atomic<uint64_t> lastTotalFrames{0};
    static std::atomic<uint64_t> lastEventsProcessed{0};
    static std::atomic<uint64_t> lastFramesStreamed{0};
    static std::atomic<uint64_t> lastDmxEventsProcessed{0};
    static std::atomic<uint64_t> lastAnimationsPlayed{0};
    static std::atomic<uint64_t> lastSoundsPlayed{0};
    static std::atomic<uint64_t> lastPlaylistsStarted{0};
    static std::atomic<uint64_t> lastPlaylistsStopped{0};
    static std::atomic<uint64_t> lastPlaylistsEventsProcessed{0};
    static std::atomic<uint64_t> lastPlaylistStatusRequests{0};
    static std::atomic<uint64_t> lastRestRequestsProcessed{0};
    static std::atomic<uint64_t> lastRtpEventsProcessed{0};
    static std::atomic<uint64_t> lastRtpSendFailures{0};
    static std::atomic<uint64_t> lastRtpSendFailuresSuppressed{0};
    static std::atomic<uint64_t> lastRtpSendRecoveries{0};
    static std::atomic<uint64_t> lastRtpCircuitBreakerTrips{0};
    static std::atomic<uint64_t> lastRtpAudioLoadsAccepted{0};
    static std::atomic<uint64_t> lastRtpAudioLoadsCompleted{0};
    static std::atomic<uint64_t> lastRtpAudioLoadsRejected{0};
    static std::atomic<uint64_t> lastRtpAudioLoadsCancelled{0};
    static std::atomic<uint64_t> lastRtpAudioLoadsFailed{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksAccepted{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksCompleted{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksReplaced{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksRejected{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksStopped{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksFailed{0};
    static std::atomic<uint64_t> lastLocalAudioPlaybacksTimedOut{0};
    static std::atomic<uint64_t> lastSoundFilesServed{0};
    static std::atomic<uint64_t> lastWebsocketConnectionsProcessed{0};
    static std::atomic<uint64_t> lastWebsocketMessagesReceived{0};
    static std::atomic<uint64_t> lastWebsocketMessagesSent{0};
    static std::atomic<uint64_t> lastWebsocketPingsSent{0};
    static std::atomic<uint64_t> lastWebsocketPongsReceived{0};

    // Calculate deltas and send them
    uint64_t currentTotalFrames = metrics->getTotalFrames();
    uint64_t deltaTotalFrames = currentTotalFrames - lastTotalFrames.exchange(currentTotalFrames);
    if (deltaTotalFrames > 0)
        totalFramesCounter_->Add(deltaTotalFrames);

    uint64_t currentEventsProcessed = metrics->getEventsProcessed();
    uint64_t deltaEventsProcessed = currentEventsProcessed - lastEventsProcessed.exchange(currentEventsProcessed);
    if (deltaEventsProcessed > 0)
        eventsProcessedCounter_->Add(deltaEventsProcessed);

    uint64_t currentFramesStreamed = metrics->getFramesStreamed();
    uint64_t deltaFramesStreamed = currentFramesStreamed - lastFramesStreamed.exchange(currentFramesStreamed);
    if (deltaFramesStreamed > 0)
        framesStreamedCounter_->Add(deltaFramesStreamed);

    uint64_t currentDmxEventsProcessed = metrics->getDMXEventsProcessed();
    uint64_t deltaDmxEventsProcessed =
        currentDmxEventsProcessed - lastDmxEventsProcessed.exchange(currentDmxEventsProcessed);
    if (deltaDmxEventsProcessed > 0)
        dmxEventsProcessedCounter_->Add(deltaDmxEventsProcessed);

    uint64_t currentAnimationsPlayed = metrics->getAnimationsPlayed();
    uint64_t deltaAnimationsPlayed = currentAnimationsPlayed - lastAnimationsPlayed.exchange(currentAnimationsPlayed);
    if (deltaAnimationsPlayed > 0)
        animationsPlayedCounter_->Add(deltaAnimationsPlayed);

    uint64_t currentSoundsPlayed = metrics->getSoundsPlayed();
    uint64_t deltaSoundsPlayed = currentSoundsPlayed - lastSoundsPlayed.exchange(currentSoundsPlayed);
    if (deltaSoundsPlayed > 0)
        soundsPlayedCounter_->Add(deltaSoundsPlayed);

    uint64_t currentPlaylistsStarted = metrics->getPlaylistsStarted();
    uint64_t deltaPlaylistsStarted = currentPlaylistsStarted - lastPlaylistsStarted.exchange(currentPlaylistsStarted);
    if (deltaPlaylistsStarted > 0)
        playlistsStartedCounter_->Add(deltaPlaylistsStarted);

    uint64_t currentPlaylistsStopped = metrics->getPlaylistsStopped();
    uint64_t deltaPlaylistsStopped = currentPlaylistsStopped - lastPlaylistsStopped.exchange(currentPlaylistsStopped);
    if (deltaPlaylistsStopped > 0)
        playlistsStoppedCounter_->Add(deltaPlaylistsStopped);

    uint64_t currentPlaylistsEventsProcessed = metrics->getPlaylistsEventsProcessed();
    uint64_t deltaPlaylistsEventsProcessed =
        currentPlaylistsEventsProcessed - lastPlaylistsEventsProcessed.exchange(currentPlaylistsEventsProcessed);
    if (deltaPlaylistsEventsProcessed > 0)
        playlistsEventsProcessedCounter_->Add(deltaPlaylistsEventsProcessed);

    uint64_t currentPlaylistStatusRequests = metrics->getPlaylistStatusRequests();
    uint64_t deltaPlaylistStatusRequests =
        currentPlaylistStatusRequests - lastPlaylistStatusRequests.exchange(currentPlaylistStatusRequests);
    if (deltaPlaylistStatusRequests > 0)
        playlistStatusRequestsCounter_->Add(deltaPlaylistStatusRequests);

    uint64_t currentRestRequestsProcessed = metrics->getRestRequestsProcessed();
    uint64_t deltaRestRequestsProcessed =
        currentRestRequestsProcessed - lastRestRequestsProcessed.exchange(currentRestRequestsProcessed);
    if (deltaRestRequestsProcessed > 0)
        restRequestsProcessedCounter_->Add(deltaRestRequestsProcessed);

    uint64_t currentRtpEventsProcessed = metrics->getRtpEventsProcessed();
    uint64_t deltaRtpEventsProcessed =
        currentRtpEventsProcessed - lastRtpEventsProcessed.exchange(currentRtpEventsProcessed);
    if (deltaRtpEventsProcessed > 0)
        rtpEventsProcessedCounter_->Add(deltaRtpEventsProcessed);

    uint64_t currentRtpSendFailures = metrics->getRtpSendFailures();
    uint64_t deltaRtpSendFailures = currentRtpSendFailures - lastRtpSendFailures.exchange(currentRtpSendFailures);
    if (deltaRtpSendFailures > 0)
        rtpSendFailuresCounter_->Add(deltaRtpSendFailures);

    uint64_t currentRtpSendFailuresSuppressed = metrics->getRtpSendFailuresSuppressed();
    uint64_t deltaRtpSendFailuresSuppressed =
        currentRtpSendFailuresSuppressed - lastRtpSendFailuresSuppressed.exchange(currentRtpSendFailuresSuppressed);
    if (deltaRtpSendFailuresSuppressed > 0)
        rtpSendFailuresSuppressedCounter_->Add(deltaRtpSendFailuresSuppressed);

    uint64_t currentRtpSendRecoveries = metrics->getRtpSendRecoveries();
    uint64_t deltaRtpSendRecoveries =
        currentRtpSendRecoveries - lastRtpSendRecoveries.exchange(currentRtpSendRecoveries);
    if (deltaRtpSendRecoveries > 0)
        rtpSendRecoveriesCounter_->Add(deltaRtpSendRecoveries);

    uint64_t currentRtpCircuitBreakerTrips = metrics->getRtpCircuitBreakerTrips();
    uint64_t deltaRtpCircuitBreakerTrips =
        currentRtpCircuitBreakerTrips - lastRtpCircuitBreakerTrips.exchange(currentRtpCircuitBreakerTrips);
    if (deltaRtpCircuitBreakerTrips > 0)
        rtpCircuitBreakerTripsCounter_->Add(deltaRtpCircuitBreakerTrips);

    // Gauges record the absolute reading every cycle — no delta tracking, and no
    // skip-if-unchanged, so a steady value keeps reporting instead of going stale.
    httpConnectionsActiveGauge_->Record(static_cast<double>(metrics->getHttpConnectionsActive()));
    httpConnectionsRefusedGauge_->Record(static_cast<double>(metrics->getHttpConnectionsRefused()));
    rtpAudioLoadersActiveGauge_->Record(static_cast<double>(metrics->getRtpAudioLoadersActive()));
    rtpAudioLoadsQueuedGauge_->Record(static_cast<double>(metrics->getRtpAudioLoadsQueued()));

    uint64_t currentRtpAudioLoadsAccepted = metrics->getRtpAudioLoadsAccepted();
    uint64_t deltaRtpAudioLoadsAccepted =
        currentRtpAudioLoadsAccepted - lastRtpAudioLoadsAccepted.exchange(currentRtpAudioLoadsAccepted);
    if (deltaRtpAudioLoadsAccepted > 0)
        rtpAudioLoadsAcceptedCounter_->Add(deltaRtpAudioLoadsAccepted);

    uint64_t currentRtpAudioLoadsCompleted = metrics->getRtpAudioLoadsCompleted();
    uint64_t deltaRtpAudioLoadsCompleted =
        currentRtpAudioLoadsCompleted - lastRtpAudioLoadsCompleted.exchange(currentRtpAudioLoadsCompleted);
    if (deltaRtpAudioLoadsCompleted > 0)
        rtpAudioLoadsCompletedCounter_->Add(deltaRtpAudioLoadsCompleted);

    uint64_t currentRtpAudioLoadsRejected = metrics->getRtpAudioLoadsRejected();
    uint64_t deltaRtpAudioLoadsRejected =
        currentRtpAudioLoadsRejected - lastRtpAudioLoadsRejected.exchange(currentRtpAudioLoadsRejected);
    if (deltaRtpAudioLoadsRejected > 0)
        rtpAudioLoadsRejectedCounter_->Add(deltaRtpAudioLoadsRejected);

    uint64_t currentRtpAudioLoadsCancelled = metrics->getRtpAudioLoadsCancelled();
    uint64_t deltaRtpAudioLoadsCancelled =
        currentRtpAudioLoadsCancelled - lastRtpAudioLoadsCancelled.exchange(currentRtpAudioLoadsCancelled);
    if (deltaRtpAudioLoadsCancelled > 0)
        rtpAudioLoadsCancelledCounter_->Add(deltaRtpAudioLoadsCancelled);

    uint64_t currentRtpAudioLoadsFailed = metrics->getRtpAudioLoadsFailed();
    uint64_t deltaRtpAudioLoadsFailed =
        currentRtpAudioLoadsFailed - lastRtpAudioLoadsFailed.exchange(currentRtpAudioLoadsFailed);
    if (deltaRtpAudioLoadsFailed > 0)
        rtpAudioLoadsFailedCounter_->Add(deltaRtpAudioLoadsFailed);

    localAudioPlaybacksActiveGauge_->Record(static_cast<double>(metrics->getLocalAudioPlaybacksActive()));
    localAudioPlaybacksQueuedGauge_->Record(static_cast<double>(metrics->getLocalAudioPlaybacksQueued()));

    uint64_t currentLocalAudioPlaybacksAccepted = metrics->getLocalAudioPlaybacksAccepted();
    uint64_t deltaLocalAudioPlaybacksAccepted =
        currentLocalAudioPlaybacksAccepted -
        lastLocalAudioPlaybacksAccepted.exchange(currentLocalAudioPlaybacksAccepted);
    if (deltaLocalAudioPlaybacksAccepted > 0)
        localAudioPlaybacksAcceptedCounter_->Add(deltaLocalAudioPlaybacksAccepted);

    uint64_t currentLocalAudioPlaybacksCompleted = metrics->getLocalAudioPlaybacksCompleted();
    uint64_t deltaLocalAudioPlaybacksCompleted =
        currentLocalAudioPlaybacksCompleted -
        lastLocalAudioPlaybacksCompleted.exchange(currentLocalAudioPlaybacksCompleted);
    if (deltaLocalAudioPlaybacksCompleted > 0)
        localAudioPlaybacksCompletedCounter_->Add(deltaLocalAudioPlaybacksCompleted);

    uint64_t currentLocalAudioPlaybacksReplaced = metrics->getLocalAudioPlaybacksReplaced();
    uint64_t deltaLocalAudioPlaybacksReplaced =
        currentLocalAudioPlaybacksReplaced -
        lastLocalAudioPlaybacksReplaced.exchange(currentLocalAudioPlaybacksReplaced);
    if (deltaLocalAudioPlaybacksReplaced > 0)
        localAudioPlaybacksReplacedCounter_->Add(deltaLocalAudioPlaybacksReplaced);

    uint64_t currentLocalAudioPlaybacksRejected = metrics->getLocalAudioPlaybacksRejected();
    uint64_t deltaLocalAudioPlaybacksRejected =
        currentLocalAudioPlaybacksRejected -
        lastLocalAudioPlaybacksRejected.exchange(currentLocalAudioPlaybacksRejected);
    if (deltaLocalAudioPlaybacksRejected > 0)
        localAudioPlaybacksRejectedCounter_->Add(deltaLocalAudioPlaybacksRejected);

    uint64_t currentLocalAudioPlaybacksStopped = metrics->getLocalAudioPlaybacksStopped();
    uint64_t deltaLocalAudioPlaybacksStopped =
        currentLocalAudioPlaybacksStopped - lastLocalAudioPlaybacksStopped.exchange(currentLocalAudioPlaybacksStopped);
    if (deltaLocalAudioPlaybacksStopped > 0)
        localAudioPlaybacksStoppedCounter_->Add(deltaLocalAudioPlaybacksStopped);

    uint64_t currentLocalAudioPlaybacksFailed = metrics->getLocalAudioPlaybacksFailed();
    uint64_t deltaLocalAudioPlaybacksFailed =
        currentLocalAudioPlaybacksFailed - lastLocalAudioPlaybacksFailed.exchange(currentLocalAudioPlaybacksFailed);
    if (deltaLocalAudioPlaybacksFailed > 0)
        localAudioPlaybacksFailedCounter_->Add(deltaLocalAudioPlaybacksFailed);

    uint64_t currentLocalAudioPlaybacksTimedOut = metrics->getLocalAudioPlaybacksTimedOut();
    uint64_t deltaLocalAudioPlaybacksTimedOut =
        currentLocalAudioPlaybacksTimedOut -
        lastLocalAudioPlaybacksTimedOut.exchange(currentLocalAudioPlaybacksTimedOut);
    if (deltaLocalAudioPlaybacksTimedOut > 0)
        localAudioPlaybacksTimedOutCounter_->Add(deltaLocalAudioPlaybacksTimedOut);

    uint64_t currentSoundFilesServed = metrics->getSoundFilesServed();
    uint64_t deltaSoundFilesServed = currentSoundFilesServed - lastSoundFilesServed.exchange(currentSoundFilesServed);
    if (deltaSoundFilesServed > 0)
        soundFilesServedCounter_->Add(deltaSoundFilesServed);

    uint64_t currentWebsocketConnectionsProcessed = metrics->getWebsocketConnectionsProcessed();
    uint64_t deltaWebsocketConnectionsProcessed =
        currentWebsocketConnectionsProcessed -
        lastWebsocketConnectionsProcessed.exchange(currentWebsocketConnectionsProcessed);
    if (deltaWebsocketConnectionsProcessed > 0)
        websocketConnectionsProcessedCounter_->Add(deltaWebsocketConnectionsProcessed);

    uint64_t currentWebsocketMessagesReceived = metrics->getWebsocketMessagesReceived();
    uint64_t deltaWebsocketMessagesReceived =
        currentWebsocketMessagesReceived - lastWebsocketMessagesReceived.exchange(currentWebsocketMessagesReceived);
    if (deltaWebsocketMessagesReceived > 0)
        websocketMessagesReceivedCounter_->Add(deltaWebsocketMessagesReceived);

    uint64_t currentWebsocketMessagesSent = metrics->getWebsocketMessagesSent();
    uint64_t deltaWebsocketMessagesSent =
        currentWebsocketMessagesSent - lastWebsocketMessagesSent.exchange(currentWebsocketMessagesSent);
    if (deltaWebsocketMessagesSent > 0)
        websocketMessagesSentCounter_->Add(deltaWebsocketMessagesSent);

    uint64_t currentWebsocketPingsSent = metrics->getWebsocketPingsSent();
    uint64_t deltaWebsocketPingsSent =
        currentWebsocketPingsSent - lastWebsocketPingsSent.exchange(currentWebsocketPingsSent);
    if (deltaWebsocketPingsSent > 0)
        websocketPingsSentCounter_->Add(deltaWebsocketPingsSent);

    uint64_t currentWebsocketPongsReceived = metrics->getWebsocketPongsReceived();
    uint64_t deltaWebsocketPongsReceived =
        currentWebsocketPongsReceived - lastWebsocketPongsReceived.exchange(currentWebsocketPongsReceived);
    if (deltaWebsocketPongsReceived > 0)
        websocketPongsReceivedCounter_->Add(deltaWebsocketPongsReceived);

    debug("Metrics exported to OTel");
}

void ObservabilityManager::exportSensorMetrics(const std::shared_ptr<SensorDataCache> &sensorDataCache) {
    if (!initialized_ || !sensorDataCache) {
        return;
    }

    // Get all current sensor data
    auto allSensorData = sensorDataCache->getAllSensorData();

    for (const auto &[creatureId, sensorData] : allSensorData) {
        // Create attributes map for this creature
        std::unordered_map<std::string, std::string> attributes;
        attributes["creature.id"] = creatureId;
        attributes["creature.name"] = sensorData.creatureName;

        // Export board temperature with creature identification
        if (boardTemperatureGauge_) {
            trace("Exporting temperature metric: creature.id={}, creature.name={}, temperature={:.2f}F", creatureId,
                  sensorData.creatureName, sensorData.boardTemperature);
            boardTemperatureGauge_->Record(sensorData.boardTemperature, attributes);
        }

        // Export power sensor readings
        for (const auto &powerReading : sensorData.powerReadings) {
            // Create attributes map for this specific sensor
            std::unordered_map<std::string, std::string> sensorAttributes = attributes;
            sensorAttributes["sensor.name"] = powerReading.name;

            if (sensorVoltageGauge_) {
                sensorVoltageGauge_->Record(powerReading.voltage, sensorAttributes);
            }

            if (sensorCurrentGauge_) {
                sensorCurrentGauge_->Record(powerReading.current, sensorAttributes);
            }

            if (sensorPowerGauge_) {
                sensorPowerGauge_->Record(powerReading.power, sensorAttributes);
            }
        }
    }

    if (!allSensorData.empty()) {
        debug("Exported sensor metrics for {} creatures to OTel", allSensorData.size());
    }

    // Export Dynamixel servo telemetry (separate cache slot, one series per servo)
    auto allDynamixelData = sensorDataCache->getAllDynamixelData();

    for (const auto &[creatureId, dynamixelData] : allDynamixelData) {
        for (const auto &reading : dynamixelData.dynamixelReadings) {
            // Attributes identify the creature and the specific servo on its bus
            std::unordered_map<std::string, std::string> servoAttributes;
            servoAttributes["creature.id"] = creatureId;
            servoAttributes["creature.name"] = dynamixelData.creatureName;
            servoAttributes["dxl.id"] = std::to_string(reading.dxlId);

            // Whether the servo answered is always worth recording, and is the
            // only series that stays present when it did not (issue #229).
            if (dynamixelOnlineGauge_) {
                dynamixelOnlineGauge_->Record(reading.online ? 1.0 : 0.0, servoAttributes);
            }

            // A servo that did not answer reports zeros in every other field.
            // Recording those would show an absent servo as a cool, unloaded,
            // unpowered one — which reads as a healthy bus rather than a
            // missing servo. Same reasoning the position gauge below has always
            // used for older firmware: no reading beats a misleading 0.
            if (!reading.online) {
                continue;
            }

            if (dynamixelTemperatureGauge_) {
                dynamixelTemperatureGauge_->Record(reading.temperatureF, servoAttributes);
            }

            if (dynamixelLoadGauge_) {
                dynamixelLoadGauge_->Record(static_cast<double>(reading.presentLoad), servoAttributes);
            }

            if (dynamixelVoltageGauge_) {
                dynamixelVoltageGauge_->Record(reading.voltageV, servoAttributes);
            }

            // Position is only reported by newer firmware; skip it entirely when absent
            // so older servos don't emit a misleading 0.
            if (dynamixelPositionGauge_ && reading.hasPosition) {
                dynamixelPositionGauge_->Record(static_cast<double>(reading.presentPosition), servoAttributes);
            }
        }
    }

    if (!allDynamixelData.empty()) {
        debug("Exported Dynamixel metrics for {} creatures to OTel", allDynamixelData.size());
    }

    // Export host (controller computer) readings from their own cache slot
    auto allHostData = sensorDataCache->getAllHostSensorData();

    for (const auto &[creatureId, hostData] : allHostData) {
        std::unordered_map<std::string, std::string> attributes;
        attributes["creature.id"] = creatureId;
        attributes["creature.name"] = hostData.creatureName;

        // Only when the host has the sensor. Recording 0 for a host without
        // one would claim its voltage is fine when nobody measured it.
        if (hostUndervoltageGauge_ && hostData.undervoltage.has_value()) {
            hostUndervoltageGauge_->Record(*hostData.undervoltage ? 1.0 : 0.0, attributes);
        }

        for (const auto &temperature : hostData.temperatures) {
            std::unordered_map<std::string, std::string> sensorAttributes = attributes;
            sensorAttributes["sensor.name"] = temperature.name;
            if (hostTemperatureGauge_) {
                hostTemperatureGauge_->Record(temperature.temperatureF, sensorAttributes);
            }
        }

        for (const auto &powerReading : hostData.powerReadings) {
            std::unordered_map<std::string, std::string> sensorAttributes = attributes;
            sensorAttributes["sensor.name"] = powerReading.name;
            if (hostVoltageGauge_) {
                hostVoltageGauge_->Record(powerReading.voltage, sensorAttributes);
            }
            if (hostCurrentGauge_) {
                hostCurrentGauge_->Record(powerReading.current, sensorAttributes);
            }
            if (hostPowerGauge_) {
                hostPowerGauge_->Record(powerReading.power, sensorAttributes);
            }
        }

        // Each reading only when the host sent it: a fan with no tachometer
        // has no rpm, and recording 0 would show it as stopped.
        for (const auto &fan : hostData.fans) {
            std::unordered_map<std::string, std::string> fanAttributes = attributes;
            fanAttributes["fan.name"] = fan.name;
            if (hostFanRpmGauge_ && fan.rpm.has_value()) {
                hostFanRpmGauge_->Record(static_cast<double>(*fan.rpm), fanAttributes);
            }
            if (hostFanPwmGauge_ && fan.pwmPercent.has_value()) {
                hostFanPwmGauge_->Record(*fan.pwmPercent, fanAttributes);
            }
        }
    }

    if (!allHostData.empty()) {
        debug("Exported host sensor metrics for {} creatures to OTel", allHostData.size());
    }
}

opentelemetry::trace::SpanContext ObservabilityManager::parseTraceparent(const std::string &traceparent) {
    // W3C Trace Context format: {version}-{trace-id}-{parent-id}-{trace-flags}
    // Example: 00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01
    // Total length: 2 + 1 + 32 + 1 + 16 + 1 + 2 = 55
    if (traceparent.length() != 55) {
        return opentelemetry::trace::SpanContext::GetInvalid();
    }

    if (traceparent[2] != '-' || traceparent[35] != '-' || traceparent[52] != '-') {
        return opentelemetry::trace::SpanContext::GetInvalid();
    }

    auto version = traceparent.substr(0, 2);
    auto traceIdHex = traceparent.substr(3, 32);
    auto spanIdHex = traceparent.substr(36, 16);
    auto flagsHex = traceparent.substr(53, 2);

    // Only support version 00
    if (version != "00") {
        return opentelemetry::trace::SpanContext::GetInvalid();
    }

    // Parse hex strings into byte arrays
    auto hexToByte = [](char hi, char lo) -> uint8_t {
        auto hexVal = [](char c) -> uint8_t {
            if (c >= '0' && c <= '9')
                return static_cast<uint8_t>(c - '0');
            if (c >= 'a' && c <= 'f')
                return static_cast<uint8_t>(c - 'a' + 10);
            if (c >= 'A' && c <= 'F')
                return static_cast<uint8_t>(c - 'A' + 10);
            return 0xFF;
        };
        auto h = hexVal(hi);
        auto l = hexVal(lo);
        if (h == 0xFF || l == 0xFF)
            return 0;
        return static_cast<uint8_t>((h << 4) | l);
    };

    // Parse trace ID (16 bytes from 32 hex chars)
    std::array<uint8_t, 16> traceIdBytes{};
    for (size_t i = 0; i < 16; i++) {
        traceIdBytes[i] = hexToByte(traceIdHex[i * 2], traceIdHex[i * 2 + 1]);
    }
    opentelemetry::trace::TraceId traceId(opentelemetry::nostd::span<const uint8_t, 16>(traceIdBytes.data(), 16));

    // Parse span ID (8 bytes from 16 hex chars)
    std::array<uint8_t, 8> spanIdBytes{};
    for (size_t i = 0; i < 8; i++) {
        spanIdBytes[i] = hexToByte(spanIdHex[i * 2], spanIdHex[i * 2 + 1]);
    }
    opentelemetry::trace::SpanId spanId(opentelemetry::nostd::span<const uint8_t, 8>(spanIdBytes.data(), 8));

    // Parse trace flags
    uint8_t flags = hexToByte(flagsHex[0], flagsHex[1]);
    opentelemetry::trace::TraceFlags traceFlags(flags);

    // Create a remote SpanContext (is_remote = true)
    return opentelemetry::trace::SpanContext(traceId, spanId, traceFlags, true);
}

std::shared_ptr<RequestSpan> ObservabilityManager::createRequestSpan(const std::string &operationName,
                                                                     const std::string &httpMethod,
                                                                     const std::string &httpUrl,
                                                                     const std::string &traceparent) {

    if (!initialized_) {
        return nullptr;
    }

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create request span for operation: {}", operationName);
        return nullptr;
    }

    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span;

    // If a W3C traceparent header was provided, parse it and use as remote parent.
    // Format: {version}-{trace-id}-{parent-id}-{trace-flags}
    // Example: 00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-01
    if (!traceparent.empty()) {
        auto remoteContext = parseTraceparent(traceparent);
        if (remoteContext.IsValid()) {
            debug("Using remote parent trace context from traceparent header for: {}", operationName);
            auto options = opentelemetry::trace::StartSpanOptions{};
            options.parent = remoteContext;
            span = tracer_->StartSpan(operationName, options);
        } else {
            debug("Invalid traceparent header received for {}, creating root span", operationName);
            span = tracer_->StartSpan(operationName);
        }
    } else {
        span = tracer_->StartSpan(operationName);
    }

    if (!span) {
        critical("🚨 FAILED TO CREATE REQUEST SPAN! Tracer returned null span for operation: {}", operationName);
        return nullptr;
    }

    return std::make_shared<RequestSpan>(span, httpMethod, httpUrl);
}

std::shared_ptr<OperationSpan> ObservabilityManager::createOperationSpan(const std::string &operationName,
                                                                         std::shared_ptr<RequestSpan> parentSpan) {

    if (!initialized_) {
        return nullptr;
    }

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create operation span for: {}", operationName);
        return nullptr;
    }

    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span;

    if (parentSpan) {
        debug("creating child operation span for parent span with operation name: {}", operationName);

        auto parentSpanPtr = parentSpan->getSpan();
        if (!parentSpanPtr) {
            warn("Parent span has null underlying span, creating root span instead for: {}", operationName);
            span = tracer_->StartSpan(operationName);
        } else {
            try {
                auto spanContext = parentSpanPtr->GetContext();
                auto options = opentelemetry::trace::StartSpanOptions{};
                options.parent = spanContext;
                span = tracer_->StartSpan(operationName, options);
            } catch (const std::exception &e) {
                critical("🚨 EXCEPTION getting span context: {} - Creating root span instead", e.what());
                span = tracer_->StartSpan(operationName);
            }
        }
    } else {
        debug("creating root operation span: {}", operationName);
        span = tracer_->StartSpan(operationName);
    }

    if (!span) {
        critical("🚨 FAILED TO CREATE OPERATION SPAN! Tracer returned null span for: {}", operationName);
        return nullptr;
    }

    return std::make_shared<OperationSpan>(span);
}

std::shared_ptr<OperationSpan>
ObservabilityManager::createLinkedOperationSpan(const std::string &operationName,
                                                std::shared_ptr<RequestSpan> linkedSpan) {

    if (!initialized_) {
        return nullptr;
    }

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create linked operation span for: {}", operationName);
        return nullptr;
    }

    // If no linked span, fall back to a plain root span
    if (!linkedSpan || !linkedSpan->getSpan()) {
        warn("No linked span provided for operation: {}, creating root span", operationName);
        auto span = tracer_->StartSpan(operationName);
        return span ? std::make_shared<OperationSpan>(span) : nullptr;
    }

    // Make the job span a child of the request span so it shares the same trace ID
    // and appears in the same Honeycomb trace. The request span will have already
    // ended by the time the job completes, but that's OK — the job span is still
    // visible in the trace. We also add a span link to explicitly mark the
    // "triggered by" relationship.
    auto linkedContext = linkedSpan->getSpan()->GetContext();

    auto options = opentelemetry::trace::StartSpanOptions{};
    options.parent = linkedContext;

    auto span = tracer_->StartSpan(operationName, options);
    if (!span) {
        critical("🚨 FAILED TO CREATE LINKED SPAN for: {}", operationName);
        return nullptr;
    }

    // Add a span link for explicit "triggered by" semantics
    span->AddLink(linkedContext, {});

    debug("Created linked operation span for: {} (child of request + link)", operationName);
    return std::make_shared<OperationSpan>(span);
}

std::shared_ptr<OperationSpan>
ObservabilityManager::createChildOperationSpan(const std::string &operationName,
                                               std::shared_ptr<OperationSpan> parentSpan) {

    if (!initialized_) {
        return nullptr;
    }

    // If parentSpan is nullptr, create a root span
    if (!parentSpan) {
        warn("🚨 NULL PARENT SPAN provided! Creating root span for operation: {} "
             "(Consider passing a valid parent span for better tracing)",
             operationName);

        auto span = tracer_->StartSpan(operationName);
        if (!span) {
            critical("🚨 FAILED TO CREATE ROOT SPAN! Tracer is null or broken!");
            return nullptr;
        }

        trace("✅ Successfully created root span for null parent: {}", operationName);
        return std::make_shared<OperationSpan>(span);
    }

    if (parentSpan->traceWeight_ > 1) {
        // A dropped trace still needs an error-capable wrapper. Returning nullptr
        // here would make the next generation start a brand-new root.
        return createSamplingSpan(operationName, parentSpan, 1.0);
    }

    // Check if parent span has a null underlying span (e.g., from SamplingSpan with shouldExport=false)
    auto parentSpanPtr = parentSpan->getSpan();
    if (!parentSpanPtr) {
        // ======================================================================
        // 🚨 CRITICAL: NULL PARENT SPAN DETECTED! 🚨
        // This happens when SamplingSpan has shouldExport=false (99.9% of time)
        // Creating root span instead to prevent segfault
        // ======================================================================
        warn("🚨 NULL PARENT SPAN DETECTED! Creating root span for operation: {} "
             "(This is expected for SamplingSpan with shouldExport=false)",
             operationName);

        if (!tracer_) {
            critical("🚨 TRACER IS NULL! Cannot create span for operation: {}", operationName);
            return nullptr;
        }

        auto span = tracer_->StartSpan(operationName);
        if (!span) {
            critical("🚨 FAILED TO CREATE ROOT SPAN! Tracer returned null span for operation: {}", operationName);
            return nullptr;
        }

        debug("✅ Successfully created root span as fallback for: {}", operationName);
        return std::make_shared<OperationSpan>(span);
    }

    // Safely get span context - parentSpanPtr is now guaranteed to be non-null
    opentelemetry::trace::SpanContext spanContext(false, false); // Initialize with default invalid context
    try {
        spanContext = parentSpanPtr->GetContext();
    } catch (const std::exception &e) {
        critical("🚨 EXCEPTION getting span context from parent: {} - Creating root span instead", e.what());
        if (!tracer_) {
            return nullptr;
        }
        auto span = tracer_->StartSpan(operationName);
        return span ? std::make_shared<OperationSpan>(span) : nullptr;
    }

    auto options = opentelemetry::trace::StartSpanOptions{};
    options.parent = spanContext;

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create child span for operation: {}", operationName);
        return nullptr;
    }

    auto span = tracer_->StartSpan(operationName, options);

    return std::make_shared<OperationSpan>(span);
}

std::shared_ptr<OperationSpan> ObservabilityManager::createChildOperationSpan(const std::string &operationName,
                                                                              std::shared_ptr<RequestSpan> parentSpan) {
    if (!initialized_ || !parentSpan) {
        return createChildOperationSpan(operationName, std::shared_ptr<OperationSpan>(nullptr));
    }

    auto parentSpanPtr = parentSpan->getSpan();
    if (!parentSpanPtr) {
        return createChildOperationSpan(operationName, std::shared_ptr<OperationSpan>(nullptr));
    }

    auto spanContext = parentSpanPtr->GetContext();
    auto options = opentelemetry::trace::StartSpanOptions{};
    options.parent = spanContext;

    auto span = tracer_->StartSpan(operationName, options);
    return std::make_shared<OperationSpan>(span);
}

std::shared_ptr<OperationSpan> ObservabilityManager::createOperationSpan(const std::string &operationName,
                                                                         const SpanParent &parent) {
    if (parent.operation()) {
        return createChildOperationSpan(operationName, parent.operation());
    }
    return createOperationSpan(operationName, parent.request());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createChildOperationSpan(const std::string &operationName,
                                                                              const SpanParent &parent) {
    if (parent.operation()) {
        return createChildOperationSpan(operationName, parent.operation());
    }
    return createChildOperationSpan(operationName, parent.request());
}

std::shared_ptr<OperationSpan> ObservabilityManager::createLinkedOperationSpan(const std::string &operationName,
                                                                               const SpanParent &parent) {
    if (parent.request()) {
        return createLinkedOperationSpan(operationName, parent.request());
    }
    if (!initialized_) {
        return nullptr;
    }
    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create linked operation span for: {}", operationName);
        return nullptr;
    }
    auto *linked = parent.getSpan();
    if (linked == nullptr) {
        warn("No linked span provided for operation: {}, creating root span", operationName);
        auto span = tracer_->StartSpan(operationName);
        return span ? std::make_shared<OperationSpan>(span) : nullptr;
    }
    // Same shape as the RequestSpan variant: a child for the shared trace id,
    // plus an explicit link for the "triggered by" relationship.
    auto linkedContext = linked->GetContext();
    auto options = opentelemetry::trace::StartSpanOptions{};
    options.parent = linkedContext;
    auto span = tracer_->StartSpan(operationName, options);
    if (!span) {
        critical("🚨 FAILED TO CREATE LINKED SPAN for: {}", operationName);
        return nullptr;
    }
    span->AddLink(linkedContext, {});
    return std::make_shared<OperationSpan>(span);
}

// RequestSpan implementation
RequestSpan::RequestSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span,
                         const std::string &httpMethod, const std::string &httpUrl)
    : span_(span), statusSet_(false) {

    context_ = opentelemetry::context::RuntimeContext::GetCurrent();
    span_->SetAttribute("http.method", httpMethod);
    span_->SetAttribute("http.url", httpUrl);
    span_->SetAttribute("component", "creature-server");
}

RequestSpan::~RequestSpan() {
    if (span_ && !statusSet_) {
        setHttpStatus(200);
    }
    if (span_) {
        span_->End();
    }
}

void RequestSpan::setHttpStatus(int statusCode) {
    if (!span_)
        return;

    span_->SetAttribute("http.status_code", static_cast<int64_t>(statusCode));

    if (statusCode >= 200 && statusCode < 400) {
        span_->SetStatus(trace_api::StatusCode::kOk);
    } else if (statusCode >= 400 && statusCode < 500) {
        span_->SetStatus(trace_api::StatusCode::kError, "Client Error");
    } else if (statusCode >= 500) {
        span_->SetStatus(trace_api::StatusCode::kError, "Server Error");
    }

    statusSet_ = true;
}

void RequestSpan::setAttribute(const std::string &key, const std::string &value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void RequestSpan::setAttribute(const std::string &key, int64_t value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void RequestSpan::setAttribute(const std::string &key, bool value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void RequestSpan::setError(const std::string &errorMessage) {
    if (span_) {
        span_->SetStatus(trace_api::StatusCode::kError, errorMessage);
        span_->SetAttribute("error.message", errorMessage);
        statusSet_ = true;
    }
}

void RequestSpan::recordException(const std::exception &ex) {
    if (span_) {
        span_->AddEvent("exception", {{"exception.type", typeid(ex).name()}, {"exception.message", ex.what()}});
        span_->SetStatus(trace_api::StatusCode::kError, ex.what());
        statusSet_ = true;
    }
}

// OperationSpan implementation
OperationSpan::OperationSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span)
    : span_(span), statusSet_(false) {
    context_ = opentelemetry::context::RuntimeContext::GetCurrent();
}

OperationSpan::~OperationSpan() { end(); }

void OperationSpan::end() {
    if (ended_) {
        return;
    }
    if (span_ && !statusSet_) {
        setSuccess();
    }
    if (span_) {
        // OTLP appends duplicate keys. Write the final weight exactly once,
        // after we know whether this operation was forced out by a failure.
        if (traceWeight_ > 1) {
            span_->SetAttribute("SampleRate", forcedExport_ ? int64_t{1} : traceWeight_);
        }
        span_->End();
    }
    ended_ = true;
}

void OperationSpan::setSuccess() {
    if (span_ && !statusSet_) {
        span_->SetStatus(trace_api::StatusCode::kOk);
        statusSet_ = true;
    }
}

std::string OperationSpan::getTraceIdHex() const {
    if (!span_)
        return {};
    auto ctx = span_->GetContext();
    if (!ctx.IsValid())
        return {};
    constexpr size_t hexLen = 2 * trace_api::TraceId::kSize;
    char buf[hexLen] = {0};
    ctx.trace_id().ToLowerBase16(opentelemetry::nostd::span<char, hexLen>{buf, hexLen});
    return std::string(buf, hexLen);
}

std::string OperationSpan::getSpanIdHex() const {
    if (!span_)
        return {};
    auto ctx = span_->GetContext();
    if (!ctx.IsValid())
        return {};
    constexpr size_t hexLen = 2 * trace_api::SpanId::kSize;
    char buf[hexLen] = {0};
    ctx.span_id().ToLowerBase16(opentelemetry::nostd::span<char, hexLen>{buf, hexLen});
    return std::string(buf, hexLen);
}

void OperationSpan::setError(const std::string &errorMessage) {
    if (span_) {
        span_->SetStatus(trace_api::StatusCode::kError, errorMessage);
        statusSet_ = true;
    }
}

void OperationSpan::setAttribute(const std::string &key, const std::string &value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void OperationSpan::setAttribute(const std::string &key, int64_t value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void OperationSpan::setAttribute(const std::string &key, int value) { setAttribute(key, static_cast<int64_t>(value)); }

void OperationSpan::setAttribute(const std::string &key, double value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void OperationSpan::setAttribute(const std::string &key, uint8_t value) {
    setAttribute(key, static_cast<int64_t>(value));
}

void OperationSpan::setAttribute(const std::string &key, uint16_t value) {
    setAttribute(key, static_cast<int64_t>(value));
}

void OperationSpan::setAttribute(const std::string &key, uint32_t value) {
    setAttribute(key, static_cast<int64_t>(value));
}
void OperationSpan::setAttribute(const std::string &key, framenum_t value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void OperationSpan::setAttribute(const std::string &key, bool value) {
    if (span_)
        span_->SetAttribute(key, value);
}

void OperationSpan::recordException(const std::exception &ex) {
    if (span_) {
        span_->AddEvent("exception", {{"exception.type", typeid(ex).name()}, {"exception.message", ex.what()}});
        span_->SetStatus(trace_api::StatusCode::kError, ex.what());
        statusSet_ = true;
    }
}

// ====================== SamplingSpan Implementation ======================

std::shared_ptr<OperationSpan> ObservabilityManager::createSampledTrace(const std::string &operationName,
                                                                        uint32_t oneIn) {
    if (oneIn <= 1) {
        return createOperationSpan(operationName);
    }
    auto root = createSamplingSpan(operationName, 1.0 / oneIn);
    if (root) {
        root->inheritSampling(oneIn);
    }
    return root;
}

void SamplingSpan::inheritSampling(int64_t weight) {
    traceWeight_ = weight;
    traceSelected_ = shouldExport_;
    if (!span_) {
        auto &options = deferredStart_.emplace();
        options.start_system_time = std::chrono::system_clock::now();
        options.start_steady_time = std::chrono::steady_clock::now();
    }
}

std::shared_ptr<SamplingSpan> ObservabilityManager::createSamplingSpan(const std::string &operationName,
                                                                       double samplingRate) {

    if (!initialized_) {
        return nullptr;
    }

    // Make sampling decision before creating span
    // Use safer initialization pattern for thread-local random generation
    static thread_local bool initialized = false;
    static thread_local std::mt19937 gen;
    static thread_local std::uniform_real_distribution<double> dis(0.0, 1.0);

    if (!initialized) {
        try {
            std::random_device rd;
            gen.seed(rd());
            initialized = true;
        } catch (const std::exception &e) {
            // Fallback to time-based seeding if random_device fails
            critical("🚨 Random device initialization failed: {} - Using time-based fallback", e.what());
            gen.seed(static_cast<unsigned>(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
            initialized = true;
        }
    }

    bool shouldSample = dis(gen) < samplingRate;

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create sampling span for: {}", operationName);
        return nullptr;
    }

    if (shouldSample) {
        auto span = tracer_->StartSpan(operationName);
        if (!span) {
            critical("🚨 FAILED TO CREATE SAMPLING SPAN! Tracer returned null span for: {}", operationName);
            return nullptr;
        }
        return std::make_shared<SamplingSpan>(span, samplingRate, true, tracer_, operationName);
    } else {
        // Return a SamplingSpan with no actual OpenTelemetry span
        opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> nullSpan;
        return std::make_shared<SamplingSpan>(nullSpan, samplingRate, false, tracer_, operationName);
    }
}

std::shared_ptr<SamplingSpan> ObservabilityManager::createSamplingSpan(const std::string &operationName,
                                                                       std::shared_ptr<OperationSpan> parentSpan,
                                                                       double samplingRate) {

    if (!initialized_) {
        return nullptr;
    }

    static thread_local bool rngInitialized = false;
    static thread_local std::mt19937 rng;
    static thread_local std::uniform_real_distribution<double> distribution(0.0, 1.0);

    if (!rngInitialized) {
        try {
            std::random_device rd;
            rng.seed(rd());
            rngInitialized = true;
        } catch (const std::exception &e) {
            critical("🚨 Random device initialization failed: {} - Using time-based fallback", e.what());
            rng.seed(static_cast<unsigned>(std::chrono::high_resolution_clock::now().time_since_epoch().count()));
            rngInitialized = true;
        }
    }

    const bool shouldSample =
        (!parentSpan || parentSpan->traceSelected_) && (samplingRate >= 1.0 || distribution(rng) < samplingRate);

    if (!tracer_) {
        critical("🚨 TRACER IS NULL! Cannot create sampling span for: {}", operationName);
        return nullptr;
    }

    opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span;
    if (shouldSample) {

        if (parentSpan) {
            auto *parentSpanPtr = parentSpan->getSpan();
            if (!parentSpanPtr) {
                warn("🚨 NULL PARENT SPAN DETECTED! Creating root sampling span for operation: {} "
                     "(This is expected when parent sampling span opted not to export)",
                     operationName);
                span = tracer_->StartSpan(operationName);
            } else {
                try {
                    auto options = opentelemetry::trace::StartSpanOptions{};
                    options.parent = parentSpanPtr->GetContext();
                    span = tracer_->StartSpan(operationName, options);
                } catch (const std::exception &e) {
                    critical("🚨 EXCEPTION getting parent span context: {} - Creating root sampling span instead",
                             e.what());
                    span = tracer_->StartSpan(operationName);
                }
            }
        } else {
            span = tracer_->StartSpan(operationName);
        }

        if (!span) {
            critical("🚨 FAILED TO CREATE SAMPLING SPAN! Tracer returned null span for: {}", operationName);
            return nullptr;
        }
    }

    auto child = std::make_shared<SamplingSpan>(span, samplingRate, shouldSample, tracer_, operationName);
    if (parentSpan && parentSpan->traceWeight_ > 1) {
        // The per-frame runner has an additional, independent sampling probability.
        auto weight = parentSpan->traceWeight_;
        if (shouldSample && samplingRate > 0 && samplingRate < 1) {
            weight = std::llround(weight / samplingRate);
        }
        child->inheritSampling(weight);
        if (!shouldSample && parentSpan->traceSelected_ && parentSpan->getSpan()) {
            // A normally skipped runner may fail later in a retained session.
            child->deferredStart_->parent = parentSpan->getSpan()->GetContext();
        }
    }
    return child;
}

SamplingSpan::SamplingSpan(opentelemetry::nostd::shared_ptr<opentelemetry::trace::Span> span, double samplingRate,
                           bool shouldExport, opentelemetry::nostd::shared_ptr<opentelemetry::trace::Tracer> tracer,
                           std::string operationName)
    : OperationSpan(span), samplingRate_(samplingRate), shouldExport_(shouldExport), tracer_(tracer),
      operationName_(std::move(operationName)) {

    // ======================================================================
    // 🚨 INHERITANCE CHECK: Verify SamplingSpan -> OperationSpan works 🚨
    // ======================================================================
    if (!span && !shouldExport) {
        trace("✅ SamplingSpan created with NULL span (shouldExport=false) - this is normal for sampling");
    } else if (span && shouldExport) {
        trace("✅ SamplingSpan created with real span (shouldExport=true) - this span will be traced");
    } else {
        warn("🚨 UNUSUAL: SamplingSpan created with span={} shouldExport={} - this is unexpected!",
             span ? "valid" : "null", shouldExport);
    }

    // Set basic attributes only if we have a span
    if (span_) {
        span_->SetAttribute("component", "creature-server");
        span_->SetAttribute("sampling.rate", samplingRate_);
        span_->SetAttribute("sampling.will_export", shouldExport_);
        trace("✅ SamplingSpan attributes set successfully");
    }
}

SamplingSpan::~SamplingSpan() {
    if (span_ && shouldExport_ && !ended_) {
        span_->SetAttribute("sampling.exported", true);
    }
    // OperationSpan owns End(), including explicit early completion.
}

void SamplingSpan::setSuccess() { OperationSpan::setSuccess(); }

void SamplingSpan::setError(const std::string &errorMessage) {
    reifySpan("error");

    if (span_) {
        span_->SetStatus(trace_api::StatusCode::kError, errorMessage);
        span_->SetAttribute("error.message", errorMessage);
        statusSet_ = true;

        // Errors always export regardless of sampling
        shouldExport_ = true;
        span_->SetAttribute("sampling.will_export", true);
        span_->SetAttribute("sampling.force_export_reason", "error");
    }
}

void SamplingSpan::forceExport() {
    reifySpan("manual");

    shouldExport_ = true;
    if (span_) {
        span_->SetAttribute("sampling.will_export", true);
        span_->SetAttribute("sampling.force_export_reason", "manual");
    }
}

void SamplingSpan::setAttribute(const std::string &key, const std::string &value) {
    if (span_) {
        span_->SetAttribute(key, value);
    } else {
        bufferedAttributes_[key] = value;
    }
}

void SamplingSpan::setAttribute(const std::string &key, int64_t value) {
    if (span_) {
        span_->SetAttribute(key, value);
    } else {
        bufferedAttributes_[key] = value;
    }
}

void SamplingSpan::setAttribute(const std::string &key, double value) {
    if (span_) {
        span_->SetAttribute(key, value);
    } else {
        bufferedAttributes_[key] = value;
    }
}

void SamplingSpan::setAttribute(const std::string &key, bool value) {
    if (span_) {
        span_->SetAttribute(key, value);
    } else {
        bufferedAttributes_[key] = value;
    }
}

void SamplingSpan::setAttribute(const std::string &key, framenum_t value) {
    if (span_) {
        span_->SetAttribute(key, static_cast<int64_t>(value));
    } else {
        bufferedAttributes_[key] = static_cast<int64_t>(value);
    }
}

void SamplingSpan::reifySpan(const char *reason) {
    forcedExport_ = true;
    if (span_ || !tracer_) {
        return;
    }
    span_ = deferredStart_ ? tracer_->StartSpan(operationName_, *deferredStart_) : tracer_->StartSpan(operationName_);
    if (!span_) {
        return;
    }
    span_->SetAttribute("component", "creature-server");
    span_->SetAttribute("sampling.rate", samplingRate_);
    span_->SetAttribute("sampling.force_export_reason", reason);
    replayBufferedAttributes();
}

void SamplingSpan::replayBufferedAttributes() {
    if (!span_) {
        return;
    }
    for (const auto &[key, value] : bufferedAttributes_) {
        std::visit([&](const auto &typedValue) { span_->SetAttribute(key, typedValue); }, value);
    }
    bufferedAttributes_.clear();
}

void SamplingSpan::recordException(const std::exception &ex) {
    reifySpan("exception");

    if (span_) {
        span_->AddEvent("exception", {{"exception.type", typeid(ex).name()}, {"exception.message", ex.what()}});
        span_->SetStatus(trace_api::StatusCode::kError, ex.what());
        statusSet_ = true;

        // Exceptions always export regardless of sampling
        shouldExport_ = true;
        span_->SetAttribute("sampling.will_export", true);
        span_->SetAttribute("sampling.force_export_reason", "exception");
    }
}

} // namespace creatures
