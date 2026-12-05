# Issue #278 — a configurable log level, defaulting to info

## The problem

`src/server/main.cpp` built its logger with a hardcoded level:

```cpp
const auto logger = creatures::makeLogger("main", spdlog::level::debug);
```

Every logging call in the server funnels into that one logger — `spdlog::debug()`
and friends from `namespace-stuffs.h` go to the default logger, the services call
`spdlog::default_logger()` explicitly, the websocket message handlers are handed
it by `UWebSocketsServer`, and creature-common logs through
`SharedLibraryLogger`, which also calls the free functions. So one hardcoded
`debug` set the level for the whole process.

`Watchdog` was the one exception: it made its own console-only logger with
`spdlog::stdout_color_mt("watchdog")` and pinned it to debug as well.

The result in production was about 63,000 journal lines (12 MB) in a two-hour
window, dominated by `SensorReportHandler`'s "Updated sensor cache for creature
…" at one line per creature every second or two. The same logger feeds the
Console's Server Log view through `CreatureLogSink`, so the flood landed there
too, and it buried the lines that mattered during the 2026-12-05 host OOM.

## What this adds

A `--log-level` flag taking `trace`, `debug`, `info`, `warn`, `error` or
`critical`, defaulting to **info**, resolved through the server's usual three
layers: config file (`log_level`) < environment (`LOG_LEVEL`) < command line.

A second, independent `--websocket-log-level` / `WEBSOCKET_LOG_LEVEL` for the
`CreatureLogSink` feeding the Console's Server Log, so the Console can be asked
for debug while journald stays at info — or the reverse. Unset, it follows
`--log-level`.

## The two problems worth writing down

### 1. The logger exists before the command line is parsed

`makeLogger` runs at `main.cpp:234`; `parseCommandLine` runs at 241 and logs
while it works. The level therefore has to be resolved twice:

- `CommandLine::earlyLogLevel(argc, argv)` scans argv for `--log-level` and
  falls back to `LOG_LEVEL`, then to the built-in default. This is the same
  chicken-and-egg trick `findConfigFileArgument` already uses for `--config`,
  and it means `--log-level debug` is in force for the parse itself.
- Inside `parseCommandLine`, once the config file has been read, the full
  three-layer resolution is applied. A `log_level` that is only in the config
  file therefore takes effect a few lines into parsing rather than at the very
  first line — an acceptable seam, and the only one.

### 2. A sink cannot be more verbose than its logger

spdlog filters on the logger's level *before* handing a message to its sinks, so
`queue_sink->set_level(debug)` does nothing while the logger sits at info. To let
the two levels move independently:

- the **logger** level is the more verbose of the two (the floor),
- `console_sink` carries the console level,
- `queue_sink` carries the websocket level.

That floor is also what `spdlog::set_level()` writes into the registry's
`global_log_level_`, which is what later-created loggers inherit — so `Watchdog`,
constructed at `main.cpp:586`, picks it up without being told. Its hardcoded
`set_level(debug)` goes away. It is switched to `makeLogger` as well, so it gets
the same per-sink filtering as everything else instead of logging at the floor,
and its lines reach the Console's Server Log like every other logger's.

`spdlog::level::from_str` is deliberately **not** used: it returns `off` for any
string it does not recognise, so a typo would silently turn logging off. A strict
parser in `loggingUtils` returns `std::nullopt` instead and the server exits with
a message naming the valid levels — the same line this project takes on unknown
config-file keys.

## Nothing operational may be debug-only

Checked, with the 2026-12-05 incident as the test case:

- **Connection refusals** — already `warn` in `UWebSocketsServer.cpp`. No change.
- **Startup identity and configuration** — the version was `info`, but the sound
  file location, Mongo URI, audio mode, HTTP admission limits, RTP loader shape,
  ad-hoc TTL and streaming timeout were all `debug`, which meant an info-level
  journal could not answer "what was this process actually configured with?".
  Promoted to `info`. These fire once at startup.
- **Shutdown** — the `Stopping X...` lines were `info` but the matching
  `X stopped` lines were `debug`, and the E1.31 server, cache sweepers, mDNS
  publisher, transport, watchdog, event loop and status lights had no line at
  all. Since the server currently SEGVs during shutdown, a journal that stops
  mid-sequence is the diagnosis, so the whole sequence is `info` now. Around
  eighteen lines, once per shutdown.
- **The flood itself** — `SensorReportHandler`'s per-report line stays `debug`.
  It is a steady-state heartbeat, which is exactly what the default level is
  meant to exclude.

## Why precedence is tested with a subprocess

The parser and the sink propagation are unit-testable and are covered in
`tests/util/LogLevel_test.cpp`. The *resolution* is not. It lives in
`CommandLine::parseCommandLine`, which reads argv, reads the environment, reads
a file from disk and calls `std::exit` on bad input — none of it reachable from
the gtest binary, which does not even link `CommandLine.cpp`. A unit test that
recomposed the same `environmentToString(ENV, configFile.stringOr(...))`
expression by hand would keep passing while the production line drifted
underneath it, which is worse than no test.

So `tests/transport/log_level_precedence_test.py` drives the real binary, as
the transport gates already do. It reads the resolved level back off the
`logging at <level>` line, and forces an early exit with a network device that
cannot exist, so the process dies inside the parser — after the level is
resolved and logged, before MongoDB, audio or the filesystem. Each invocation
is a fraction of a second; the whole gate is about three.

Three things that caught me writing it, all worth keeping in mind if it is ever
extended:

- **`logging at <level>` is itself an `info` line,** so it is invisible at
  `warn` and above. Every case therefore uses levels at or below `info`.
- **An ambient `/etc/creature/server.json` would silently invalidate the
  "no source given" case,** which would then be measuring that file rather than
  the built-in default. Every case injects an empty `--config` unless it
  supplies its own; a nonexistent path cannot stand in, because an explicitly
  given `--config` must exist by design.
- **Asserting a nonzero exit proves nothing here,** because the absent network
  device makes every invocation exit nonzero. The rejection cases assert
  instead that startup never reached the network device, which only holds if
  the bad level stopped it where it was found.

The gate was checked against a deliberate break: removing only the environment
layer from `--log-level` fails exactly the two checks that depend on it, and
nothing else.

## Files

| File | Change |
| --- | --- |
| `src/util/loggingUtils.h/.cpp` | strict `logLevelFromName`, `logLevelName`, the two-sink `makeLogger`, `applyLogLevels` |
| `src/server/config.h` | `LOG_LEVEL_ENV`, `DEFAULT_LOG_LEVEL`, `WEBSOCKET_LOG_LEVEL_ENV` |
| `src/server/config/Configuration.h/.cpp` | `logLevel` / `websocketLogLevel` accessors |
| `src/server/config/CommandLine.h/.cpp` | `earlyLogLevel`, the two flags, resolution and validation |
| `src/server/config/ConfigFile.cpp` | `log_level` as a known key |
| `src/server/main.cpp` | bootstrap level from `earlyLogLevel`; startup and shutdown levels |
| `src/server/watchdog/Watchdog.cpp/.h` | drop the hardcoded debug, use `makeLogger` |
| `scripts/debian/default` | document `LOG_LEVEL` and `WEBSOCKET_LOG_LEVEL` |
| `scripts/debian/server.json` | document `log_level` |
| `docs/man/creature-server.8.h2m` | a LOGGING section; OPTIONS is generated from `--help` |
| `tests/util/LogLevel_test.cpp` | level parsing, aliases, rejection, sink and logger propagation |
| `tests/transport/log_level_precedence_test.py` | three-layer precedence, against the real binary |
