//
// main.cpp
//

#include <atomic>
#include <chrono>
#include <csignal>
#include <filesystem>
#include <locale>
#include <memory>
#include <string>
#include <thread>

// spdlog
#include "spdlog/sinks/stdout_color_sinks.h"
#include "spdlog/spdlog.h"

// E131Sever
#include <E131Server.h>

// MoodyCamel
#include "blockingconcurrentqueue.h"

// uvgrtp
#include "uvgrtp/version.hh"

// Opus
#include <opus.h>

// Our stuff
#include "Version.h"
#include "model/PlaylistStatus.h"
#include "server/animation/SessionManager.h"
#include "server/audio/LocalAudioPlaybackCoordinator.h"
#include "server/audio/NativeAudioPlaybackService.h"
#include "server/audio/SoundPathResolver.h"
#include "server/config.h"
#include "server/config/CommandLine.h"
#include "server/config/Configuration.h"
#include "server/config/MongoUri.h"
#include "server/database.h"
#include "server/eventloop/eventloop.h"
#include "server/eventloop/events/types.h"
#include "server/fixture/FixtureBindingDispatcher.h"
#include "server/fixture/FixturePatternRunner.h"
#include "server/gpio/gpio.h"
#include "server/jobs/JobManager.h"
#include "server/logging/SharedLibraryLogger.h"
#include "server/network/ServerMdnsRecords.h"
#include "server/storage/AdHocStore.h"
#include "util/CacheMaintenance.h"

#include "creature/timesync/TimeSyncMonitor.h"
#if CREATURE_HAS_AVAHI
#include "creature/network/AvahiPublisher.h"
#endif
#include "creature/thread/ThreadName.h"
#include "server/jobs/JobWorker.h"
#include "server/metrics/StatusLights.h"
#include "server/metrics/counters.h"
#include "server/rtp/AudioLoadExecutor.h"
#include "server/rtp/AudioStreamBuffer.h"
#include "server/rtp/MultiOpusRtpServer.h"
#include "server/sensors/SensorDataCache.h"
#include "server/storage/Storage.h"
#include "server/ws/service/DmxFixtureService.h"
#include "server/ws/service/FixtureActivityHook.h"
#include "util/AudioCache.h"
#include "util/ObservabilityManager.h"
#include "util/cache.h"
#include "util/environment.h"
#include "util/loggingUtils.h"
#include "util/websocketUtils.h"
#include "watchdog/Watchdog.h"

#include "server/transport/TransportFactory.h"
#include "server/transport/TransportServer.h"
#include "server/voice/LipSyncProcessor.h"

using creatures::Database;
using creatures::EventLoop;

namespace creatures {
std::shared_ptr<Configuration> config{};
std::shared_ptr<Database> db{};
std::shared_ptr<e131::E131Server> e131Server;
std::shared_ptr<EventLoop> eventLoop;

/**
 * Maintain a cache of the creatures. While going to the DB is very quick, there's some operations
 * that require looking them up over and over again, like streaming frames. Rather than going back
 * to the database each time, let's keep a cache of them on hand.
 */
std::shared_ptr<ObjectCache<creatureId_t, Creature>> creatureCache;

/**
 * Maps creature IDs to their currently assigned universe. This is runtime-only state that tracks
 * which universe a creature is operating on when its controller registers. This is NOT persisted
 * to the database - the creature config file on the controller is the source of truth.
 */
std::shared_ptr<ObjectCache<creatureId_t, universe_t>> creatureUniverseMap;

/**
 * Cache of DmxFixtures (lights, smoke machines, foggers, etc.). Unlike creatures, fixtures are
 * managed entirely from the Creature Console Swift app and the server's MongoDB is the source
 * of truth. This cache is hydrated from the DB at startup.
 */
std::shared_ptr<ObjectCache<fixtureId_t, DmxFixture>> fixtureCache;

/**
 * Maps fixture IDs to their currently assigned universe. Hydrated at startup from each fixture's
 * persisted assigned_universe field. Updated whenever the universe assignment changes.
 */
std::shared_ptr<ObjectCache<fixtureId_t, universe_t>> fixtureUniverseMap;

/**
 * Renders fixture patterns into DMX output over time (fade-in / hold / fade-out).
 * Driven by FixturePatternTickEvent at ~50 Hz when any patterns are active.
 */
std::shared_ptr<FixturePatternRunner> fixturePatternRunner;

/**
 * Watches creature activity transitions and arms/disarms fixture patterns to match.
 * Called from CreatureService::setActivityState via `fixtureActivityHook`.
 */
std::shared_ptr<FixtureBindingDispatcher> fixtureBindingDispatcher;

/**
 * Bridge from CreatureService to the fixture dispatcher. Installed at startup so
 * CreatureService doesn't have to link the fixture subsystem.
 */
FixtureActivityHook fixtureActivityHook;

std::shared_ptr<GPIO> gpioPins;
std::shared_ptr<SystemCounters> metrics;
std::shared_ptr<StatusLights> statusLights;
std::atomic serverShouldRun{true};

// MoodyCamel queue for outgoing websocket messages
std::shared_ptr<moodycamel::BlockingConcurrentQueue<std::string>> websocketOutgoingMessages;

// Observability manager for tracing and metrics
std::shared_ptr<ObservabilityManager> observability;

// RTP server for handling real-time protocol streaming
std::shared_ptr<rtp::MultiOpusRtpServer> rtpServer;

// Fixed worker pool for cooperative animation WAV/cache loads in RTP mode
std::shared_ptr<rtp::AudioLoadExecutor> rtpAudioLoadExecutor;

// Serializes requests for the process-global native output device.
std::shared_ptr<audio::LocalAudioPlaybackCoordinator> localAudioPlaybackCoordinator;

// Process-lifetime ALSA/CoreAudio owner in local/travel modes.
std::shared_ptr<audio::NativeAudioPlaybackService> nativeAudioPlaybackService;

// Audio cache for pre-encoded Opus files
std::shared_ptr<util::AudioCache> audioCache;

// Background prune that keeps the on-disk Opus cache from growing forever
// (issue #225). Held globally so the manual debug endpoint can preview against
// the same policy the automatic sweep applies.
std::shared_ptr<util::CacheMaintenance> audioCacheMaintenance;

// The same class, sweeping the ad-hoc pipeline's working files (issue #271).
std::shared_ptr<util::CacheMaintenance> adHocCacheMaintenance;

// Basename → canonical-path indexes over the two sound stores (issue #94).
// Request threads look up here instead of walking the tree; Storage marks
// them dirty whenever a publisher invalidates the matching sound list.
std::shared_ptr<audio::SoundStoreIndex> permanentSoundIndex;
std::shared_ptr<audio::SoundStoreIndex> adHocSoundIndex;

// Sensor data cache for storing current sensor readings from creatures
std::shared_ptr<SensorDataCache> sensorDataCache;

// Session manager for tracking active playback and handling interrupts
std::shared_ptr<class SessionManager> sessionManager;

// Job management for async background tasks
std::shared_ptr<jobs::JobManager> jobManager;
std::shared_ptr<jobs::JobWorker> jobWorker;
} // namespace creatures

// Records which signal was received, so the main loop can log it after
// returning to a context where spdlog is safe to call (the previous
// version of this handler called info() directly, which goes through
// libfmt and spdlog's mutexed sinks — not async-signal-safe, can
// deadlock if SIGINT lands while the main thread holds a sink mutex).
std::atomic<int> lastSignalReceived{0};

// Signal handler to stop the event loop. ASYNC-SIGNAL-SAFE: only
// atomic stores allowed here.
void signal_handler(int signal) {
    switch (signal) {
    case SIGINT:
    case SIGTERM:
        lastSignalReceived.store(signal, std::memory_order_relaxed);
        creatures::serverShouldRun.store(false);
        break;
    default:
        // Other signals are ignored — record so the main loop can log it.
        lastSignalReceived.store(signal, std::memory_order_relaxed);
        break;
    }
}

int main(const int argc, char **argv) {

    // Fire up the signal handlers
    std::signal(SIGINT, signal_handler);
    std::signal(SIGTERM, signal_handler);

    // Set up our locale
    std::locale::global(std::locale("en_US.UTF-8"));

    // Get the version
    std::string version = fmt::format("{}.{}.{}", CREATURE_SERVER_VERSION_MAJOR, CREATURE_SERVER_VERSION_MINOR,
                                      CREATURE_SERVER_VERSION_PATCH);

    // Set up our thread name
    // "main <version>" rather than the old long form: Linux caps thread names at
    // 15 bytes, and the old one truncated to "creature-server" — colliding with
    // the local-audio thread and losing the version, which was the point of it.
    creatures::setThreadName(fmt::format("main {}", version));

    // Create our metric counters
    creatures::metrics = std::make_shared<creatures::SystemCounters>();

    // Bring up the websocket outgoing queue
    creatures::websocketOutgoingMessages = std::make_shared<moodycamel::BlockingConcurrentQueue<std::string>>();

    // Make a logger that goes to the console and websocket clients.
    //
    // The level has to be worked out from argv and the environment here, before
    // the command line is parsed, because parsing logs as it goes -- and this
    // used to be hardcoded to debug, which is how a two-hour journal window
    // reached 63k lines and buried the shutdown crash in it (issue #278).
    // parseCommandLine applies the fully resolved level, config file included.
    const auto logger = creatures::makeLogger("main", creatures::CommandLine::earlyLogLevel(argc, argv));

    // Take over the default logger with our new one
    spdlog::set_default_logger(logger);

    // Parse out the command line options
    const auto commandLine = std::make_unique<creatures::CommandLine>();
    creatures::config = commandLine->parseCommandLine(argc, argv);

    // Leave some version info to be found. The library versions stay at debug
    // -- they answer "which build is this?", which the package version already
    // does -- but where the sounds are read from is configuration, and an
    // info-level journal has to be able to answer that (issue #278).
    info("Creature Server version {}", version);
    debug("spdlog version {}.{}.{}", SPDLOG_VER_MAJOR, SPDLOG_VER_MINOR, SPDLOG_VER_PATCH);
    debug("fmt version {}", FMT_VERSION);
    info("Sound file location: {}", creatures::config->getSoundFileLocation());
    debug("uvgrtp version {}", uvgrtp::get_version());
    debug("opus version {}", opus_get_version_string());

    // Create the observability manager
    creatures::observability = std::make_shared<creatures::ObservabilityManager>();
    creatures::observability->initialize(
        "creature-server",                       // service name
        version,                                 // service version
        creatures::config->getHoneycombApiKey(), // Honeycomb API key (empty = use local collector)
        "creature-server"                        // Honeycomb dataset name
    );
    debug("Observability manager initialized");

    // Fire up the Mongo client
    std::string mongoURI = creatures::config->getMongoURI();
    info("MongoDB URI: {}", creatures::mongo::redactUri(mongoURI));

    // Start up the database
    mongocxx::instance instance{}; // Make sure the client is ready to go
    creatures::db = std::make_shared<Database>(mongoURI);
    debug("MongoDB connection created");

    auto adHocIndexResult = creatures::db->ensureAdHocAnimationIndexes(creatures::config->getAdHocAnimationTtlHours());
    if (!adHocIndexResult.isSuccess()) {
        auto error = adHocIndexResult.getError().value();
        warn("Unable to ensure ad-hoc animation TTL index: {}", error.getMessage());
    }
    auto exchangeIndexResult =
        creatures::db->ensureAdHocExchangeIndexes(creatures::config->getAdHocAnimationTtlHours());
    if (!exchangeIndexResult.isSuccess()) {
        auto error = exchangeIndexResult.getError().value();
        warn("Unable to ensure ad-hoc exchange indexes: {}", error.getMessage());
    }
    // RTP mode never probes a local output device. This keeps the normal
    // headless production path independent of ALSA/CoreAudio availability.
    if (creatures::config->getAudioMode() != creatures::Configuration::AudioMode::RTP) {
        creatures::audio::NativeAudioConfig nativeAudioConfig{
            .deviceName = creatures::config->getSoundDeviceName(),
            .sampleRate = creatures::config->getSoundFrequency(),
            .channels = creatures::config->getSoundChannels(),
            .dialogGainDb = creatures::config->getDialogGainDb(),
            .bgmGainDb = creatures::config->getBgmGainDb(),
            .limiterCeilingDb = creatures::config->getLimiterCeilingDb(),
            .outputVolumePercent = creatures::config->getOutputVolumePercent(),
            .alsaMixerCard = creatures::config->getAlsaMixerCard(),
            .alsaMixerElement = creatures::config->getAlsaMixerElement(),
        };
        auto audioInitSpan = creatures::observability->createOperationSpan("audio.local.device.initialize");
        if (audioInitSpan) {
            audioInitSpan->setAttribute("audio.local.backend", creatures::audio::nativeAudioBackendName());
            audioInitSpan->setAttribute("audio.local.mode", creatures::config->getTravelMode() ? "travel" : "main");
            audioInitSpan->setAttribute("audio.device.name", nativeAudioConfig.deviceName.value_or("default"));
            audioInitSpan->setAttribute("audio.output.sample_rate_hz",
                                        static_cast<int64_t>(nativeAudioConfig.sampleRate));
            audioInitSpan->setAttribute("audio.output.channels", static_cast<int64_t>(nativeAudioConfig.channels));
            audioInitSpan->setAttribute("audio.dialog.gain_db", static_cast<double>(nativeAudioConfig.dialogGainDb));
            audioInitSpan->setAttribute("audio.bgm.gain_db", static_cast<double>(nativeAudioConfig.bgmGainDb));
            audioInitSpan->setAttribute("audio.limiter.ceiling_db",
                                        static_cast<double>(nativeAudioConfig.limiterCeilingDb));
            if (nativeAudioConfig.outputVolumePercent) {
                audioInitSpan->setAttribute("audio.output.volume_percent",
                                            static_cast<int64_t>(*nativeAudioConfig.outputVolumePercent));
            }
            audioInitSpan->setAttribute("audio.local.worker_count", static_cast<int64_t>(1));
            audioInitSpan->setAttribute("audio.local.queue_capacity", static_cast<int64_t>(1));
            if (!nativeAudioConfig.alsaMixerCard.empty()) {
                audioInitSpan->setAttribute("audio.mixer.card", nativeAudioConfig.alsaMixerCard);
            }
            if (!nativeAudioConfig.alsaMixerElement.empty()) {
                audioInitSpan->setAttribute("audio.mixer.element", nativeAudioConfig.alsaMixerElement);
            }
        }
        creatures::nativeAudioPlaybackService = std::make_shared<creatures::audio::NativeAudioPlaybackService>();
        if (!creatures::nativeAudioPlaybackService->initialize(std::move(nativeAudioConfig))) {
            if (audioInitSpan) {
                audioInitSpan->setAttribute("error.type", "AudioDeviceInitializationError");
                audioInitSpan->setAttribute("error.code", "local_audio.device_initialization_failed");
                audioInitSpan->setAttribute("error.message", "Unable to initialize native local audio");
                audioInitSpan->setError("Unable to initialize native local audio");
                audioInitSpan->end();
            }
            error("Unable to initialize native local audio; halting");
            std::exit(EXIT_FAILURE);
        }
        if (audioInitSpan) {
            audioInitSpan->setSuccess();
            audioInitSpan->end();
        }
        std::weak_ptr<creatures::SystemCounters> weakMetrics = creatures::metrics;
        creatures::localAudioPlaybackCoordinator = std::make_shared<creatures::audio::LocalAudioPlaybackCoordinator>(
            [weakMetrics](const creatures::audio::LocalAudioPlaybackCoordinator::Stats &stats) {
                if (auto counters = weakMetrics.lock()) {
                    counters->setLocalAudioPlaybackMetrics(stats.active, stats.queued, stats.accepted, stats.completed,
                                                           stats.replaced, stats.rejected, stats.stopped, stats.failed,
                                                           stats.timedOut);
                }
            });
        info("Native local audio started with one device worker, bounded keepalive, and one last-request-wins "
             "pending slot");
    } else {
        debug("RTP mode does not initialize a local audio device");
    }

    // Fire up the GPIO
    debug("Bringing up the GPIO pins");
    creatures::gpioPins = std::make_shared<creatures::GPIO>();

    // Fire up the watchdog
    debug("Starting up the status lights");
    creatures::statusLights = std::make_shared<creatures::StatusLights>();
    creatures::statusLights->start();

    // Create the playlist cache
    debug("Playlist cache made");

    // Create the Creature cache
    creatures::creatureCache = std::make_shared<creatures::ObjectCache<creatureId_t, creatures::Creature>>();
    debug("Created the creature cache");

    // Create the creature-to-universe mapping cache
    creatures::creatureUniverseMap = std::make_shared<creatures::ObjectCache<creatureId_t, universe_t>>();
    debug("Created the creature-to-universe mapping cache");

    // Create the DmxFixture cache and universe mapping, then hydrate from DB.
    creatures::fixtureCache = std::make_shared<creatures::ObjectCache<fixtureId_t, creatures::DmxFixture>>();
    creatures::fixtureUniverseMap = std::make_shared<creatures::ObjectCache<fixtureId_t, universe_t>>();
    creatures::fixturePatternRunner = std::make_shared<creatures::FixturePatternRunner>();
    creatures::fixtureBindingDispatcher = std::make_shared<creatures::FixtureBindingDispatcher>();
    creatures::fixtureActivityHook = [](const creatureId_t &id, creatures::runtime::ActivityReason reason,
                                        creatures::runtime::ActivityState state,
                                        std::shared_ptr<creatures::OperationSpan> parentSpan) {
        if (creatures::fixtureBindingDispatcher) {
            creatures::fixtureBindingDispatcher->onCreatureActivity(id, reason, state, std::move(parentSpan));
        }
    };
    debug("Created the DmxFixture cache, universe map, pattern runner, and binding dispatcher");
    creatures::ws::DmxFixtureService::hydrateFromDatabase();

    // Create the sensor data cache
    creatures::sensorDataCache = std::make_shared<creatures::SensorDataCache>();
    debug("Created the sensor data cache");

    // Create the session manager for interrupt handling
    creatures::sessionManager = std::make_shared<creatures::SessionManager>();
    debug("Created the session manager");

    // Create the job manager and worker for background tasks
    creatures::jobManager = std::make_shared<creatures::jobs::JobManager>();
    debug("Created the job manager");

    creatures::jobWorker = std::make_shared<creatures::jobs::JobWorker>(creatures::jobManager);
    creatures::jobWorker->start();
    info("JobWorker thread started");

    // Start up the event loop
    creatures::eventLoop = std::make_shared<EventLoop>();
    creatures::eventLoop->start();

    // Seed the tick task
    const auto tickEvent = std::make_shared<creatures::TickEvent>(TICK_TIME_FRAMES);
    creatures::eventLoop->scheduleEvent(tickEvent);

    // Signal that we're online
    creatures::gpioPins->serverOnline(true);

    // Start the RtpServer
    if (creatures::config->getAudioMode() == creatures::Configuration::AudioMode::RTP) {
        info("RTP audio mode enabled, starting RTP server");
        creatures::rtpServer = std::make_shared<creatures::rtp::MultiOpusRtpServer>();
        std::weak_ptr<creatures::SystemCounters> weakMetrics = creatures::metrics;
        creatures::rtpAudioLoadExecutor = std::make_shared<creatures::rtp::AudioLoadExecutor>(
            creatures::config->getRtpAudioLoadWorkers(), creatures::config->getRtpAudioLoadQueueCapacity(),
            [weakMetrics](const creatures::rtp::AudioLoadExecutor::Stats &stats) {
                if (auto counters = weakMetrics.lock()) {
                    counters->setRtpAudioLoadMetrics(stats.active, stats.queued, stats.accepted, stats.completed,
                                                     stats.rejected, stats.cancelled, stats.failed);
                }
            });
        info("RTP animation audio loader started with {} workers and {} queued-job capacity",
             creatures::config->getRtpAudioLoadWorkers(), creatures::config->getRtpAudioLoadQueueCapacity());
    }

    // Resolve the in-memory audio retention budget ONCE, explicitly, before
    // anything can load audio — latching it lazily on first use could freeze
    // the wrong machine's default if a load beat configuration (issue #93).
    {
        const auto memoBytes = static_cast<std::size_t>(creatures::environmentToUnsignedLongLong(
            RTP_AUDIO_MEMO_BYTES_ENV,
            creatures::config->getTravelMode() ? DEFAULT_RTP_AUDIO_MEMO_BYTES_TRAVEL : DEFAULT_RTP_AUDIO_MEMO_BYTES));
        creatures::rtp::AudioStreamBuffer::setMemoRetainBytes(memoBytes);
        info("Audio buffer retention budget: {} MB ({} mode)", memoBytes / (1024 * 1024),
             creatures::config->getTravelMode() ? "travel" : "main");
    }

    // Basename indexes for the sound stores (issue #94). Built lazily: the
    // first lookup after startup (or after an invalidation) pays for one
    // bounded walk; misses never walk the tree.
    creatures::permanentSoundIndex =
        std::make_shared<creatures::audio::SoundStoreIndex>(creatures::config->getSoundFileLocation());
    if (auto adHocRootResult = creatures::storage::root(creatures::storage::Persistence::AdHoc);
        adHocRootResult.isSuccess()) {
        creatures::adHocSoundIndex =
            std::make_shared<creatures::audio::SoundStoreIndex>(adHocRootResult.getValue().value());
    } else {
        warn("Ad-hoc sound index disabled: {}", adHocRootResult.getError()->getMessage());
    }

    // Initialize audio cache for faster Opus encoding
    try {
        // Where the encoded packets live: --audio-cache-dir, or
        // AUDIO_CACHE_DIR, or empty for the historical location inside the
        // sound library (issue #235). The main server's library is on a
        // nightly-backed-up network volume whose benefits the cache cannot
        // use, so pointing this at local disk is the faster choice there.
        creatures::audioCache = std::make_shared<creatures::util::AudioCache>(creatures::config->getSoundFileLocation(),
                                                                              creatures::config->getAudioCacheDir());
        creatures::rtp::AudioStreamBuffer::setAudioCacheInstance(creatures::audioCache);
        info("Audio cache initialized for faster Opus encoding");

        auto stats = creatures::audioCache->getStats();
        debug("Audio cache stats: {} cached files, {} hits, {} misses", stats.totalCachedFiles, stats.cacheHits,
              stats.cacheMisses);

        // Nothing ever pruned this cache in production — see issue #225 — so
        // it grew without bound inside the permanent sound root. The sweep
        // runs on its own thread (never the 1 ms event loop) and its first
        // pass is delayed, so startup never waits on a disk walk.
        const auto prunePolicy = creatures::util::AudioCache::prunePolicyForHost(creatures::config->getTravelMode());
        const auto pruneIntervalHours = creatures::environmentToUnsignedLongLong(
            AUDIO_CACHE_PRUNE_INTERVAL_HOURS_ENV, DEFAULT_AUDIO_CACHE_PRUNE_INTERVAL_HOURS);
        auto audioCacheForSweep = creatures::audioCache;
        creatures::audioCacheMaintenance = std::make_shared<creatures::util::CacheMaintenance>(
            creatures::util::CacheMaintenance::Config{.subject = "Audio cache",
                                                      .threadName = "AudioCachePrune",
                                                      .spanName = "AudioCacheMaintenance.sweep",
                                                      .startupDelay =
                                                          std::chrono::seconds(AUDIO_CACHE_PRUNE_STARTUP_DELAY_SECONDS),
                                                      .interval = std::chrono::seconds(pruneIntervalHours * 3600ULL)},
            prunePolicy,
            [audioCacheForSweep](const creatures::util::CachePrunePolicy &policy, bool dryRun,
                                 std::shared_ptr<creatures::OperationSpan> span) {
                return audioCacheForSweep->prune(policy, dryRun, std::move(span));
            });
        creatures::audioCacheMaintenance->start();
    } catch (const std::exception &e) {
        error("Failed to initialize audio cache: {}", e.what());
        warn("Audio will be encoded without caching (slower performance)");
        creatures::audioCache = nullptr;
        creatures::audioCacheMaintenance = nullptr;
        creatures::rtp::AudioStreamBuffer::setAudioCacheInstance(nullptr);
    }

    // The ad-hoc pipeline's working files (issue #271). This replaces a
    // startup-only pass that, on a server which is up for a month at a time,
    // effectively never ran -- and when it did, could not see a loose
    // `dialog_*.wav` in the root or anything inside `preview-exports/` and
    // `dialog-cache/`, because it judged each tree by the tree's own mtime.
    //
    // Same thread class as the Opus cache above. Its idle tier is the ad-hoc
    // animation TTL, so --adhoc-animation-ttl-hours governs the Mongo records
    // and the files together.
    {
        const auto adHocPolicy = creatures::storage::AdHocStore::prunePolicyForHost(
            creatures::config->getTravelMode(), creatures::config->getAdHocAnimationTtlHours());
        const auto adHocIntervalHours = creatures::environmentToUnsignedLongLong(
            ADHOC_CACHE_PRUNE_INTERVAL_HOURS_ENV, DEFAULT_ADHOC_CACHE_PRUNE_INTERVAL_HOURS);
        creatures::adHocCacheMaintenance = std::make_shared<creatures::util::CacheMaintenance>(
            creatures::util::CacheMaintenance::Config{.subject = "Ad-hoc store",
                                                      .threadName = "AdHocPrune",
                                                      .spanName = "AdHocCacheMaintenance.sweep",
                                                      .startupDelay =
                                                          std::chrono::seconds(ADHOC_CACHE_PRUNE_STARTUP_DELAY_SECONDS),
                                                      .interval = std::chrono::seconds(adHocIntervalHours * 3600ULL)},
            adHocPolicy,
            [](const creatures::util::CachePrunePolicy &policy, bool dryRun,
               std::shared_ptr<creatures::OperationSpan> span) {
                auto result = creatures::storage::AdHocStore::prune(policy, dryRun, span);
                // Publish what the sweep left behind, so Honeycomb can alert
                // before the root fills rather than after. A gauge pushed from
                // a background poll, like phcOffsetNs (#261) -- nothing walks a
                // directory on the counter path.
                if (result.isSuccess() && !dryRun && creatures::metrics) {
                    creatures::metrics->setAdHocCacheBytes(true, result.getValue()->bytesRetained);
                }
                return result;
            });
        creatures::adHocCacheMaintenance->start();

        // Where the files actually landed, which is not necessarily what was
        // configured: storage::root() falls back to the system temp directory
        // if the configured root cannot be written. Logged unconditionally so
        // the answer is in the journal before anyone needs it.
        if (auto adHocRootResult = creatures::storage::root(creatures::storage::Persistence::AdHoc);
            adHocRootResult.isSuccess()) {
            info("Ad-hoc working files: {}", adHocRootResult.getValue().value().string());
        }
    }

    // Initialize whisper lip sync engine if configured
    if (creatures::config->getLipSyncEngine() == "whisper") {
        auto whisperModelPath = creatures::config->getWhisperModelPath();
        auto cmuDictPath = creatures::config->getCmuDictPath();
        if (creatures::voice::LipSyncProcessor::initializeWhisperEngine(whisperModelPath, cmuDictPath)) {
            info("Whisper lip sync engine initialized (replaces Rhubarb)");
        } else {
            warn("Whisper lip sync engine failed to initialize, falling back to Rhubarb");
        }
    } else {
        info("Using Rhubarb lip sync engine (legacy)");
    }

    // Bring the E131Server online
    creatures::e131Server = std::make_shared<creatures::e131::E131Server>();
    creatures::e131Server->init(creatures::config->getNetworkDevice(), version, creatures::config->getTravelMode());
    creatures::e131Server->start();

    // Re-learn where each creature was last playing (issue #231). The runtime
    // creature/universe map is filled only by POST /api/v1/creature/register,
    // which controllers call at THEIR startup — so without this a server
    // restart forgets every assignment until each controller happens to
    // restart, and a dialog whose participant is powered off (or simply hasn't
    // re-registered) is refused even though its audio belongs in the room
    // regardless. A creature taken down for maintenance is still assigned to
    // the universe it was last seen on.
    if (creatures::db && creatures::creatureUniverseMap) {
        auto rememberedResult = creatures::db->getCreatureLastKnownUniverses();
        if (rememberedResult.isSuccess()) {
            const auto remembered = rememberedResult.getValue().value();
            for (const auto &[creatureId, universe] : remembered) {
                creatures::creatureUniverseMap->put(creatureId, universe);
            }
            info("Restored {} creature/universe assignment(s) from the last run", remembered.size());
        } else {
            warn("Could not restore creature/universe assignments: {}", rememberedResult.getError()->getMessage());
        }
    }

    // Fire up the watchdog
    auto watchdog = std::make_shared<creatures::Watchdog>(creatures::db);
    watchdog->start();

    // Start the web server
    auto webServer = creatures::transport::createTransportServer(*creatures::config);
    webServer->start();

    // Advertise ourselves over mDNS, so nothing on the network has to be told
    // where the server lives (issue #255). Deliberately after start() returns:
    // it blocks until the listener is bound, so the port we advertise is the
    // port that was actually bound, and a server that failed to start never
    // announces itself.
    //
    // Advertising is a convenience. A publisher that can't start says so and is
    // otherwise ignored — the show does not depend on it.
    // PTP health. This host is the grandmaster, so the reading that matters is
    // the system-to-PHC offset: phc2sys here runs CLOCK_REALTIME -> PHC, and if
    // it stops, our own clock stays NTP-correct while every creature follows a
    // free-running PHC away from the schedule we hand them — with nothing in
    // the kernel's clock status to say so (creature-common#3).
    //
    // Watching only; it changes no timing decision. A device that can't be read
    // is not a failure: the reading is simply absent.
    const auto phcDevice = creatures::environmentToString(PHC_DEVICE_ENV, creatures::timesync::DEFAULT_PHC_DEVICE);
    auto timeSyncLogger = std::make_shared<creatures::SharedLibraryLogger>("");
    const auto taiOffsetSeconds = static_cast<int32_t>(
        creatures::environmentToInt(PHC_TAI_OFFSET_ENV, creatures::timesync::DEFAULT_TAI_OFFSET_SECONDS));
    creatures::timesync::TimeSyncWatcher timeSyncWatcher(
        timeSyncLogger, std::make_unique<creatures::timesync::TimeSyncMonitor>(
                            creatures::timesync::PTP4L_READ_ONLY_SOCKET, phcDevice, taiOffsetSeconds));

#if CREATURE_HAS_AVAHI
    auto mdnsLogger = std::make_shared<creatures::SharedLibraryLogger>("mDNS: ");
    const auto mdnsDetails = creatures::network::serverDetailsFrom(
        *creatures::config, creatures::network::serverMdnsName(), version, webServer->boundPort());
    const auto mdnsService = creatures::network::makeServerService(mdnsDetails, timeSyncWatcher.current());
    creatures::network::AvahiPublisher mdnsPublisher(mdnsLogger, mdnsService);
    if (mdnsPublisher.start()) {
        info("advertising {} as {} on port {}", mdnsService.type, mdnsService.name, mdnsService.port);
    } else {
        warn("couldn't advertise over mDNS; carrying on without it");
    }
#endif

    // Seed the metric send task
    const auto metricSendEvent = std::make_shared<creatures::CounterSendEvent>(SEND_COUNTERS_FRAMES);
    creatures::eventLoop->scheduleEvent(metricSendEvent);

    // Wait for the signal handler to know when to stop
    while (creatures::serverShouldRun.load()) {
        // Keep signal-to-shutdown latency below the transport's two-second
        // dead-Mongo budget. This is the main thread, not the sacred 1 ms
        // creature event loop.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        // The watcher checks every few seconds and logs only on a change, so
        // this is cheap. A change republishes the record, exactly as the audio
        // router does it.
        if (const auto timeSync = timeSyncWatcher.poll()) {
#if CREATURE_HAS_AVAHI
            mdnsPublisher.updateTxt(creatures::network::makeServerService(mdnsDetails, *timeSync).txt);
#endif
        }

        // The record is republished only on a state change, so the offset it
        // carries stops moving between flips. Publish the watcher's cached
        // reading every time around as well, so the offset can be polled and
        // graphed instead of read once and trusted (#261).
        const auto &phcReading = timeSyncWatcher.current().phc;
        creatures::metrics->setPhcOffset(phcReading.available, phcReading.offsetNs);
    }

    // Now that we're back in a normal execution context, log the signal
    // that caused us to stop (the handler itself can't safely call info()).
    int sig = lastSignalReceived.load(std::memory_order_relaxed);
    if (sig == SIGINT) {
        info("SIGINT received, shutting down");
    } else if (sig == SIGTERM) {
        info("SIGTERM received, shutting down");
    } else if (sig != 0) {
        info("signal {} received, shutting down", sig);
    }

    /*
     * IT'S SHUT DOWN TIME! 🤪
     */

    info("starting shutdown process");

    /*
     * Every step below logs at info, both before and after.
     *
     * The server currently SEGVs during shutdown, and the whole diagnosis of
     * that is which step the journal stops after -- which is no use if the
     * sequence is only visible at debug. Half of these steps had no line at all
     * and the rest said "Stopping X..." at info and "X stopped" at debug, so a
     * normal journal could tell you a shutdown had begun and nothing else.
     * Around eighteen lines, once per shutdown (issue #278).
     */

    // Give connected clients a brief opportunity to observe the notice before
    // transport admission closes. A full second here consumed half of the
    // dead-Mongo shutdown budget without providing a delivery guarantee.
    creatures::broadcastNoticeToAllClients("Server is shutting down");
    std::this_thread::sleep_for(std::chrono::milliseconds(100));

    // Tell the E131Server to stop
    info("Stopping the E1.31 server...");
    creatures::e131Server->shutdown();
    info("E1.31 server stopped");

    // Ask the cache sweep to stop early: an in-flight prune abandons itself
    // between entries, so this never adds to shutdown time.
    if (creatures::audioCacheMaintenance) {
        info("Stopping the audio cache sweeper...");
        creatures::audioCacheMaintenance->shutdown();
        info("Audio cache sweeper stopped");
    }
    if (creatures::adHocCacheMaintenance) {
        info("Stopping the ad-hoc cache sweeper...");
        creatures::adHocCacheMaintenance->shutdown();
        info("Ad-hoc cache sweeper stopped");
    }

    // Stop advertising before the listener goes away, so nothing discovers a
    // server that is on its way out.
#if CREATURE_HAS_AVAHI
    info("Withdrawing the mDNS records...");
    mdnsPublisher.stop();
    info("mDNS records withdrawn");
#endif

    // Stop transport admission and join its request workers before tearing down
    // the remaining Mongo users or any shared application service.
    info("Stopping the web server...");
    webServer->shutdown();
    info("Web server stopped");

    // Tell the watchdog to stop. Its in-flight Mongo health check is bounded by
    // the normalized URI deadlines and joins before the pool is destroyed.
    info("Stopping the watchdog...");
    watchdog->shutdown();
    watchdog.reset();
    info("Watchdog stopped");

    // Stop the job worker
    info("Stopping job worker...");
    creatures::jobWorker->shutdown();
    creatures::jobWorker->join();
    info("JobWorker stopped");

    // Loader jobs retain event-loop, session-manager, and RTP-server handles.
    // Join them before any of those services begin teardown.
    if (creatures::rtpAudioLoadExecutor) {
        info("Stopping RTP animation audio loader...");
        creatures::rtpAudioLoadExecutor->shutdown();
        info("RTP animation audio loader stopped");
    }

    // Join the sole local playback worker before closing the native device.
    if (creatures::localAudioPlaybackCoordinator) {
        info("Stopping local audio coordinator...");
        creatures::localAudioPlaybackCoordinator->shutdown();
        info("Local audio coordinator stopped");
    }
    if (creatures::nativeAudioPlaybackService) {
        info("Stopping native audio output...");
        creatures::nativeAudioPlaybackService->shutdown();
        creatures::nativeAudioPlaybackService.reset();
        info("Native audio output stopped");
    }

    // Halt the event loop
    info("Stopping the event loop...");
    creatures::eventLoop->shutdown();
    creatures::eventLoop->join();
    info("Event loop stopped");

    // All request, job, watchdog, and event-loop work that can reach MongoDB
    // has stopped. Release the pool before the mongocxx instance leaves scope.
    info("Releasing the MongoDB connection pool...");
    creatures::db.reset();
    info("MongoDB connection pool stopped");

    // Cleanup the RTP server
    info("Stopping the RTP server...");
    creatures::rtpServer.reset(); // implicit cleanup
    info("RTP server stopped");

    info("Turning off the status lights...");
    creatures::gpioPins->serverOnline(false);
    creatures::statusLights->shutdown();
    creatures::statusLights->join();
    info("Status lights stopped");

    std::cout << "Bye! 🖖🏻" << std::endl;
    std::exit(EXIT_SUCCESS);
}
