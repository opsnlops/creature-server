#pragma once

#include <array>
#include <cstdint>

// The RTP/RTCP wire contract, shared with the controllers so neither side
// can change a port, group or payload type on its own (creature-common#1).
#include "creature/rtp/Protocol.h"

#define DEBUG_DMX_SENDER 0
#define DEBUG_STREAM_FRAMES 0

#define DEBUG_EVENT_DMX 0

#define DEBUG_ANIMATION_PLAY 0

// #define DISABLE_PLAY_SAFETY_CHECKS      1

// How often the timer event fires
#define TICK_TIME_FRAMES 60000

// How often should we send our counters to the web socket clients?
#define SEND_COUNTERS_FRAMES 15000 // 15 * 1000 (the server runs at a 1ms frame rate)

// How many frames should we wait before starting an animation
#define ANIMATION_DELAY_FRAMES 500

// How many milliseconds per frame? (This should almost always be 1.)
#define EVENT_LOOP_PERIOD_MS 1

#define DB_URI_ENV "MONGO_URI"
#define DEFAULT_DB_URI                                                                                                 \
    "mongodb://10.19.63.5/?serverSelectionTimeoutMS=750&connectTimeoutMS=500&socketTimeoutMS=1000&waitQueueTimeoutMS=" \
    "250&wTimeoutMS=750"
#define SERVER_PORT_ENV "SERVER_PORT"

// Which PTP hardware clock to compare CLOCK_REALTIME against. ptp4l runs with
// phc_index -1, so it derives the device from the interface; this is only a
// default, and the NIC has moved once already (creature-common#3).
#define PHC_DEVICE_ENV "PHC_DEVICE"

// The TAI-UTC offset to assume when neither ptp4l nor the kernel will supply
// one. On this grandmaster neither does: ptp4l will not vouch for an
// untraceable clock, and systemd-timesyncd never sets the kernel's. The
// library default is 37, which the CGPM made effectively permanent in 2022;
// this exists so a surprise does not need a rebuild (creature-common#10).
#define PHC_TAI_OFFSET_ENV "PHC_TAI_OFFSET"
#define DEFAULT_SERVER_PORT 8000
#define HTTP_MAX_CONNECTIONS_ENV "HTTP_MAX_CONNECTIONS"
#define DEFAULT_HTTP_MAX_CONNECTIONS 512
#define HTTP_MAX_CONNECTIONS_PER_PEER_ENV "HTTP_MAX_CONNECTIONS_PER_PEER"
#define DEFAULT_HTTP_MAX_CONNECTIONS_PER_PEER 64
#define DB_NAME "creature_server"
#define CREATURES_COLLECTION "creatures"
// Database-owned runtime state on the creature document, not controller
// configuration: the universe we last saw this creature playing on. Stripped
// before strict config parsing, the same way _id is (issue #231).
#define CREATURE_LAST_KNOWN_UNIVERSE_FIELD "last_known_universe"
#define ANIMATIONS_COLLECTION "animations"
#define PLAYLISTS_COLLECTION "playlists"
#define ADHOC_ANIMATIONS_COLLECTION "adhoc_animations"
#define ADHOC_EXCHANGES_COLLECTION "adhoc_exchanges"
#define FIXTURES_COLLECTION "fixtures"
#define DIALOG_SCRIPTS_COLLECTION "dialog_scripts"
#define MUSIC_PIECES_COLLECTION "music_pieces"
#define STORYBOARDS_COLLECTION "storyboards"
#define STAGES_COLLECTION "stages"

#define SOUND_FILE_LOCATION_ENV "SOUND_FILE_LOCATION"
#define DEFAULT_SOUND_FILE_LOCATION "sounds/"

#define SOUND_DEVICE_NAME_ENV "SOUND_DEVICE_NAME"
#define DEFAULT_SOUND_DEVICE_NAME ""

#define DIALOG_GAIN_DB_ENV "DIALOG_GAIN_DB"
#define DEFAULT_DIALOG_GAIN_DB 0.0
#define BGM_GAIN_DB_ENV "BGM_GAIN_DB"
#define DEFAULT_BGM_GAIN_DB 0.0
#define LIMITER_CEILING_DB_ENV "LIMITER_CEILING_DB"
#define DEFAULT_LIMITER_CEILING_DB -1.0
#define OUTPUT_VOLUME_PERCENT_ENV "OUTPUT_VOLUME_PERCENT"
#define ALSA_MIXER_CARD_ENV "ALSA_MIXER_CARD"
#define DEFAULT_ALSA_MIXER_CARD "default"
#define ALSA_MIXER_ELEMENT_ENV "ALSA_MIXER_ELEMENT"
#define DEFAULT_ALSA_MIXER_ELEMENT ""

#define SOUND_FREQUENCY_ENV "SOUND_FREQUENCY"
#define DEFAULT_SOUND_FREQUENCY 48000

#define SOUND_CHANNELS_ENV "SOUND_CHANNELS"
#define DEFAULT_SOUND_CHANNELS 6

#define AUDIO_MODE_ENV "AUDIO_MODE"
#define DEFAULT_AUDIO_MODE "rtp"

// Travel mode: server + controllers all on one Pi. Forces stereo local audio
// and keeps sACN multicast on-host (TTL 0).
#define TRAVEL_MODE_ENV "TRAVEL_MODE"
#define DEFAULT_TRAVEL_MODE 0

#define NETWORK_DEVICE_NAME_ENV "NETWORK_DEVICE_NAME"
#define DEFAULT_NETWORK_DEVICE_NAME "eth0"

#define VOICE_API_KEY_ENV "VOICE_API_KEY"
#define DEFAULT_VOICE_API_KEY ""

// Model for the speech paths that want a performance more than they want low
// latency: multi-character dialog and pre-rendered voice files (issues #220,
// #244). Ad-hoc speech is deliberately not covered — it stays on the creature's
// own voice.model_id, which is already per-creature configuration, and has to
// be one of the fast families.
#define EXPRESSIVE_VOICE_MODEL_ENV "EXPRESSIVE_VOICE_MODEL"
#define DEFAULT_EXPRESSIVE_VOICE_MODEL "eleven_v4"

// The model every creature speaks ad-hoc with. Settled here rather than per
// creature: it describes how we talk to ElevenLabs, not anything about a bird,
// and keeping it per creature had already drifted into one deprecated model,
// one that no ad-hoc socket serves at all, and one creature with none (#250).
//
// Its value also chooses the socket, because the two cannot disagree: the
// text-to-dialogue socket serves only the v3/v4 families and refuses the fast
// models with 403, while the text-to-speech socket refuses v3/v4 with 400. So
// a tag-capable model means performed audio tags over the dialogue socket, and
// anything else means the text-to-speech socket (issue #248).
//
// The default is v4 Turbo because it won on both counts after a night on the
// real birds: it performs audio tags instead of reading them aloud, AND it
// reaches first audio in ~140 ms against ~193 ms for eleven_flash_v2_5, which
// it replaced. The birds sound different but still themselves — the voice is
// unchanged, the model rendering it is not.
//
// Setting this to a fast model still works and still uses the text-to-speech
// socket, which is the escape hatch if ElevenLabs regresses on a model only
// days old.
#define ADHOC_VOICE_MODEL_ENV "ADHOC_VOICE_MODEL"
#define DEFAULT_ADHOC_VOICE_MODEL "eleven_v4_turbo"

#define RHUBARB_BINARY_PATH_ENV "RHUBARB_BINARY_PATH"
#define DEFAULT_RHUBARB_BINARY_PATH "/usr/bin/rhubarb"

#define WHISPER_MODEL_PATH_ENV "WHISPER_MODEL_PATH"
#define DEFAULT_WHISPER_MODEL_PATH "/usr/share/creature-server/data/ggml-base.en.bin"

#define CMU_DICT_PATH_ENV "CMU_DICT_PATH"
#define DEFAULT_CMU_DICT_PATH "/usr/share/creature-server/data/cmudict.dict"

// Lip sync engine selection: "whisper" or "rhubarb"
#define LIP_SYNC_ENGINE_ENV "LIP_SYNC_ENGINE"
#define DEFAULT_LIP_SYNC_ENGINE "whisper"

#define ADHOC_ANIMATION_TTL_HOURS_ENV "ADHOC_ANIMATION_TTL_HOURS"
#define DEFAULT_ADHOC_ANIMATION_TTL_HOURS 12

// Logging. Used to be hardcoded to debug, which buried the lines that mattered
// under a steady-state heartbeat -- about 63k journal lines in two hours
// (issue #278). WEBSOCKET_LOG_LEVEL filters the CreatureLogSink feeding the
// Console's Server Log view and follows LOG_LEVEL when it is unset, so the
// Console can be asked for debug while journald stays at info.
#define LOG_LEVEL_ENV "LOG_LEVEL"
#define DEFAULT_LOG_LEVEL "info"
#define WEBSOCKET_LOG_LEVEL_ENV "WEBSOCKET_LOG_LEVEL"

#define HONEYCOMB_API_KEY_ENV "HONEYCOMB_API_KEY"
#define DEFAULT_HONEYCOMB_API_KEY ""

// Event loop tracing sampling rate (0.0 to 1.0)
// This controls what percentage of normal event loop frames get traced
// Errors and exceptions are always traced regardless of this setting
#define EVENT_LOOP_TRACE_SAMPLING_ENV "EVENT_LOOP_TRACE_SAMPLING"
#define DEFAULT_EVENT_LOOP_TRACE_SAMPLING 0.00005 // 0.005% = 1 in 20,000 healthy frames

// RTP Fragmentation - useful for WiFi and networks without jumbo frame support

// Cooperative animation RTP audio loader. Main production servers have enough
// CPU/RAM to keep several cache-hit loads resident; cache-miss encoding still
// has its own single-flight gate because each file fans out to 17 Opus workers.
#define RTP_AUDIO_LOAD_WORKERS_ENV "RTP_AUDIO_LOAD_WORKERS"
#define DEFAULT_RTP_AUDIO_LOAD_WORKERS 4
#define RTP_AUDIO_LOAD_QUEUE_CAPACITY_ENV "RTP_AUDIO_LOAD_QUEUE_CAPACITY"
#define DEFAULT_RTP_AUDIO_LOAD_QUEUE_CAPACITY 64

#define SOUND_BUFFER_SIZE 2048 // Higher = less CPU, lower = less latency

#define STREAMING_TIMEOUT_FRAMES_ENV "STREAMING_TIMEOUT_FRAMES"
// How long after the last stream frame before we declare streaming over. Frames are 1ms,
// so this is real time: 1000 = one second. The console sends a frame every 20ms, but
// Wi-Fi jitter and client-side hiccups make gaps well past 60ms routine — the old value
// of 60 declared "streaming stopped" mid-stream on any hiccup, minting a fresh session
// UUID and restarting idle every second or two for an entire live session (issue #73).
// Streaming take-over is instant regardless; the only cost of a longer timeout is the
// creature holding its last streamed pose slightly longer before idle resumes once the
// operator actually lets go.
#define DEFAULT_STREAMING_TIMEOUT_FRAMES 1000 // 1s at 1ms frame rate

// Should we use the GPIO devices for LEDs? This only works on the Raspberry Pi,
// since Macs don't have these 😅
#define USE_GPIO_ENV "USE_GPIO"
#define DEFAULT_USE_GPIO 0
#define GPIO_DEVICE "/dev/gpiomem"

// Which pins to use
#define SERVER_RUNNING_GPIO_PIN 17
#define PLAYING_ANIMATION_GPIO_PIN 27
#define PLAYING_SOUND_GPIO_PIN 22
#define RECEIVING_STREAM_FRAMES_GPIO_PIN 23
#define SENDING_DMX_GPIO_PIN 24
#define HEARTBEAT_GPIO_PIN 25

// How often should the watchdog / status lights thread run?
#define WATCHDOG_THREAD_PERIOD_MS 250

// When a client updates the database, how long should we wait before sending a message to invalidate
// the caches?
#define CACHE_INVALIDATION_DELAY_TIME 50

// RTP (Real-time Transport Protocol) settings
//
// Using standard RTP port range for better compatibility with tools like Wireshark and VLC
//

// The ports, sample rate, channel count, frame length, samples per frame and
// Opus payload type are the wire contract, and they live in creature-common so
// the server and the controllers cannot define them differently
// (creature-common#1). Only the server's own tuning is left here.
static constexpr uint32_t RTCP_REPORT_INTERVAL_MS = 1000; // Active-stream timing update cadence
static constexpr uint8_t RTP_PRIMING_FRAMES = 4;
static constexpr uint64_t RTP_PRIMING_DURATION_FRAMES =
    RTP_PRIMING_FRAMES * creatures::rtp::FRAME_MS / EVENT_LOOP_PERIOD_MS;
static constexpr int RTP_PCM_BYTES =
    creatures::rtp::SAMPLES_PER_FRAME * sizeof(int16_t) * creatures::rtp::CHANNEL_COUNT;
static constexpr int RTP_STANDARD_MTU_PAYLOAD = 1452; // Standard ethernet MTU minus IP/UDP/RTP headers
static constexpr int RTP_BITRATE = 256000;            // 256 kbps for Opus (super quality)

// Aggregate audio-content ceilings (issue #93). One duration constant drives
// BOTH the encode path and the cache-read path, which used to disagree wildly:
// encoding capped at ~5.5 minutes while the cache reader accepted 512 MiB per
// channel — 8.5 GiB across 17 channels — before any aggregate check. 15
// minutes comfortably covers real show content (DialogWav.h documents realistic
// scenes as well under an hour; nothing to date approaches 15 minutes) while
// bounding a cache load to a deterministic ~600 MB.
// NOTE: this ceiling also governs the transient decode allocation. At 900 s a
// cache miss holds ~1.47 GB of interleaved PCM while encoding (17 ch x 48 kHz
// x 2 B), on top of the encoded output. That is comfortable on the 64 GB main
// server; the 8 GB travel Pi runs local audio rather than RTP encodes today,
// and lowering this constant is the lever if that ever changes.
static constexpr uint32_t RTP_MAX_AUDIO_SECONDS = 900;
static constexpr std::size_t RTP_MAX_FRAMES_PER_CHANNEL =
    static_cast<std::size_t>(RTP_MAX_AUDIO_SECONDS) * 1000 / creatures::rtp::FRAME_MS; // 90,000 ten-ms frames

// Accounting overhead applied per encoded frame when budgeting memory: the
// std::vector object plus a typical allocator header. Approximate on purpose —
// the budget needs determinism, not byte-exactness.
static constexpr std::size_t RTP_ENCODED_FRAME_OVERHEAD_BYTES = 64;

// Opus runs VBR with FEC, so a dense passage can average meaningfully above
// the nominal bitrate. Budgeting at exactly nominal would let a legitimately
// encoded near-ceiling file publish and then be refused by the reader on every
// play — permanent re-encode thrash. 50% headroom covers realistic VBR spread
// (issue #93 review); the save path enforces the same number, so anything
// published is always loadable.
static constexpr std::size_t RTP_ENCODED_VBR_HEADROOM_PERCENT = 150;

// Aggregate encoded payload + overhead across all 17 channels at the duration
// ceiling (~900 MB with headroom). Checked BEFORE allocation on the cache-read
// path AND before publication on the save path.
static constexpr std::size_t RTP_MAX_ENCODED_TOTAL_BYTES =
    RTP_MAX_FRAMES_PER_CHANNEL * static_cast<std::size_t>(creatures::rtp::CHANNEL_COUNT) *
    (static_cast<std::size_t>(RTP_BITRATE) / 8 * creatures::rtp::FRAME_MS / 1000 + RTP_ENCODED_FRAME_OVERHEAD_BYTES) *
    RTP_ENCODED_VBR_HEADROOM_PERCENT / 100;

// In-memory retention budget for the AudioStreamBuffer memo (issue #93):
// recently played shows stay warm across playbacks, bounded by bytes. The main
// server has 64 GB (1 GiB of warm Opus covers a full evening of material); the
// travel server is an 8 GB Pi, so travel mode defaults far smaller. The env
// var overrides both.
#define RTP_AUDIO_MEMO_BYTES_ENV "RTP_AUDIO_MEMO_BYTES"
#define DEFAULT_RTP_AUDIO_MEMO_BYTES (1024ULL * 1024ULL * 1024ULL)
#define DEFAULT_RTP_AUDIO_MEMO_BYTES_TRAVEL (128ULL * 1024ULL * 1024ULL)

// On-disk Opus cache growth bounds (issue #225).
//
// The cache stores 17 Opus channels per sound at RTP_BITRATE, so one minute of
// cached material costs roughly 17 x 256 kbps = 32 MB. A three-minute music
// piece is ~98 MB, which is why "the source WAV still exists" is not a
// sufficient retention rule once the music library (#202) starts generating
// material continuously: the live-source population itself grows without
// bound, and orphan pruning can never reclaim any of it.
//
// Two tiers bound it, in this order:
//
//  * Idle eviction. An entry not READ in longer than the idle age is dropped.
//    90 days means "not played in a quarter", comfortably out of rotation for
//    a show that runs most days of the year, so this should only ever catch
//    the long tail. It clears out the tail but bounds nothing by itself.
//  * Size cap. Whatever survives is held under a byte ceiling by evicting
//    strictly least-recently-read entries first. This is the tier that
//    actually bounds the cache, and it logs a warning when it engages,
//    because engaging means the library outgrew its budget.
//
// Travel mode gets both far tighter: the travel server is an 8 GB Pi with
// little disk headroom, while the main server has 64 GB and room to keep a
// season of material warm. Same split as the in-memory memo budget above.
//
// Either env var set to 0 disables that tier.
// Where the on-disk Opus cache lives (issue #235). Unset keeps the historical
// behaviour: a hostname-scoped `.opus_cache` INSIDE the sound library. Set, the
// cache root becomes <AUDIO_CACHE_DIR>/<hostname>.
//
// Worth moving because the cache is derived, regenerable, hostname-scoped data:
// nothing reads another host's entries and nothing needs it restored from a
// backup, so storing it on the sound library's slow, nightly-backed-up network
// volume pays that volume's cost on the cache's hot path and collects none of
// its benefits.
// Where the packaged JSON configuration lives (issue #237). Read before the
// environment and the command line, both of which override it, so the file is
// the base layer rather than an authority. Read only if present, so a dev build
// with no /etc/creature needs neither the file nor the --config flag.
#define DEFAULT_CONFIG_FILE_PATH "/etc/creature/server.json"

#define AUDIO_CACHE_DIR_ENV "AUDIO_CACHE_DIR"
#define DEFAULT_AUDIO_CACHE_DIR ""

#define AUDIO_CACHE_MAX_IDLE_DAYS_ENV "AUDIO_CACHE_MAX_IDLE_DAYS"
#define DEFAULT_AUDIO_CACHE_MAX_IDLE_DAYS 90ULL
#define DEFAULT_AUDIO_CACHE_MAX_IDLE_DAYS_TRAVEL 21ULL

#define AUDIO_CACHE_MAX_BYTES_ENV "AUDIO_CACHE_MAX_BYTES"
#define DEFAULT_AUDIO_CACHE_MAX_BYTES (32ULL * 1024ULL * 1024ULL * 1024ULL)
#define DEFAULT_AUDIO_CACHE_MAX_BYTES_TRAVEL (4ULL * 1024ULL * 1024ULL * 1024ULL)

// How often the background sweep runs, and how long it waits after startup
// before its first pass. The delay keeps the walk off the startup critical
// path and out of contention with the first show's audio loads; the sweep
// itself never runs on the 1 ms event loop thread (issue #225).
#define AUDIO_CACHE_PRUNE_INTERVAL_HOURS_ENV "AUDIO_CACHE_PRUNE_INTERVAL_HOURS"
#define DEFAULT_AUDIO_CACHE_PRUNE_INTERVAL_HOURS 6ULL
static constexpr uint32_t AUDIO_CACHE_PRUNE_STARTUP_DELAY_SECONDS = 60;

// Where the ad-hoc pipeline keeps its working files (issue #271): the
// `AdHoc`, `GenerationCache` and `JobScratch` buckets in
// `creatures::storage`. This used to be `std::filesystem::temp_directory_path()`,
// which on the mainstage host is a 31 GB tmpfs -- so an afternoon of ad-hoc
// renders at 1.63 MB per second of 17-channel audio spent RAM until the box
// wedged.
//
// /var/cache/<package> is the FHS 5.5 and Debian Policy 9.1.1 home for data a
// program generates by expensive work, must keep valid across invocations and
// reboots, and can always regenerate -- which is precisely an ad-hoc render.
// Same reasoning, and the same directory, as the Opus packet cache (#235).
//
// The default lives HERE rather than only in the packaged server.json, because
// that file is a dpkg conffile: a host with local edits would keep writing to
// /tmp after an upgrade, and the fix has to land with the package.
#define ADHOC_CACHE_DIR_ENV "ADHOC_CACHE_DIR"
#define DEFAULT_ADHOC_CACHE_DIR "/var/cache/creature-server"

// Ceiling on the ad-hoc root, evicted least-recently-used first once the idle
// tier has run. The root had no bound at all before #271.
//
// 16 GiB on the main server is deliberately less than the 31 GB tmpfs it used
// to share, so the new location is not just a bigger place to leak into; the
// travel Pi has 8 GB of RAM and a small disk, so it gets 2 GiB. Set to 0 to
// disable the tier.
#define ADHOC_CACHE_MAX_BYTES_ENV "ADHOC_CACHE_MAX_BYTES"
#define DEFAULT_ADHOC_CACHE_MAX_BYTES (16ULL * 1024ULL * 1024ULL * 1024ULL)
#define DEFAULT_ADHOC_CACHE_MAX_BYTES_TRAVEL (2ULL * 1024ULL * 1024ULL * 1024ULL)

// How often the ad-hoc sweep runs. Hourly rather than the Opus cache's six
// hours because this root turns over far faster: its idle tier is the ad-hoc
// animation TTL (12 h by default, --adhoc-animation-ttl-hours), so one knob
// still governs both the Mongo TTL and the files on disk.
#define ADHOC_CACHE_PRUNE_INTERVAL_HOURS_ENV "ADHOC_CACHE_PRUNE_INTERVAL_HOURS"
#define DEFAULT_ADHOC_CACHE_PRUNE_INTERVAL_HOURS 1ULL
static constexpr uint32_t ADHOC_CACHE_PRUNE_STARTUP_DELAY_SECONDS = 90;

// Nothing this young is ever evicted, by either tier. The size tier sorts by
// age and would otherwise be free to delete the directory a streaming session
// is writing into right now -- the idle tier alone cannot protect it, because
// the cap ignores the idle cutoff by design.
static constexpr uint32_t ADHOC_CACHE_MIN_AGE_SECONDS = 15 * 60;

// Warning check for standard MTU (this will trigger on WiFi without fragmentation)
static_assert(RTP_PCM_BYTES > RTP_STANDARD_MTU_PAYLOAD,
              "Audio chunk size requires fragmentation on standard MTU networks");
