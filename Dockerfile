
FROM debian:trixie AS build

RUN apt update && apt upgrade -y

# apt update again in the same layer as install so the package index is always
# fresh right before the install resolves versions. Without this, a cached update
# layer can pin a point-release version that Debian has since removed from the pool
# (e.g. an openssl security bump), making apt install 404 with exit 100.
RUN apt update && apt install -y \
        cmake \
        dpkg-dev \
        file \
        clang-19 \
        git \
        help2man \
        libbson-dev \
        libcurl4-openssl-dev \
        libasound2-dev \
        libavahi-client-dev \
        libmp3lame-dev \
        libprotobuf-dev \
        libpthreadpool-dev \
        libsasl2-dev \
        libssl-dev \
        libsystemd-dev \
        libutf8proc-dev \
        libuv1-dev \
        locales-all \
        ninja-build \
        pkgconf \
        protobuf-compiler \
        util-linux \
        uuid-dev

# Two of those are not compilers and deserve a word.
#
# help2man generates the manual page, which it does by RUNNING the binary we
# just built and capturing --help. That is also why locales-all is here and no
# longer only in the package stage below: main() calls
# std::locale::global(std::locale("en_US.UTF-8")) before anything else, and a
# default debian:trixie image carries only C, C.utf8 and POSIX -- so the
# binary throws "locale::facet::_S_create_c_locale name not valid" and exits
# before printing any help at all. The builder has to be able to run what it
# builds.

# Use the clang-19 we installed above (without this, CMake picks Debian's default gcc)
ENV CC=clang-19
ENV CXX=clang++-19

# ---- Phase 1: build all FetchContent dependencies in a layer that only
# invalidates when CMakeLists.txt / cmake/ / lib/ change. The heavy compile
# (Mongo C/C++ driver, OTel, uWebSockets,
# whisper, opus, uvgrtp, googletest, fmt, spdlog) lands here and gets reused
# by every subsequent build that doesn't change those inputs. See issue #13.

RUN mkdir -p /build/creature-server
COPY cmake/ /build/creature-server/cmake
COPY lib/ /build/creature-server/lib
COPY LICENSE README.md CMakeLists.txt /build/creature-server/
COPY docs/transport-route-manifest.json /build/creature-server/docs/transport-route-manifest.json
COPY scripts/transport-route-manifest.py /build/creature-server/scripts/transport-route-manifest.py

# CMakeLists.txt's top-level configure_file() needs this template at configure
# time (see CMakeLists.txt:27). Pulled in by itself in Phase 1 so we don't have
# to COPY src/ wholesale just for one file — that'd defeat the cache split.
COPY src/server/Version.h.in /build/creature-server/src/server/Version.h.in

# Note: VERSION.txt is deliberately NOT COPYed in Phase 1 — that'd invalidate
# this layer (and force a deps_only rebuild) on every release. CMakeLists.txt
# falls back to "0.0.0" when VERSION.txt is absent; the real version is
# applied in Phase 2 after the deps cache is locked in. See issue #18.

# Clone the base64 lib if not already present (lib/base64 might be in-tree
# or might need fetching depending on how the workspace was set up).
RUN if [ ! -f /build/creature-server/lib/base64/include/base64.hpp ]; then \
        git clone https://github.com/tobiaslocker/base64.git /build/creature-server/lib/base64; \
    fi

# Configure CMake. file(GLOB serverFiles src/...) returns an empty list at
# this stage (src/ doesn't exist yet) but configure succeeds — add_executable
# doesn't check source-file existence, only the build does. We're not going
# to build the executable in this layer.
RUN cd /build/creature-server && \
    mkdir build && cd build && \
    cmake -DCMAKE_MAKE_PROGRAM=ninja -G Ninja \
          -DCMAKE_BUILD_TYPE=Release \
          ..

# Parallel compile jobs for both ninja steps. 8 suits the GHA runners; a
# local build can pass all of Docker's CPUs, e.g.
#   --build-arg NINJA_JOBS=$(docker info --format '{{.NCPU}}')
ARG NINJA_JOBS=8

# Pre-compile every heavy FetchContent dep via the deps_only umbrella target
# (defined in CMakeLists.txt). This is the ~15 minute step today; with this
# layer cached it only re-runs when CMakeLists / cmake / lib change.
RUN cd /build/creature-server/build && ninja -j${NINJA_JOBS} deps_only

# ---- Phase 2: copy our source + build the final binary. Only this layer
# re-runs on a typical "I changed a .cpp file" PR.

COPY src/ /build/creature-server/src
COPY tests/ /build/creature-server/tests
COPY run_linux_tests.sh /build/creature-server/run_linux_tests.sh

# The whole scripts/ tree, because cpack packages things from it: the maintainer
# scripts and conffiles list under debian/, the /etc files, and the systemd
# units. 136K, so copying all of it costs nothing.
#
# Deliberately the whole directory and not named subdirectories. Copying
# scripts/debian/ alone was the first fix here, and adding the systemd units one
# step later broke the build in exactly the same way — install() cannot find a
# file that never entered the image. Anything new under scripts/ that packaging
# needs now just works (issues #235, #237, #240).
#
# Phase 2, NOT phase 1: these change independently of the heavy FetchContent
# deps, so copying them up there would bust that cache every time a config
# default or a unit comment changes (issue #18). Phase 1 keeps its own narrow
# copy of transport-route-manifest.py because the manifest check runs during
# that configure.
#
# Note the silent half of this: install() fails loudly on a missing file, but
# CPACK_DEBIAN_PACKAGE_CONTROL_EXTRA resolves missing maintainer scripts to
# nothing at all — a package that builds and installs while creating neither the
# service user nor the cache directory.
COPY scripts/ /build/creature-server/scripts

# The hand-written half of the manual page (SERVICE, CONFIGURATION, FILES,
# EXAMPLES), spliced into the generated options by help2man --include. Copied
# here in Phase 2 rather than up with docs/transport-route-manifest.json so
# that editing the prose rebuilds only the final layers.
COPY docs/man/ /build/creature-server/docs/man

# Real project version goes here, AFTER the deps_only layer is sealed. The
# Phase 2 cmake reconfigure below re-reads VERSION.txt and applies it to
# project() / Version.h / the .deb metadata. See issue #18.
COPY VERSION.txt /build/creature-server/

# Re-run cmake configure so the file(GLOB) source-list calls re-evaluate
# against the now-populated src/ tree. (Without this, ninja would still see
# the empty-src configuration from Phase 1.) Configure is fast — a few seconds
# — once the FetchContent sources are already populated.
RUN cd /build/creature-server/build && cmake .. && ninja -j${NINJA_JOBS}

# Run the suite. Until issue #279 the gtest target was compiled and never
# executed, so a test that failed to *build* broke CI while a test that failed
# to *assert* did not -- 251 lines of new tests in #277 reached production
# having run only on a laptop.
#
# run_linux_tests.sh rather than ./creature-server-test directly: it carries
# the exclude list for the mongoc FetchContent fixture tests (which fail on a
# bare ctest and are not our code), and it picks up the non-gtest ctest entries
# too -- neutral-framework-boundary, transport-route-manifest and the transport
# contract harness self-test. The live uWebSockets gates stay out on their own,
# behind CREATURE_RUN_UWS_LIVE_GATE.
#
# In the `build` stage, not `package`: it shares the compile's cache key, so it
# re-runs exactly when the code it tests changes, and `package` inherits a tree
# whose tests have passed. ~950 tests in tens of seconds against a 15-25 minute
# package build.
RUN cd /build/creature-server && ./run_linux_tests.sh build

# CPack package export for Linux validation from a macOS host. This is a build
# artifact stage, not a runtime image; production installs the resulting .deb.
FROM build AS package

# locales-all used to be installed here, so the extracted payload would run
# under the same en_US.UTF-8 locale contract as an installed package rather
# than under an intentionally minimal builder. The builder is no longer
# locale-free -- help2man has to run the binary to generate the manual page --
# so this stage inherits the locale from `build` above and the install would be
# a no-op. The .deb still declares locales-all as a runtime dependency, which
# is what actually matters on a creature.

# Make a package
RUN mkdir -p /package
RUN cd /build/creature-server/build && cpack -G DEB && cp *.deb /package

# Validate the exact filesystem payload that will be deployed. The smoke gate
# extracts the package, checks its runtime links and notices, then boots the
# packaged binary and runs the production gate against it.
RUN python3 /build/creature-server/tests/transport/debian_package_smoke_test.py \
        --package /package/creature-server_*.deb \
        --network-device lo
