#!/usr/bin/env python3
"""Check that --log-level resolves config file < environment < command line.

Issue #278 gave the server a configurable log level resolved through the
project's usual three layers. The C++ unit tests in
tests/util/LogLevel_test.cpp cover the parser and how a level propagates to
each sink, but they cannot cover the resolution itself: the layering lives in
CommandLine::parseCommandLine, which reads argv, reads the environment, reads a
file from disk and calls std::exit on bad input. None of that is reachable from
a gtest binary, and a unit test that recomposed the same expression by hand
would pass happily while the production line drifted underneath it.

So this gate drives the real binary. Precedence is exactly where a three-layer
configuration regresses silently -- nothing breaks, a setting just stops being
honoured -- so it is worth the subprocess.

How it reads the answer back: the server logs "logging at <level>" at info once
it has resolved the level, so the line names the winner. That line is itself
info, so it is invisible at warn and above; every case here therefore uses
levels at or below info. The server is run with a deliberately absent network
device, which makes it exit non-zero inside parseCommandLine -- after the level
is resolved and logged, but before it touches MongoDB, audio or the filesystem.
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
import tempfile
from pathlib import Path

# A name no interface can have, so resolution fails the same way everywhere.
# The failure is the point: it ends the process early and cheaply.
ABSENT_NETWORK_DEVICE = "zzz-creature-no-such-nic0"

RESOLVED = re.compile(
    r"logging at (?P<console>[a-z]+)"
    r"(?:, feeding the Console's Server Log at (?P<websocket>[a-z]+))?"
)

VALID_LEVELS = "trace, debug, info, warn, error, critical"

failures: list[str] = []


def check(name: str, condition: bool, detail: str = "") -> None:
    if condition:
        print(f"  ok   {name}")
        return
    failures.append(f"{name}{': ' + detail if detail else ''}")
    print(f"  FAIL {name}{': ' + detail if detail else ''}")


# An empty config file, injected whenever a case does not supply its own.
#
# Without it the server would read /etc/creature/server.json when the machine
# has one, and the "no source given" case would be measuring that file instead
# of the built-in default. A nonexistent path cannot stand in here: an
# explicitly given --config must exist, by design. Empty is the neutral value.
EMPTY_CONFIG = "__empty__.json"


def run_server(
    server: Path,
    args: list[str],
    env_overrides: dict[str, str | None],
    workdir: Path,
) -> subprocess.CompletedProcess[str]:
    env = dict(os.environ)
    # Scrub both variables first. A developer with LOG_LEVEL exported would
    # otherwise silently invalidate most of this file.
    env.pop("LOG_LEVEL", None)
    env.pop("WEBSOCKET_LOG_LEVEL", None)
    for key, value in env_overrides.items():
        if value is None:
            env.pop(key, None)
        else:
            env[key] = value
    if "--config" not in args:
        args = [*args, "--config", str(workdir / EMPTY_CONFIG)]
    return subprocess.run(
        [str(server), "--network-device", ABSENT_NETWORK_DEVICE, *args],
        capture_output=True,
        text=True,
        timeout=60,
        env=env,
    )


def resolved_levels(
    server: Path,
    args: list[str],
    env_overrides: dict[str, str | None],
    workdir: Path,
) -> tuple[str | None, str | None, str]:
    """Return (console level, websocket level, combined output)."""
    completed = run_server(server, args, env_overrides, workdir)
    output = completed.stdout + completed.stderr
    match = RESOLVED.search(output)
    if match is None:
        return None, None, output
    return match.group("console"), match.group("websocket"), output


def write_config(directory: Path, name: str, payload: dict[str, object]) -> Path:
    path = directory / name
    path.write_text(json.dumps(payload, indent=2) + "\n")
    return path


def check_precedence(server: Path, workdir: Path) -> None:
    print("three-layer precedence (config file < environment < command line)")

    trace_cfg = write_config(workdir, "trace.json", {"log_level": "trace"})

    console, _, output = resolved_levels(server, [], {}, workdir)
    check(
        "no source given falls back to the built-in default of info",
        console == "info",
        f"got {console!r}\n{output}",
    )

    console, _, output = resolved_levels(server, ["--config", str(trace_cfg)], {}, workdir)
    check(
        "the config file's log_level is honoured",
        console == "trace",
        f"got {console!r}\n{output}",
    )

    console, _, output = resolved_levels(
        server, ["--config", str(trace_cfg)], {"LOG_LEVEL": "debug"}, workdir
    )
    check(
        "the environment beats the config file",
        console == "debug",
        f"got {console!r}\n{output}",
    )

    console, _, output = resolved_levels(
        server, ["--config", str(trace_cfg), "--log-level", "debug"], {}, workdir
    )
    check(
        "the command line beats the config file",
        console == "debug",
        f"got {console!r}\n{output}",
    )

    # The one that matters most, and the one a refactor is likeliest to break:
    # with all three present and the two lower layers agreeing, the flag wins.
    console, _, output = resolved_levels(
        server,
        ["--config", str(trace_cfg), "--log-level", "debug"],
        {"LOG_LEVEL": "trace"},
        workdir,
    )
    check(
        "the command line beats the environment and the config file together",
        console == "debug",
        f"got {console!r}\n{output}",
    )

    console, _, output = resolved_levels(server, ["--log-level=debug"], {}, workdir)
    check(
        "--log-level=value is scanned as well as --log-level value",
        console == "debug",
        f"got {console!r}\n{output}",
    )

    # Issue #242: a bare `FOO=` line in an EnvironmentFile means unset, not
    # malformed. Easy to leave behind in /etc/default/creature-server.
    console, _, output = resolved_levels(server, [], {"LOG_LEVEL": ""}, workdir)
    check(
        "an empty LOG_LEVEL counts as unset rather than as a bad value",
        console == "info",
        f"got {console!r}\n{output}",
    )


def check_websocket_level(server: Path, workdir: Path) -> None:
    print("the websocket level resolves separately and follows when unset")

    console, websocket, output = resolved_levels(server, ["--log-level", "trace"], {}, workdir)
    check(
        "an unset websocket level follows --log-level",
        console == "trace" and websocket is None,
        f"got console={console!r} websocket={websocket!r}\n{output}",
    )

    console, websocket, output = resolved_levels(
        server, ["--log-level", "info", "--websocket-log-level", "debug"], {}, workdir
    )
    check(
        "a websocket level more verbose than the console level is reported",
        console == "info" and websocket == "debug",
        f"got console={console!r} websocket={websocket!r}\n{output}",
    )

    console, websocket, output = resolved_levels(
        server, ["--log-level", "trace"], {"WEBSOCKET_LOG_LEVEL": "info"}, workdir
    )
    check(
        "WEBSOCKET_LOG_LEVEL is honoured from the environment",
        console == "trace" and websocket == "info",
        f"got console={console!r} websocket={websocket!r}\n{output}",
    )

    ws_cfg = write_config(
        workdir, "ws.json", {"log_level": "trace", "websocket_log_level": "info"}
    )
    console, websocket, output = resolved_levels(server, ["--config", str(ws_cfg)], {}, workdir)
    check(
        "websocket_log_level is honoured from the config file",
        console == "trace" and websocket == "info",
        f"got console={console!r} websocket={websocket!r}\n{output}",
    )


def check_rejection(server: Path, workdir: Path) -> None:
    print("a level it cannot parse is refused, from whichever layer supplied it")

    def refuses(args: list[str], env: dict[str, str | None], label: str) -> None:
        completed = run_server(server, args, env, workdir)
        output = completed.stdout + completed.stderr
        check(
            f"{label} is refused with a message naming the valid levels",
            f"must be one of {VALID_LEVELS}" in output,
            output,
        )
        # Deliberately NOT asserting a nonzero exit: every invocation in this
        # file exits nonzero anyway, because of the absent network device used
        # to end the process early, so such a check would pass no matter what
        # the parser did. Asserting the parser never GOT to the network device
        # is the real statement -- it only holds if the bad level stopped
        # startup where it was found.
        check(
            f"{label} stops startup at the level, before anything else is read",
            ABSENT_NETWORK_DEVICE not in output,
            f"startup continued past the bad level:\n{output}",
        )
        check(
            f"{label} exits nonzero",
            completed.returncode != 0,
            f"exit={completed.returncode}",
        )

    refuses(["--log-level", "inof"], {}, "a typo on the command line")
    refuses([], {"LOG_LEVEL": "inof"}, "a typo in the environment")

    bad_cfg = write_config(workdir, "bad.json", {"log_level": "inof"})
    refuses(["--config", str(bad_cfg)], {}, "a typo in the config file")

    bad_ws = write_config(workdir, "badws.json", {"websocket_log_level": "loud"})
    refuses(["--config", str(bad_ws)], {}, "a bad websocket level in the config file")

    # The whole reason the parser does not use spdlog::level::from_str, which
    # answers `off` for anything it does not recognise. Muting the server that
    # runs the show is not on offer.
    refuses(["--log-level", "off"], {}, "the level 'off'")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument(
        "--server", required=True, type=Path, help="path to the creature-server binary"
    )
    options = parser.parse_args()

    if not options.server.is_file():
        print(f"no such binary: {options.server}", file=sys.stderr)
        return 2

    with tempfile.TemporaryDirectory(prefix="creature-log-level-") as raw:
        workdir = Path(raw)
        write_config(workdir, EMPTY_CONFIG, {})
        check_precedence(options.server, workdir)
        check_websocket_level(options.server, workdir)
        check_rejection(options.server, workdir)

    print()
    if failures:
        print(f"{len(failures)} check(s) failed:", file=sys.stderr)
        for failure in failures:
            print(f"  - {failure}", file=sys.stderr)
        return 1
    print("all log level precedence checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
