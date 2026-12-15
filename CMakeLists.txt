cmake_minimum_required(VERSION 3.25)

# Project version lives in VERSION.txt at the repo root — NOT inline here —
# so version bumps don't invalidate the Docker dep-layer cache (issue #18).
#
# Local builds: VERSION.txt is always present, picked up normally.
# Docker Phase 1 (the heavy deps_only build): VERSION.txt is deliberately
# NOT COPYed yet — the fallback below lets cmake configure succeed with a
# placeholder so the deps_only target builds against a stable, cacheable
# layer. Docker Phase 2 COPYs VERSION.txt right before the reconfigure +
# final build, which picks up the real value for the executable + .deb.
set(CREATURE_SERVER_VERSION "0.0.0")
if(EXISTS "${CMAKE_SOURCE_DIR}/VERSION.txt")
    file(STRINGS "${CMAKE_SOURCE_DIR}/VERSION.txt" CREATURE_SERVER_VERSION LIMIT_COUNT 1)
    string(STRIP "${CREATURE_SERVER_VERSION}" CREATURE_SERVER_VERSION)
endif()

project(creature-server
        VERSION "${CREATURE_SERVER_VERSION}"
        DESCRIPTION "Server for April's Creatures"
        HOMEPAGE_URL https://github.com/opsnlops/creature-server
        LANGUAGES C CXX)

option(CREATURE_BUILD_UWS_OTEL_GATE "Build the uWebSockets OTel/Mongo integration gate" OFF)
option(CREATURE_RUN_UWS_LIVE_GATE "Register the production uWebSockets black-box lifecycle gate" OFF)
set(CREATURE_UWS_LIVE_GATE_NETWORK_DEVICE "" CACHE STRING
    "Loopback interface name used by the production uWebSockets live gate (for example lo0 or lo)")

set(CMAKE_C_STANDARD 11)
set(CMAKE_CXX_STANDARD 20)

#Store warning flags to apply to our targets only(not dependencies)
set(CREATURE_SERVER_WARNING_FLAGS
    -Wshadow
    -Wall
    -Wextra
    -Wpedantic
)

add_custom_target(check-neutral-framework-boundary ALL
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_ROOT=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_SOURCE_DIR}/cmake/CheckNeutralFrameworkBoundary.cmake
    COMMENT "Checking the framework-neutral source boundary"
    VERBATIM
)

set(PACKAGE_AUTHOR "April White")

find_package(PkgConfig REQUIRED)
# Resolve the imported OpenSSL targets before dependency subprojects populate
# similarly named cache variables. The server links OpenSSL for audio-cache
# hashing even though the LAN uWebSockets transport itself is built without TLS.
find_package(OpenSSL REQUIRED)

set(CMAKE_POLICY_DEFAULT_CMP0042 NEW)

#Make our version available to the project
configure_file(src/server/Version.h.in Version.h)

#Log loudly
include(FetchContent)
set(FETCHCONTENT_QUIET OFF)

#Configure MongoDB drivers for static linking BEFORE fetching
set(BUILD_SHARED_LIBS OFF CACHE BOOL "Build static libraries" FORCE)
set(ENABLE_STATIC ON CACHE BOOL "Build static mongoc" FORCE)
set(ENABLE_SHARED OFF CACHE BOOL "Don't build shared mongoc" FORCE)
set(ENABLE_TESTS OFF CACHE BOOL "Don't build mongoc tests" FORCE)
set(ENABLE_EXAMPLES OFF CACHE BOOL "Don't build mongoc examples" FORCE)
set(ENABLE_AUTOMATIC_INIT_AND_CLEANUP OFF CACHE BOOL "Disable automatic init" FORCE)
set(ENABLE_UNINSTALL OFF CACHE BOOL "Don't generate uninstaller" FORCE)
set(ENABLE_SASL OFF CACHE STRING "Disable SASL (not needed and missing from macOS 26 SDK)" FORCE)
set(MONGOCXX_ENABLE_SHARED OFF CACHE BOOL "Don't build shared mongocxx" FORCE)
set(MONGOCXX_ENABLE_STATIC ON CACHE BOOL "Build static mongocxx" FORCE)
set(BSONCXX_POLY_USE_BOOST OFF CACHE BOOL "Don't use boost" FORCE)
set(BSONCXX_POLY_USE_MNMLSTC OFF CACHE BOOL "Don't use mnmlstc" FORCE)

#Fetch MongoDB C driver
FetchContent_Declare(
  mongo-c-driver
  GIT_REPOSITORY https://github.com/mongodb/mongo-c-driver.git
  GIT_TAG        1.30.4
  GIT_SHALLOW    TRUE
  # CMake 4.4 rejects a bogus try_compile flag in libmongoc; see the script
  PATCH_COMMAND  ${CMAKE_COMMAND} -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/PatchMongoCDriver.cmake
  EXCLUDE_FROM_ALL   # keep the driver's install() rules (headers, .a, cmake configs, .pc) out of our .deb
)

#Fetch MongoDB C++ driver
FetchContent_Declare(
  mongo-cxx-driver
  GIT_REPOSITORY https://github.com/mongodb/mongo-cxx-driver.git
  GIT_TAG        r3.11.0
  GIT_SHALLOW    TRUE
  EXCLUDE_FROM_ALL   # keep the driver's install() rules out of our .deb
)

#Build both drivers
FetchContent_MakeAvailable(mongo-c-driver)
FetchContent_MakeAvailable(mongo-cxx-driver)

#Create aliases that match the existing code
if(TARGET mongocxx_static)
  add_library(mongocxx::mongocxx ALIAS mongocxx_static)
endif()

if(TARGET bsoncxx_static)
  add_library(bsoncxx::bsoncxx ALIAS bsoncxx_static)
endif()

#This project uses threads
set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)

if(TRUE) # uWebSockets is the only HTTP/WebSocket transport
    FetchContent_Declare(
        uwebsockets
        GIT_REPOSITORY https://github.com/uNetworking/uWebSockets.git
        GIT_TAG v20.79.0
        GIT_SHALLOW TRUE
        GIT_SUBMODULES uSockets
        GIT_SUBMODULES_RECURSE FALSE
    )
    FetchContent_MakeAvailable(uwebsockets)

    file(
        GLOB USOCKETS_SOURCES CONFIGURE_DEPENDS
        "${uwebsockets_SOURCE_DIR}/uSockets/src/*.c"
        "${uwebsockets_SOURCE_DIR}/uSockets/src/eventing/*.c"
        "${uwebsockets_SOURCE_DIR}/uSockets/src/crypto/*.c"
        "${uwebsockets_SOURCE_DIR}/uSockets/src/io_uring/*.c"
    )
    add_library(uSockets STATIC ${USOCKETS_SOURCES})
    target_include_directories(uSockets SYSTEM PUBLIC "${uwebsockets_SOURCE_DIR}/uSockets/src")
    target_compile_definitions(uSockets PRIVATE LIBUS_NO_SSL)

    add_library(creature_uwebsockets INTERFACE)
    target_include_directories(creature_uwebsockets SYSTEM INTERFACE "${uwebsockets_SOURCE_DIR}/src")
    target_compile_definitions(creature_uwebsockets INTERFACE UWS_NO_ZLIB)
    target_link_libraries(creature_uwebsockets INTERFACE uSockets Threads::Threads)
endif()

#Why are UUIDs so hard in 2025 ?
if(NOT ${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
    pkg_search_module(UUID REQUIRED uuid)
endif()

#Force O3 optimization for Release builds
if(CMAKE_BUILD_TYPE STREQUAL "Release")
    if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" OR CMAKE_CXX_COMPILER_ID MATCHES "GNU")
        set(CMAKE_CXX_FLAGS_RELEASE "-O3 -DNDEBUG")
        set(CMAKE_C_FLAGS_RELEASE "-O3 -DNDEBUG")
    endif()
endif()

#fmt
message(STATUS "fmt")
FetchContent_Declare(
        fmt
        GIT_REPOSITORY https://github.com/fmtlib/fmt
        GIT_TAG 12.1.0
)
FetchContent_MakeAvailable(fmt)
set(FMT_HEADER_ONLY ON)
set(FMT_LOCALE ON)

#spdlog
FetchContent_Declare(
        spdlog
        GIT_REPOSITORY https://github.com/gabime/spdlog
        GIT_TAG v1.16.0
)
FetchContent_MakeAvailable(spdlog)

#argparse
FetchContent_Declare(
        argparse
        GIT_REPOSITORY https://github.com/p-ranav/argparse.git
)
FetchContent_MakeAvailable(argparse)

#creature-common — the mDNS library the controller and audio router already
#share (issue #255). Declared AFTER fmt so it uses ours instead of fetching a
#second copy. Its own tests only build when it's the top-level project, so
#nothing lands in our suite.
FetchContent_Declare(
        creature_common
        GIT_REPOSITORY https://github.com/opsnlops/creature-common.git
        GIT_TAG        v0.4.4
        EXCLUDE_FROM_ALL   # keep its install() rules out of our .deb, same as Opus
)
FetchContent_MakeAvailable(creature_common)

#nlohmann_json is provided by OpenTelemetry's FetchContent below.
#Configure it before OTel fetches it.
set(JSON_BuildTests OFF CACHE BOOL "" FORCE)

#uvgRTP
FetchContent_Declare(
  uvgrtp
  GIT_REPOSITORY https://github.com/ultravideo/uvgRTP.git
  GIT_TAG        v3.1.6
  EXCLUDE_FROM_ALL   # keep uvgRTP's install() rules out of our .deb (issue: opus/uvgrtp headers collided with creature-controller)
)
FetchContent_MakeAvailable(uvgrtp)

#Opus
#Force Opus' own CMake options *before* the project is configured
set(OPUS_BUILD_SHARED_LIBRARY OFF CACHE BOOL "" FORCE)
set(OPUS_BUILD_STATIC         ON  CACHE BOOL "" FORCE)
set(OPUS_BUILD_PROGRAMS       OFF CACHE BOOL "" FORCE)   # cli tools
set(OPUS_BUILD_TESTING        OFF CACHE BOOL "" FORCE)

# Opus treats the parent project's BUILD_TESTING=ON as a request for its own
# self-tests even when OPUS_BUILD_TESTING is explicitly disabled. Shadow the
# cache value only while adding Opus, then reveal it again for later setup.
set(BUILD_TESTING OFF)
FetchContent_Declare(
        opus
        GIT_REPOSITORY  https://github.com/xiph/opus.git
        GIT_TAG         v1.5.2
        EXCLUDE_FROM_ALL   # keep Opus' install() rules (headers, .a, cmake configs, .pc) out of our .deb
)
FetchContent_MakeAvailable(opus)
unset(BUILD_TESTING)
#Optimise Opus even when the rest of the build is Debug
target_compile_options(opus PRIVATE
        $<$<CONFIG:Debug>:-O3>
)

# Ogg — container for the shareable Opus downloads (docs/shareable-sounds-plan.md).
# Only the container; the encoder is core libopus above. (libopusenc was ruled out:
# upstream is autotools-only, so it can't ride FetchContent like everything else.)
set(INSTALL_DOCS OFF CACHE BOOL "" FORCE)
set(INSTALL_PKG_CONFIG_MODULE OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
        ogg
        GIT_REPOSITORY  https://github.com/xiph/ogg.git
        GIT_TAG         v1.3.6
        EXCLUDE_FROM_ALL   # keep Ogg's install() rules out of our .deb, same as Opus
)
FetchContent_MakeAvailable(ogg)

# miniaudio is used only as an in-process WAV/MP3/FLAC decoder. Device I/O,
# engine, and resource-manager code are disabled; ALSA/CoreAudio ownership
# remains in the explicit native backends below.
# WebSocket CLIENT. uWebSockets is server-only — its ClientApp.h is an
# unimplemented stub (empty connect(), commented-out constructor, never
# included), so it cannot talk to ElevenLabs. The controller already uses
# IXWebSocket for its own server connection, so this keeps one WebSocket client
# across both repos (issue #248).
#
# Unlike the controller's plain ws:// LAN link, ElevenLabs is wss:// only, so
# TLS is on and pointed at the OpenSSL we already resolve above.
set(USE_TLS ON CACHE BOOL "" FORCE)
set(USE_OPEN_SSL ON CACHE BOOL "" FORCE)
set(IXWEBSOCKET_INSTALL OFF CACHE BOOL "" FORCE)
FetchContent_Declare(
        ixwebsocket
        GIT_REPOSITORY https://github.com/machinezone/IXWebSocket.git
        GIT_TAG v11.4.6
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL   # keep its install() rules (headers, .a, cmake config) out of our .deb
)
FetchContent_MakeAvailable(ixwebsocket)
# Third-party warnings are not ours to fix, and this project builds with
# -Wall -Wextra -Wpedantic -Wshadow as errors to pay attention to.
if(TARGET ixwebsocket)
    target_compile_options(ixwebsocket PRIVATE -w)
endif()

FetchContent_Declare(
        miniaudio
        GIT_REPOSITORY https://github.com/mackron/miniaudio.git
        GIT_TAG 0.11.25
        GIT_SHALLOW TRUE
        SOURCE_SUBDIR cmake-unused
        EXCLUDE_FROM_ALL
)
FetchContent_MakeAvailable(miniaudio)
set(MINIAUDIO_IMPLEMENTATION_SOURCE "${miniaudio_SOURCE_DIR}/miniaudio.c")
set_source_files_properties(${MINIAUDIO_IMPLEMENTATION_SOURCE} PROPERTIES
        COMPILE_DEFINITIONS "MA_NO_DEVICE_IO;MA_NO_ENGINE;MA_NO_RESOURCE_MANAGER"
        COMPILE_OPTIONS "-w"
)

#Google Test
FetchContent_Declare(
        googletest
        URL https://github.com/google/googletest/archive/refs/tags/v1.14.0.zip
)
FetchContent_MakeAvailable(googletest)

#whisper.cpp - fast speech recognition for lip sync
set(WHISPER_BUILD_TESTS OFF CACHE BOOL "Disable whisper tests" FORCE)
set(WHISPER_BUILD_EXAMPLES OFF CACHE BOOL "Disable whisper examples" FORCE)
set(WHISPER_BUILD_SERVER OFF CACHE BOOL "Disable whisper server" FORCE)
set(WHISPER_NO_METAL ON CACHE BOOL "Disable Metal (Linux server)" FORCE)
set(GGML_METAL OFF CACHE BOOL "Disable Metal backend" FORCE)
set(GGML_CUDA OFF CACHE BOOL "Disable CUDA backend" FORCE)
set(GGML_VULKAN OFF CACHE BOOL "Disable Vulkan backend" FORCE)

FetchContent_Declare(
        whisper
        GIT_REPOSITORY https://github.com/ggerganov/whisper.cpp.git
        GIT_TAG v1.7.5
        GIT_SHALLOW TRUE
        EXCLUDE_FROM_ALL   # keep whisper.cpp + ggml install() rules (headers, .a) out of our .deb
)
FetchContent_MakeAvailable(whisper)

#Data files for lip sync : whisper model + CMU dictionary
#These are downloaded at configure time and installed into the DEB package
set(CREATURE_DATA_DIR "${CMAKE_BINARY_DIR}/data")
file(MAKE_DIRECTORY ${CREATURE_DATA_DIR})

#whisper model(base.en, ~150MB) - English - only, fast on CPU with AVX2
#EXPECTED_HASH verifies the file on every configure: a matching file on disk
#skips the download, a truncated one is re-fetched, and a bad transfer is a
#fatal configure error. Without it, a partial download once shipped inside the
#arm64 .deb because the Docker layer cache froze the truncated file.
set(WHISPER_MODEL_FILE "${CREATURE_DATA_DIR}/ggml-base.en.bin")
message(STATUS "Verifying whisper base.en model (downloads ~150MB if missing)...")
file(DOWNLOAD
    "https://huggingface.co/ggerganov/whisper.cpp/resolve/main/ggml-base.en.bin"
    ${WHISPER_MODEL_FILE}
    SHOW_PROGRESS
    EXPECTED_HASH SHA256=a03779c86df3323075f5e796cb2ce5029f00ec8869eee3fdfb897afe36c6d002
)

#CMU Pronouncing Dictionary(~4MB, ~134k words with ARPAbet phonemes)
set(CMU_DICT_FILE "${CREATURE_DATA_DIR}/cmudict.dict")
if(NOT EXISTS ${CMU_DICT_FILE})
    message(STATUS "Downloading CMU Pronouncing Dictionary...")
    file(DOWNLOAD
        "https://raw.githubusercontent.com/cmusphinx/cmudict/master/cmudict.dict"
        ${CMU_DICT_FILE}
        SHOW_PROGRESS
        STATUS CMU_DL_STATUS
    )
    list(GET CMU_DL_STATUS 0 CMU_DL_CODE)
    if(NOT CMU_DL_CODE EQUAL 0)
        message(WARNING "Failed to download CMU dictionary: ${CMU_DL_STATUS}")
    else()
        message(STATUS "CMU dictionary downloaded to ${CMU_DICT_FILE}")
    endif()
else()
    message(STATUS "CMU dictionary already present: ${CMU_DICT_FILE}")
endif()

#Install data files for packaging(DEB)
#
# Deliberately ABSOLUTE, and it must stay that way: the binary hardcodes this
# same path in DEFAULT_WHISPER_MODEL_PATH and DEFAULT_CMU_DICT_PATH
# (src/server/config.h). A relative destination would follow the packaging
# prefix and could silently drift away from what the server looks for.
set(CREATURE_INSTALL_DATA_DIR "/usr/share/creature-server/data")
install(FILES ${WHISPER_MODEL_FILE}
        DESTINATION ${CREATURE_INSTALL_DATA_DIR}
        COMPONENT creature-server
)
install(FILES ${CMU_DICT_FILE}
        DESTINATION ${CREATURE_INSTALL_DATA_DIR}
        COMPONENT creature-server
)

#Now configure OpenTelemetry with very specific settings
set(BUILD_TESTING OFF CACHE BOOL "Disable testing" FORCE)
set(WITH_EXAMPLES OFF CACHE BOOL "Disable examples" FORCE)
set(WITH_BENCHMARK OFF CACHE BOOL "Disable benchmarks" FORCE)
set(WITH_FUNC_TESTS OFF CACHE BOOL "Disable functional tests" FORCE)
set(OPENTELEMETRY_INSTALL OFF CACHE BOOL "Disable install" FORCE)
set(WITH_GTEST OFF CACHE BOOL "Disable gtest in OpenTelemetry" FORCE)

#Use ABI version 2 for span links support(AddLink / AddLinks)
set(WITH_ABI_VERSION_1 OFF CACHE BOOL "Disable ABI version 1" FORCE)
set(WITH_ABI_VERSION_2 ON CACHE BOOL "Enable ABI version 2" FORCE)

#Enable what we need for traces AND metrics
set(WITH_OTLP_HTTP ON CACHE BOOL "Enable OTLP HTTP exporter" FORCE)
set(WITH_OTLP_GRPC OFF CACHE BOOL "Disable OTLP gRPC exporter" FORCE)

#Enable metrics support
set(WITH_METRICS_API ON CACHE BOOL "Enable metrics API" FORCE)
set(WITH_METRICS_SDK ON CACHE BOOL "Enable metrics SDK" FORCE)
set(WITH_OTLP_HTTP_METRIC_EXPORT ON CACHE BOOL "Enable OTLP HTTP metric exporter" FORCE)

#Disable everything else to avoid dependencies
set(WITH_ZIPKIN OFF CACHE BOOL "Disable Zipkin" FORCE)
set(WITH_JAEGER OFF CACHE BOOL "Disable Jaeger" FORCE)
set(WITH_PROMETHEUS OFF CACHE BOOL "Disable Prometheus" FORCE)
set(WITH_METRICS_PREVIEW OFF CACHE BOOL "Disable metrics preview" FORCE)
set(WITH_LOGS_PREVIEW OFF CACHE BOOL "Disable logs preview" FORCE)

#OpenTelemetry
FetchContent_Declare(
        opentelemetry-cpp
        GIT_REPOSITORY https://github.com/open-telemetry/opentelemetry-cpp.git
        GIT_TAG v1.26.0
        GIT_SHALLOW TRUE
        GIT_SUBMODULES ""  # Skip submodules - we provide nlohmann_json ourselves
)

#After FetchContent_Declare but before FetchContent_MakeAvailable
set(OPENTELEMETRY_BUILD_SHARED_LIBS OFF CACHE BOOL "Build OpenTelemetry as static" FORCE)

FetchContent_MakeAvailable(opentelemetry-cpp)

#... and our own libraries
add_subdirectory(lib/e131_service)

#Umbrella target for the Docker build to pre - compile every heavy FetchContent
#library before src / is COPYed into the image.The Dockerfile runs
# `ninja deps_only` in a stable layer(only invalidated when CMakeLists.txt /
#cmake / / lib / / externals / change), then copies src / +tests / and runs the
#final `ninja` — which finds all the dep.o files already on disk and only
#rebuilds the project's own sources. Cuts typical PR build time from ~15 min
#to ~2 min.See issue #13.
#
#Target names verified against `ninja - t targets all` in an existing build.
#Header - only libraries(nlohmann_json, argparse) are excluded — nothing to
#pre - compile.mongoc_static / bson_static are dependencies of mongocxx_static
#but listed explicitly for clarity in build logs.
add_custom_target(deps_only DEPENDS
        mongocxx_static
        mongoc_static
        bsoncxx_static
        bson_static
        fmt
        spdlog
        opus
        uvgrtp
        whisper
        ggml
        opentelemetry_trace
        opentelemetry_metrics
        opentelemetry_logs
        opentelemetry_resources
        opentelemetry_common
        opentelemetry_http_client_curl
        opentelemetry_exporter_otlp_http
        opentelemetry_exporter_otlp_http_metric
        gtest_main
        gmock_main
)
if(TARGET uSockets)
    add_dependencies(deps_only uSockets)
endif()

#Set up a base64 encoder / decoder
set(LIBBASE64_DIR "${CMAKE_SOURCE_DIR}/lib/base64")

#Set up a concurrent queue
set(MOODYCAMEL_DIR "${CMAKE_SOURCE_DIR}/lib/concurrentqueue")


# Native low-latency audio output. RTP mode does not initialize these devices,
# but local/travel builds use the same ALSA/CoreAudio shape as the controller.
set(AUDIO_PLATFORM_SOURCE)
set(AUDIO_PLATFORM_LIBRARIES)
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    find_package(ALSA REQUIRED)
    set(AUDIO_PLATFORM_SOURCE src/server/audio/AlsaAudioOutput.cpp)
    list(APPEND AUDIO_PLATFORM_LIBRARIES ${ALSA_LIBRARIES})
elseif(APPLE)
    find_library(AUDIOUNIT_FRAMEWORK AudioUnit REQUIRED)
    find_library(COREAUDIO_FRAMEWORK CoreAudio REQUIRED)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    set(AUDIO_PLATFORM_SOURCE src/server/audio/CoreAudioOutput.cpp)
    list(APPEND AUDIO_PLATFORM_LIBRARIES
            ${AUDIOUNIT_FRAMEWORK}
            ${COREAUDIO_FRAMEWORK}
            ${COREFOUNDATION_FRAMEWORK}
    )
else()
    message(FATAL_ERROR "Native audio output is only implemented for Linux and macOS")
endif()

#libcurl for HTTP client(ElevenLabs REST API)
find_package(CURL REQUIRED)

#libmp3lame for the shareable-MP3 rendition endpoint (issue #57). LAME has no
#first-class CMake build, so — unlike libopus/libogg which ride FetchContent —
#it's linked as a system library (apt in the Docker
#images; see Dockerfile). CPACK_DEBIAN_PACKAGE_SHLIBDEPS then auto-adds the
#libmp3lame0 runtime Depends to the .deb.
pkg_check_modules(MP3LAME lame)                 # gives MP3LAME_LIBRARIES if lame.pc exists
# pkg-config returns a *bare* library name in MP3LAME_LIBRARIES plus a separate -L dir we
# never apply to the targets, so the link line ends up with an unfindable "-lmp3lame".
# MP3LAME_LINK_LIBRARIES is the absolute-path variant — always prefer it.
if(MP3LAME_LINK_LIBRARIES)
    set(MP3LAME_LIBRARIES ${MP3LAME_LINK_LIBRARIES})
endif()
if(NOT MP3LAME_LIBRARIES)
    find_library(MP3LAME_LIBRARIES NAMES mp3lame)
endif()
if(NOT MP3LAME_LIBRARIES)
    message(FATAL_ERROR "libmp3lame not found — install libmp3lame-dev (Debian) or lame (Homebrew)")
endif()
# Resolve the parent include dir ourselves so <lame/lame.h> works regardless of
# whether lame.pc points -I at include/ (Debian) or include/lame/ (Homebrew).
# Its own variable: pkg_check_modules already set MP3LAME_INCLUDE_DIRS, and
# find_path skips the search when its result variable is already set.
find_path(MP3LAME_PARENT_INCLUDE_DIR lame/lame.h HINTS ${MP3LAME_INCLUDEDIR})
if(NOT MP3LAME_PARENT_INCLUDE_DIR)
    message(FATAL_ERROR "lame/lame.h not found — install libmp3lame-dev (Debian) or lame (Homebrew)")
endif()
message(STATUS "Using libmp3lame: ${MP3LAME_LIBRARIES}")

#Our source files. CONFIGURE_DEPENDS so adding a new .cpp in an existing
#dir doesn't require editing this file (which would bust the Docker dep cache
#per issue #18). Adding a brand-new src/server/X/ dir still needs a glob line.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS
    "${CMAKE_SOURCE_DIR}/docs/transport-route-manifest.json"
    "${CMAKE_SOURCE_DIR}/cmake/EmbedRouteManifest.cmake")
# Embedded as a byte array rather than a string literal: the documented
# manifest exceeds the literal length the standard guarantees.
execute_process(
        COMMAND ${CMAKE_COMMAND}
            -DINPUT=${CMAKE_SOURCE_DIR}/docs/transport-route-manifest.json
            -DOUTPUT=${CMAKE_BINARY_DIR}/TransportRouteManifest.h
            -P ${CMAKE_SOURCE_DIR}/cmake/EmbedRouteManifest.cmake
        RESULT_VARIABLE EMBED_MANIFEST_RESULT
)
if(NOT EMBED_MANIFEST_RESULT EQUAL 0)
    message(FATAL_ERROR "Embedding the route manifest failed")
endif()
file(GLOB serverFiles CONFIGURE_DEPENDS
        src/util/*
        src/exception/*
        src/server/*
        src/server/animation/*
        src/server/audio/*
        src/server/config/*
        src/server/creature/*
        src/server/fixture/*
        src/server/eventloop/*
        src/server/eventloop/events/*
        src/server/jobs/*
        src/server/gpio/*
        src/server/logging/*
        src/server/metrics/*
        src/server/playlist/*
        src/server/music/*
        src/server/script/*
        src/server/stage/*
        src/server/storage/*
        src/server/storyboard/*
        src/server/network/*
        src/server/transport/*
        src/server/voice/*
        src/server/watchdog/*
        src/model/*
)
list(REMOVE_ITEM serverFiles
        "${CMAKE_SOURCE_DIR}/src/server/audio/AlsaAudioOutput.cpp"
        "${CMAKE_SOURCE_DIR}/src/server/audio/CoreAudioOutput.cpp"
)
list(APPEND serverFiles ${AUDIO_PLATFORM_SOURCE})

if(CREATURE_BUILD_UWS_OTEL_GATE)
    add_subdirectory(spikes/uwebsockets-transport uwebsockets-otel-gate)
endif()

file(GLOB clientFiles
        src/client/*
        src/exception/*
        src/util/*
)

file(GLOB logReaderFiles
        src/client/*.h
        src/exception/*
        src/log-monitor/*
)

# Set up our includes
include_directories(
        src/
        util/
        ${UUID_INCLUDE_DIRS}
        ${argparse_SOURCE_DIR}/include
        ${MP3LAME_PARENT_INCLUDE_DIR}
        ${miniaudio_SOURCE_DIR}
        ${MOODYCAMEL_DIR}
        ${LIBBASE64_DIR}/include
        PRIVATE ${CMAKE_BINARY_DIR}
)

# Skip the executable + test target definitions when src/ + tests/ aren't
# present. Lets the Dockerfile do a Phase 1 cmake configure with empty src/
# (only cmake/ + lib/ + CMakeLists.txt COPYed)
# to pre-build the deps_only umbrella target in a cacheable layer. Phase 2
# COPYs src/ + tests/ and re-runs cmake — these blocks then activate and
# the real build happens against already-compiled deps. See issue #13.
if (EXISTS ${CMAKE_SOURCE_DIR}/src/server/main.cpp)

add_executable(creature-server
        ${serverFiles}
        ${MINIAUDIO_IMPLEMENTATION_SOURCE}
        src/server/watchdog/Watchdog.cpp
        src/server/watchdog/Watchdog.h

        src/model/LogLevel.h
        src/model/LogItem.h
        src/model/LogItem.cpp

        src/model/AnimationMetadata.cpp
        src/model/AnimationMetadata.h
        src/model/Animation.cpp
        src/model/Animation.h
        src/model/CacheInvalidation.h
        src/model/CacheInvalidation.cpp
        src/model/Creature.h
        src/model/Creature.cpp
        src/model/DmxFixture.h
        src/model/DmxFixture.cpp
        src/server/fixture/FixtureBindingDispatcher.h
        src/server/fixture/FixtureBindingDispatcher.cpp
        src/server/fixture/FixturePatternRunner.h
        src/server/fixture/FixturePatternRunner.cpp
        src/server/fixture/FixturePatternTickEvent.h
        src/server/fixture/FixturePatternTickEvent.cpp
        src/model/Input.h
        src/model/Input.cpp
        src/model/LogLevel.h
        src/model/LogItem.h
        src/model/Notice.h
        src/model/Notice.cpp
        src/model/Playlist.h
        src/model/Playlist.cpp
        src/model/PlaylistItem.h
        src/model/PlaylistItem.cpp
        src/model/PlaylistStatus.h
        src/model/PlaylistStatus.cpp
        src/model/StreamFrame.cpp
        src/model/StreamFrame.h
        src/model/Sound.h
        src/model/Sound.cpp
        src/api/AnimationRequests.h
        src/api/JobResponses.h
        src/api/SoundRequests.h
        src/api/SoundResponses.h
        src/api/StreamingAdHocContracts.h
        src/model/SortBy.h
        src/model/Track.cpp
        src/model/Track.h
        src/model/VirtualStatusLights.cpp
        src/model/VirtualStatusLights.h

        src/util/loggingUtils.cpp
        src/util/loggingUtils.h
        src/util/Result.cpp
        src/util/Result.h
        src/util/ThreadPriority.cpp
        src/util/ThreadPriority.h
        src/util/uuidUtils.cpp
        src/util/uuidUtils.h
        src/util/UuidValidation.h
        src/util/websocketUtils.h
        src/util/websocketUtils.cpp

        src/server/ws/dto/websocket/MessageTypes.h
        src/server/ws/dto/websocket/MessageTypes.cpp

        src/server/ws/messaging/IMessageHandler.h
        src/server/ws/messaging/NoticeMessageHandler.cpp
        src/server/ws/messaging/NoticeMessageHandler.h
        src/server/ws/messaging/MessageProcessor.h
        src/server/ws/messaging/MessageProcessor.cpp
        src/server/ws/messaging/StreamFrameHandler.h
        src/server/ws/messaging/StreamFrameHandler.cpp

        src/server/ws/service/AnimationService.h
        src/server/ws/service/AnimationService.cpp
        src/server/ws/service/CreatureService.h
        src/server/ws/service/CreatureService.cpp
        src/server/ws/service/DialogPreviewService.h
        src/server/ws/service/DialogPreviewService.cpp
        src/server/ws/service/DialogMusicService.h
        src/server/ws/service/DialogMusicService.cpp
        src/server/ws/service/MusicService.cpp
        src/server/ws/service/SoundRenditionService.h
        src/server/ws/service/SoundRenditionService.cpp
        src/server/ws/service/DmxFixtureService.h
        src/server/ws/service/DmxFixtureService.cpp
        src/server/ws/service/DmxFixtureReadService.cpp
        src/server/ws/service/MetricsService.h
        src/server/ws/service/MetricsService.cpp
        src/server/ws/service/PlaylistService.h
        src/server/ws/service/PlaylistService.cpp
        src/server/ws/service/SoundService.h
        src/server/ws/service/SoundService.cpp
        src/server/ws/service/VoiceService.h
        src/server/ws/service/VoiceService.cpp

        src/server/ws/messaging/SensorReportHandler.h
        src/server/ws/messaging/SensorReportHandler.cpp

        src/server/ws/messaging/DynamixelSensorReportHandler.h
        src/server/ws/messaging/DynamixelSensorReportHandler.cpp
        src/server/ws/messaging/HostSensorReportHandler.h
        src/server/ws/messaging/HostSensorReportHandler.cpp

        src/server/sensors/SensorDataCache.h
        src/server/sensors/SensorDataCache.cpp
        src/server/sensors/SensorReport.h
        src/server/sensors/SensorReport.cpp
        src/util/ObservabilityManager.h
        src/util/ObservabilityManager.cpp
        src/util/JsonParser.h
        src/util/JsonParser.cpp
        src/server/rtp/AudioStreamBuffer.cpp
        src/server/rtp/AudioStreamBuffer.h
        src/server/rtp/AudioChunk.h
        src/server/rtp/AudioLoadExecutor.cpp
        src/server/rtp/AudioLoadExecutor.h
        src/server/rtp/opus/OpusEncoderWrapper.cpp
        src/server/rtp/opus/OpusEncoderWrapper.h
        src/server/rtp/MultiOpusRtpServer.cpp
        src/server/rtp/MultiOpusRtpServer.h
        src/server/rtp/RtcpSender.cpp
        src/server/rtp/RtcpSender.h
        src/server/rtp/RtpClockMapping.cpp
        src/server/rtp/RtpClockMapping.h
)

add_dependencies(creature-server check-neutral-framework-boundary)
if(ALSA_FOUND)
    target_compile_definitions(creature-server PRIVATE CREATURE_HAS_ALSA=1)
endif()

# Apply strict warning flags to our main executable only
target_compile_options(creature-server PRIVATE ${CREATURE_SERVER_WARNING_FLAGS})

# System libraries needed for MongoDB static linking
if(NOT ${CMAKE_SYSTEM_NAME} MATCHES "Darwin")
    set(MONGO_SYSTEM_LIBS resolv)
else()
    set(MONGO_SYSTEM_LIBS resolv)
endif()

target_link_libraries(creature-server
        PRIVATE ${UUID_LIBRARIES}
        spdlog::spdlog $<$<BOOL:${MINGW}>:ws2_32>
        fmt::fmt
        nlohmann_json::nlohmann_json
        mongocxx::mongocxx
        bsoncxx::bsoncxx
        # OpenTelemetry libraries for traces
        opentelemetry_trace
        opentelemetry_exporter_otlp_http
        opentelemetry_resources
        opentelemetry_common
        opentelemetry_http_client_curl  # Needed for HTTP exporter
        opentelemetry_metrics
        opentelemetry_exporter_otlp_http_metric
        argparse
        e131_service
        creature::mdns
        creature::rtp
        creature::thread
        creature::timesync
        Threads::Threads
        uvgrtp
        opus
        ogg
        ${MP3LAME_LIBRARIES}
        whisper
        ixwebsocket
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        ${MONGO_SYSTEM_LIBS}
        ${AUDIO_PLATFORM_LIBRARIES}
)
if(TRUE)
    target_link_libraries(creature-server PRIVATE creature_uwebsockets)
endif()

# usr/bin, RELATIVE to the packaging prefix (which is "/" — see Package.cmake).
#
# These were absolute "/bin" and "/lib", which CMake honours as-is and so
# bypassed the "/usr" prefix entirely: the package shipped the binary to
# /bin/creature-server while the systemd units call /usr/bin/creature-server.
# That only ever worked because /bin is a symlink to /usr/bin on a usr-merged
# system, and shipping to the aliased path is what post-merge Debian asks
# packages not to do (issue #237).
install(TARGETS creature-server
        COMPONENT creature-server
        RUNTIME DESTINATION "usr/bin"
        LIBRARY DESTINATION "usr/lib"
        DESTINATION "usr/bin"
)

#
# The manual page.
#
# Debian Policy 12.1 is blunt about this: "If no manual page is available,
# this is considered as a bug." The fleet packaging policy goes further and
# wants the page to cover every command line option AND how to configure the
# program on the filesystem.
#
# So it is built in two halves:
#
#   - The OPTIONS half is GENERATED from --help by help2man, which means it
#     cannot drift from the binary. There are 36 options; a hand-maintained
#     list would be wrong within a release or two.
#   - The filesystem half (SERVICE, CONFIGURATION, FILES, EXAMPLES) is
#     hand-written in docs/man/creature-server.8.h2m and spliced in with
#     --include, because --help knows nothing about /etc or systemd.
#
# Linux only. The page ships inside the .deb, and generating it means RUNNING
# the binary we just built, so it belongs on the platform we package for. A
# macOS dev build skips it entirely and is unaffected.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")

    # REQUIRED: if we are building on Linux we are building something that will
    # be packaged, and a package without a manual page is the bug Policy
    # describes. Better to fail configure than to ship one silently.
    find_program(HELP2MAN_EXECUTABLE help2man REQUIRED)

    set(manPageInclude "${CMAKE_CURRENT_SOURCE_DIR}/docs/man/creature-server.8.h2m")
    set(manPage "${CMAKE_CURRENT_BINARY_DIR}/creature-server.8")
    set(manPageGz "${CMAKE_CURRENT_BINARY_DIR}/creature-server.8.gz")

    add_custom_command(
            OUTPUT ${manPageGz}

            # help2man works by RUNNING the binary, so this build machine's
            # environment leaks straight into a file we then ship.
            # --voice-api-key and --honeycomb-api-key print their current value
            # as the default, so a builder with those exported would bake a
            # live secret into the package. MONGO_URI would pin one host's
            # database into it. Scrub all three.
            #
            # LOG_LEVEL and WEBSOCKET_LOG_LEVEL are scrubbed for two reasons:
            # they would print as --log-level's documented default, and a
            # builder with LOG_LEVEL=trace exported would have the parser's own
            # trace output land in the page, since --help is just stdout
            # (issue #278).
            COMMAND ${CMAKE_COMMAND} -E env
                        --unset=VOICE_API_KEY
                        --unset=HONEYCOMB_API_KEY
                        --unset=MONGO_URI
                        --unset=LOG_LEVEL
                        --unset=WEBSOCKET_LOG_LEVEL
                    ${HELP2MAN_EXECUTABLE}
                        --section=8
                        --no-info
                        --name "the server that runs April's Creature Workshop"
                        --version-string=${PROJECT_VERSION}
                        --include=${manPageInclude}
                        --output=${manPage}
                        $<TARGET_FILE:creature-server>

            # argparse heads its option list "Optional arguments:", and
            # help2man files any line ending in a colon as a .SS subsection --
            # so without this the options land as a subsection of DESCRIPTION
            # and the page has no OPTIONS section at all. Promote it.
            #
            # If argparse ever changes that wording this rewrite stops
            # matching, which is why the package gate in
            # tests/transport/debian_package_smoke_test.py asserts .SH OPTIONS
            # is present: the build fails loudly rather than shipping a page
            # whose options are buried.
            COMMAND sed -i -E "s/^\\.SS \"?Optional arguments:?\"?$/.SH OPTIONS/" ${manPage}

            # Policy 12.1 requires gzip -9. The -n keeps the timestamp out for
            # reproducibility, and -k keeps the uncompressed page around so the
            # test can read it without unpacking anything.
            COMMAND gzip -9 -n -k -f ${manPage}

            DEPENDS creature-server ${manPageInclude}
            COMMENT "Generating creature-server.8 from --help with help2man"
            VERBATIM)

    add_custom_target(creature-server-manpage ALL DEPENDS ${manPageGz})

    install(FILES ${manPageGz}
            DESTINATION usr/share/man/man8
            COMPONENT creature-server)

endif()

endif() # EXISTS src/server/main.cpp

#
# Set up testing
#

enable_testing()

add_test(
    NAME neutral-framework-boundary
    COMMAND ${CMAKE_COMMAND}
        -DSOURCE_ROOT=${CMAKE_SOURCE_DIR}
        -P ${CMAKE_SOURCE_DIR}/cmake/CheckNeutralFrameworkBoundary.cmake
)

# The live transport contract targets an explicitly selected disposable server
# and is therefore not run implicitly by CTest. Its protocol harness still has
# always-safe self-tests so framing bugs in the oracle itself are caught.
find_package(Python3 COMPONENTS Interpreter QUIET)
if(Python3_Interpreter_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/scripts/transport-route-manifest.py)
    add_custom_target(check-transport-route-manifest ALL
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/transport-route-manifest.py
            --source-root ${CMAKE_SOURCE_DIR}
            --check
        COMMENT "Checking the frozen transport route manifest"
        VERBATIM
    )
    if(TARGET creature-server)
        add_dependencies(creature-server check-transport-route-manifest)
    endif()
    add_test(
        NAME transport-route-manifest
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/scripts/transport-route-manifest.py
            --source-root ${CMAKE_SOURCE_DIR}
            --check
    )
endif()
if(Python3_Interpreter_FOUND AND EXISTS ${CMAKE_SOURCE_DIR}/tests/transport/transport_contract_test.py)
    add_test(
        NAME transport-contract-harness
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/transport/transport_contract_test.py
            --self-test
    )
endif()

# The log level resolves config file < environment < command line, and that
# layering lives in CommandLine::parseCommandLine -- which reads argv, reads the
# environment, reads a file and calls std::exit. None of it is reachable from
# the gtest binary, and a unit test that recomposed the same expression by hand
# would keep passing while the production line drifted. So this one drives the
# real binary (issue #278).
#
# Unlike the live gates below it needs no server and no network: it runs
# creature-server with a network device that cannot exist, which makes it exit
# inside the parser, after the level has been resolved and logged but before it
# reaches MongoDB or audio. Each invocation is a fraction of a second.
if(Python3_Interpreter_FOUND
        AND TARGET creature-server
        AND EXISTS ${CMAKE_SOURCE_DIR}/tests/transport/log_level_precedence_test.py)
    add_test(
        NAME log-level-precedence
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/transport/log_level_precedence_test.py
            --server $<TARGET_FILE:creature-server>
    )
endif()
if(CREATURE_RUN_UWS_LIVE_GATE)
    if(NOT Python3_Interpreter_FOUND)
        message(FATAL_ERROR "CREATURE_RUN_UWS_LIVE_GATE requires Python 3")
    endif()
    if(CREATURE_UWS_LIVE_GATE_NETWORK_DEVICE STREQUAL "")
        message(FATAL_ERROR
            "Set CREATURE_UWS_LIVE_GATE_NETWORK_DEVICE to the loopback interface name (lo0 on macOS, lo on Linux)")
    endif()
    add_test(
        NAME uwebsockets-production-live-gate
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/transport/uwebsockets_production_gate_test.py
            --server $<TARGET_FILE:creature-server>
            --network-device ${CREATURE_UWS_LIVE_GATE_NETWORK_DEVICE}
    )
    set_tests_properties(uwebsockets-production-live-gate PROPERTIES
        TIMEOUT 30
        LABELS "transport;uwebsockets;live"
        RUN_SERIAL TRUE
    )
    add_test(
        NAME uwebsockets-file-stream-live-gate
        COMMAND ${Python3_EXECUTABLE}
            ${CMAKE_SOURCE_DIR}/tests/transport/uwebsockets_file_stream_gate_test.py
            --server $<TARGET_FILE:creature-server>
            --network-device ${CREATURE_UWS_LIVE_GATE_NETWORK_DEVICE}
    )
    set_tests_properties(uwebsockets-file-stream-live-gate PROPERTIES
        TIMEOUT 60
        LABELS "transport;uwebsockets;live"
        RUN_SERIAL TRUE
    )
endif()

if (EXISTS ${CMAKE_SOURCE_DIR}/tests/server/TestGlobals.cpp)

add_executable(creature-server-test
        tests/model/Creature_test.cpp
        tests/model/LeafPayload_test.cpp
        tests/model/SensorReport_test.cpp
        tests/model/JobPayload_test.cpp
        tests/model/OutboundPayload_test.cpp
        tests/model/SystemCountersSnapshot_test.cpp
        tests/model/Input_test.cpp
        tests/model/PlaylistItem_test.cpp
        tests/model/Playlist_test.cpp
        tests/model/DmxFixture_test.cpp
        tests/model/Sound_test.cpp
        tests/model/LogItem_test.cpp
        tests/model/Animation_test.cpp
        tests/model/AnimationMetadata_test.cpp
        tests/model/DialogScript_test.cpp
        tests/model/MusicPiece_test.cpp
        tests/model/Track_dual_id_test.cpp
        tests/model/Animation_roundtrip_test.cpp
        tests/model/AdHocExchange_test.cpp
        src/model/AdHocExchange.cpp
        src/model/Sound.cpp
        tests/runtime/Activity_test.cpp
        tests/server/animation/SessionManager_ownership_test.cpp
        tests/server/creature/UniverseResolver_test.cpp
        src/server/creature/UniverseResolver.cpp
        tests/server/network/ServerMdnsRecords_test.cpp
        tests/server/rtp/ChannelGroupMapping_test.cpp
        src/server/network/ServerMdnsRecords.cpp
        src/server/animation/SessionManager.cpp
        src/server/animation/PlaybackSession.cpp
        tests/fixture/FixturePatternRunner_test.cpp
        tests/fixture/FixturePatternRunner_setLive_test.cpp
        tests/fixture/FixtureBindingDispatcher_test.cpp
        src/server/fixture/FixturePatternRunner.cpp
        tests/util/SetAttributeOverload_test.cpp
        tests/util/AudioCache_test.cpp
        tests/util/Environment_test.cpp
        tests/util/LogLevel_test.cpp
        tests/util/Slugify_test.cpp
        tests/util/UuidValidation_test.cpp
        tests/server/ws/CreatureActivityMessage_test.cpp
        tests/server/ws/CreatureService_streaming_test.cpp
        tests/server/ws/CreatureService_activityOwnership_test.cpp
        tests/server/ws/CreatureService_validate_test.cpp
        tests/server/ws/MessageHandlerBoundary_test.cpp
        tests/server/ws/SoundRenditionService_test.cpp
        src/server/ws/service/SoundRenditionService.cpp
        tests/server/ws/MusicService_prepare_test.cpp
        src/server/ws/service/MusicService.cpp
        tests/server/storyboard/StoryboardParse_test.cpp
        tests/server/script/DialogScriptParse_test.cpp
        src/server/script/helpers.cpp
        tests/server/storage/Storage_test.cpp
        tests/server/storage/StoragePublishers_test.cpp
        tests/server/config/MongoUri_test.cpp
        tests/server/config/ConfigFile_test.cpp
        tests/server/config/InterfaceIndex_test.cpp
        src/server/config/ConfigFile.cpp
        src/server/config/MongoUri.cpp
        tests/server/transport/ApiDocumentation_test.cpp
        src/server/transport/ApiDocumentation.cpp
        tests/server/transport/ApplicationExecutor_test.cpp
        src/server/transport/ApplicationExecutor.cpp
        tests/server/transport/ConnectionAdmission_test.cpp
        tests/server/transport/CreatureReadHandlers_test.cpp
        src/server/transport/CreatureReadHandlers.cpp
        tests/server/transport/FixtureReadHandlers_test.cpp
        src/server/transport/FixtureReadHandlers.cpp
        tests/server/transport/RequestRegistry_test.cpp
        src/server/transport/RequestRegistry.cpp
        src/server/storage/Storage.cpp
        tests/server/storage/AdHocStore_test.cpp
        src/server/storage/AdHocStore.cpp
        tests/util/CachePrune_test.cpp
        src/server/config/Configuration.cpp
        tests/server/FakeWebsocketUtils.cpp
        tests/server/voice/DialogClient_stripTags_test.cpp
        tests/server/voice/TurnText_test.cpp
        tests/server/voice/MusicClient_test.cpp
        tests/server/voice/MusicTypes_test.cpp
        tests/server/voice/MusicGenerationCache_test.cpp
        src/server/voice/MusicGenerationCache.cpp
        tests/server/voice/VoiceClient_test.cpp
        tests/server/voice/SpeechTrackBuilder_test.cpp
        src/server/voice/SpeechTrackBuilder.cpp
        tests/server/voice/TurnConcat_test.cpp
        tests/server/voice/ExchangeAnimation_test.cpp
        src/server/voice/ExchangeAnimation.cpp
        tests/server/voice/StreamingTTSClient_duration_test.cpp
        tests/server/voice/DialogueWire_test.cpp
        tests/server/voice/DialogueStreamClient_live_test.cpp
        src/server/voice/StreamingTTSClient.cpp
        src/server/voice/DialogueStreamClient.cpp
        tests/server/voice/ElevenLabsHttp_test.cpp
        tests/server/voice/ElevenLabsModels_test.cpp
        src/server/voice/ElevenLabsModels.cpp
        src/server/voice/TurnConcat.cpp
        tests/server/voice/DialogAnimation_test.cpp
        src/server/voice/DialogAnimation.cpp
        tests/server/voice/DialogPipeline_chunkTurns_test.cpp
        tests/server/voice/DialogPipeline_assembleChunk_test.cpp
        tests/server/voice/DialogPipeline_concatChunks_test.cpp
        tests/server/voice/DialogWav_test.cpp
        tests/server/voice/PromotedTake_test.cpp
        src/server/voice/PromotedTake.cpp
        src/server/voice/TextToViseme.cpp
        src/server/voice/RhubarbData.cpp
        src/server/voice/SoundDataProcessor.cpp
        tests/server/voice/PcmWavWriter_test.cpp
        tests/server/voice/IxmlWriter_test.cpp
        tests/server/voice/IxmlReader_test.cpp
        tests/server/voice/IxmlTimedTokens_test.cpp
        src/server/voice/IxmlWriter.cpp
        src/server/voice/IxmlReader.cpp
        src/server/voice/IxmlTimedTokens.cpp
        tests/server/voice/DialogCache_test.cpp
        tests/server/audio/MonoWavDownmixer_test.cpp
        tests/server/audio/DecodedAudioStream_test.cpp
        tests/server/audio/OggOpusWriter_test.cpp
        tests/server/audio/Mp3Writer_test.cpp
        tests/server/audio/SoundPathResolver_test.cpp
        tests/server/audio/LocalAudioPlaybackCoordinator_test.cpp
        tests/server/rtp/AudioLoadExecutor_test.cpp
        tests/server/rtp/AudioStreamBuffer_test.cpp
        src/util/ThreadPriority.cpp
        tests/util/ThreadPriority_test.cpp
        src/server/rtp/AudioStreamBuffer.cpp
        tests/server/rtp/BoundedCommandQueue_test.cpp
        tests/server/rtp/OpusPriming_test.cpp
        tests/server/rtp/RtpClockMapping_test.cpp
        tests/server/rtp/RtpFrameClock_test.cpp
        tests/server/rtp/RtpOutputCoordinator_test.cpp
        tests/server/rtp/RtpOutputHealth_test.cpp
        tests/server/rtp/StandaloneRtpAdmission_test.cpp
        tests/server/voice/DialogPreviewAssembly_test.cpp
        src/server/audio/MonoWavDownmixer.cpp
        src/server/audio/DecodedAudioStream.cpp
        ${MINIAUDIO_IMPLEMENTATION_SOURCE}
        src/server/audio/OggOpusWriter.cpp
        src/server/audio/Mp3Writer.cpp
        src/server/audio/SoundPathResolver.cpp
        src/server/audio/LocalAudioPlaybackCoordinator.cpp
        src/server/rtp/AudioLoadExecutor.cpp
        src/server/rtp/RtpClockMapping.cpp
        src/server/rtp/opus/OpusEncoderWrapper.cpp
        src/server/voice/DialogPreviewAssembly.cpp
        src/server/voice/PcmWavWriter.cpp
        src/server/voice/DialogAnimation.cpp
        src/server/voice/DialogCache.cpp
        src/server/voice/DialogClient.cpp
        src/server/voice/MusicClient.cpp
        src/server/voice/VoiceClient.cpp
        src/server/voice/DialogPipeline.cpp
        src/server/voice/DialogWav.cpp
        tests/server/TestGlobals.cpp
        tests/server/FakeIdleScheduling.cpp
        src/model/Animation.cpp
        src/model/AnimationMetadata.cpp
        src/model/Playlist.cpp
        src/model/PlaylistItem.cpp
        src/model/LogItem.cpp
        src/model/StreamFrame.cpp
        src/server/sensors/SensorReport.cpp
        src/server/sensors/SensorDataCache.cpp
        src/model/VirtualStatusLights.cpp
        tests/api/SoundRequests_test.cpp
        tests/api/AnimationRequests_test.cpp
        tests/api/DebugResponses_test.cpp
        tests/api/HealthResponse_test.cpp
        tests/api/StreamingAdHocContracts_test.cpp
        tests/api/DialogStreamContracts_test.cpp
        tests/api/DialogContracts_test.cpp
        tests/api/MusicContracts_test.cpp
        tests/api/VoiceContracts_test.cpp
        src/model/PlaylistStatus.cpp
        src/model/Notice.cpp
        src/model/CacheInvalidation.cpp
        src/model/SortBy.h
        src/model/Track.cpp
        src/model/Creature.cpp
        src/model/DmxFixture.cpp
        src/model/DialogScript.cpp
        src/model/MusicPiece.cpp
        src/model/Input.cpp
        src/model/StreamFrame.cpp
        src/model/VirtualStatusLights.cpp
        src/model/Stage.cpp
        src/model/Storyboard.cpp
        src/util/Slugify.cpp
        src/util/Sha256.cpp
        src/server/creature/helpers.cpp
        src/server/fixture/helpers.cpp
        src/server/animation/helpers.cpp
        tests/server/voice/GazeTrack_test.cpp
        src/server/voice/GazeTrack.cpp
        src/server/stage/helpers.cpp
        src/server/storyboard/helpers.cpp
        src/server/ws/service/CreatureService.cpp
        src/server/metrics/counters.cpp
        src/server/ws/dto/websocket/MessageTypes.cpp
        src/util/JsonParser.cpp
        src/util/AudioCache.cpp
        src/util/CachePrune.cpp
        src/util/helpers.cpp
        src/util/uuidUtils.cpp
        src/util/Result.cpp
        src/util/environment.cpp
        src/util/loggingUtils.cpp
        tests/server/FakeObservabilityManager.cpp
        tests/server/FakeDatabase.cpp
        tests/server/FakeSpans.cpp
)

target_link_libraries(creature-server-test
        PRIVATE ${UUID_LIBRARIES}
        spdlog::spdlog $<$<BOOL:${MINGW}>:ws2_32>
        fmt::fmt
        nlohmann_json::nlohmann_json
        mongocxx::mongocxx
        bsoncxx::bsoncxx
        opentelemetry_trace
        opentelemetry_exporter_otlp_http
        opentelemetry_resources
        opentelemetry_common
        opentelemetry_http_client_curl
        opentelemetry_metrics
        opentelemetry_exporter_otlp_http_metric
        argparse
        e131_service
        creature::mdns
        creature::rtp
        creature::thread
        creature::timesync
        opus
        ogg
        ${MP3LAME_LIBRARIES}
        gtest_main
        gmock_main
        Threads::Threads
        ixwebsocket
        OpenSSL::SSL
        OpenSSL::Crypto
        CURL::libcurl
        ${MONGO_SYSTEM_LIBS}
)

add_dependencies(creature-server-test check-neutral-framework-boundary)

# Apply strict warning flags to our test executable too
target_compile_options(creature-server-test PRIVATE ${CREATURE_SERVER_WARNING_FLAGS})

# This is to include Google Test and Google Mock headers
target_include_directories(creature-server-test PRIVATE
        ${googletest_SOURCE_DIR}/include
        ${googlemock_SOURCE_DIR}/include
        ${CMAKE_CURRENT_SOURCE_DIR}/tests/
        ${CMAKE_BINARY_DIR}/_deps/opentelemetry-cpp-src/api/include
        ${CMAKE_BINARY_DIR}/_deps/opentelemetry-cpp-src/exporters/otlp/include
)

# Tell CMake where our tests are
set_property(TARGET creature-server-test PROPERTY FOLDER "tests")

# Register the test with CTest
include(GoogleTest)
gtest_discover_tests(creature-server-test)

# The main test binary replaces both the loop and SamplingSpan with no-ops.
# Exercise the real implementations without sending anything over the network.
add_executable(event-loop-tracing-test
        tests/server/EventLoopTracing_test.cpp
        src/server/eventloop/eventloop.cpp
        src/server/config/Configuration.cpp
        src/server/config/MongoUri.cpp
        src/server/metrics/counters.cpp
        src/server/sensors/SensorDataCache.cpp
        src/util/ObservabilityManager.cpp
        src/util/environment.cpp
)
target_link_libraries(event-loop-tracing-test PRIVATE
        gtest_main spdlog::spdlog nlohmann_json::nlohmann_json creature::thread
        opentelemetry_exporter_in_memory opentelemetry_exporter_otlp_http
        opentelemetry_exporter_otlp_http_metric opentelemetry_metrics
)
gtest_discover_tests(event-loop-tracing-test PROPERTIES TIMEOUT 10)

endif() # EXISTS tests/server/TestGlobals.cpp

# where to find our CMake modules
set(CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(Package)
