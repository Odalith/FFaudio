cmake_minimum_required(VERSION 3.20)
project(ffAudio VERSION 4.3.0 LANGUAGES C)

set(CMAKE_C_STANDARD 99)
set(CMAKE_C_STANDARD_REQUIRED ON)

include(GNUInstallDirs)

# Tests, tools and install rules default to on only when ffaudio is the project being built, not when another project
# includes it with add_subdirectory() or FetchContent
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(FFAUDIO_TOP_LEVEL ON)
else()
    set(FFAUDIO_TOP_LEVEL OFF)
endif()
option(FFAUDIO_BUILD_TESTS "Build the headless test suite" ${FFAUDIO_TOP_LEVEL})
option(FFAUDIO_BUILD_TOOLS "Build the manual player, loudness_scan and (on Linux) the soak test" ${FFAUDIO_TOP_LEVEL})
option(FFAUDIO_INSTALL "Generate install rules" ${FFAUDIO_TOP_LEVEL})
option(FFAUDIO_CHAOS "Testing only: random delays at the points where threads hand state over (lib/chaos.h), to find races" OFF)
option(FFAUDIO_RELOCATABLE "Linux/macOS: look for dependencies next to libffaudio first (RUNPATH $ORIGIN), for archives that bundle them" OFF)
set(FFAUDIO_SANITIZER "" CACHE STRING "Sanitizer to build with: address, thread, undefined, none or empty")
set(FFAUDIO_TEST_TIMEOUT 180 CACHE STRING "Seconds each playback test may take (chaos runs need more)")
option(FFAUDIO_REQUIRE_TESTS "Fail the configure step when the playback tests can not be built (no ffmpeg or bash), as CI wants" OFF)
# The audio device output: SDL3 (AUTO prefers it), SDL2, or none (OFF: only the application output, au_render(), and
# no SDL at all)
set(FFAUDIO_SDL "AUTO" CACHE STRING "Audio device output: AUTO (SDL3, else SDL2), 3, 2 or OFF (application output only)")
set_property(CACHE FFAUDIO_SDL PROPERTY STRINGS AUTO 3 2 OFF)
# Link SDL3 in statically, its symbols hidden: a private SDL (the release builds). An application that links SDL2 can
# capture a shared SDL3's calls on Linux (SDL3's symbols are versioned, SDL2's are not).
option(FFAUDIO_SDL_STATIC "Link SDL3 statically into libffaudio, with its symbols hidden (release builds)" OFF)
# Audio fingerprints (au_fingerprint_analyze()) with Chromaprint (LGPL 2.1+); without it the functions say
# AU_ERR_UNSUPPORTED. Note: a Chromaprint built with FFTW (GPL) makes the combination GPL; the release builds use
# FFmpeg's FFT.
set(FFAUDIO_CHROMAPRINT "AUTO" CACHE STRING "Audio fingerprints with Chromaprint: AUTO, ON or OFF")
set_property(CACHE FFAUDIO_CHROMAPRINT PROPERTY STRINGS AUTO ON OFF)

# Debug builds default to AddressSanitizer
if(FFAUDIO_SANITIZER STREQUAL "" AND CMAKE_BUILD_TYPE MATCHES "Debug" AND NOT MSVC)
    set(FFAUDIO_SANITIZER "address")
endif()

if(NOT FFAUDIO_SANITIZER STREQUAL "" AND NOT FFAUDIO_SANITIZER STREQUAL "none")
    set(SAN_FLAGS -fsanitize=${FFAUDIO_SANITIZER} -fno-omit-frame-pointer -g)
    if(FFAUDIO_SANITIZER MATCHES "undefined")
        # UBSan only prints by default; abort so the test fails
        list(APPEND SAN_FLAGS -fno-sanitize-recover=undefined)
    endif()
    message(STATUS "ffaudio: building with -fsanitize=${FFAUDIO_SANITIZER}")
endif()

if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    set(FFAUDIO_WARNINGS -Wall -Wextra -Wno-unused-parameter -Wno-sign-compare)
endif()

#+-----------------------------------------------------+
#| Dependencies                                        |
#+-----------------------------------------------------+

set(FFAUDIO_SDL_USED "none")
if(FFAUDIO_SDL STREQUAL "AUTO" OR FFAUDIO_SDL STREQUAL "3")
    if(FFAUDIO_SDL STREQUAL "3")
        find_package(SDL3 3.2 REQUIRED CONFIG)
    else()
        find_package(SDL3 3.2 QUIET CONFIG)
    endif()
    if(SDL3_FOUND)
        if(FFAUDIO_SDL_STATIC)
            if(NOT TARGET SDL3::SDL3-static)
                message(FATAL_ERROR "ffaudio: FFAUDIO_SDL_STATIC needs SDL3's static library (SDL3::SDL3-static)")
            endif()
            set(FFAUDIO_SDL3 SDL3::SDL3-static)
        else()
            set(FFAUDIO_SDL3 SDL3::SDL3)
        endif()
        set(FFAUDIO_SDL_USED "SDL3")
    endif()
endif()
if(FFAUDIO_SDL_USED STREQUAL "none" AND (FFAUDIO_SDL STREQUAL "AUTO" OR FFAUDIO_SDL STREQUAL "2"))
    if(FFAUDIO_SDL STREQUAL "2")
        find_package(SDL2 2.24 REQUIRED)   # SDL_GetDefaultAudioInfo()
    else()
        find_package(SDL2 2.24 QUIET)
    endif()
    if(SDL2_FOUND)
        if(TARGET SDL2::SDL2)
            set(FFAUDIO_SDL2 SDL2::SDL2)
        else()
            set(FFAUDIO_SDL2 SDL2)
        endif()
        set(FFAUDIO_SDL_USED "SDL2")
    elseif(FFAUDIO_SDL STREQUAL "AUTO")
        message(FATAL_ERROR "ffaudio: no SDL3 or SDL2 found for the audio device output; -DFFAUDIO_SDL=OFF builds "
                "without it (the application output only)")
    endif()
elseif(NOT FFAUDIO_SDL MATCHES "^(AUTO|3|OFF)$")
    message(FATAL_ERROR "ffaudio: FFAUDIO_SDL must be AUTO, 3, 2 or OFF")
endif()
if(FFAUDIO_SDL_STATIC AND NOT FFAUDIO_SDL_USED STREQUAL "SDL3")
    message(FATAL_ERROR "ffaudio: FFAUDIO_SDL_STATIC is for SDL3")
endif()
message(STATUS "ffaudio: audio device output: ${FFAUDIO_SDL_USED}")

find_package(PkgConfig REQUIRED)
set(FFAUDIO_HAVE_CHROMAPRINT OFF)
if(FFAUDIO_CHROMAPRINT STREQUAL "ON")
    pkg_check_modules(CHROMAPRINT REQUIRED IMPORTED_TARGET libchromaprint>=1.4)
    set(FFAUDIO_HAVE_CHROMAPRINT ON)
elseif(FFAUDIO_CHROMAPRINT STREQUAL "AUTO")
    pkg_check_modules(CHROMAPRINT QUIET IMPORTED_TARGET libchromaprint>=1.4)
    if(CHROMAPRINT_FOUND)
        set(FFAUDIO_HAVE_CHROMAPRINT ON)
    endif()
elseif(NOT FFAUDIO_CHROMAPRINT STREQUAL "OFF")
    message(FATAL_ERROR "ffaudio: FFAUDIO_CHROMAPRINT must be AUTO, ON or OFF")
endif()
message(STATUS "ffaudio: audio fingerprints (Chromaprint): ${FFAUDIO_HAVE_CHROMAPRINT}")
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
        libavutil>=58
        libavcodec>=60
        libavformat>=60
        libswresample>=4
        libavfilter>=9
)

#+-----------------------------------------------------+
#| Library                                             |
#+-----------------------------------------------------+

set(FFAUDIO_PUBLIC_HEADERS
        lib/ffaudio.h
        lib/ffaudio_filters.h
        lib/ffaudio_loudness.h
        lib/ffaudio_playlist.h
        lib/ffaudio_meters.h
        lib/ffaudio_decoder.h)

# Threads, locks and clocks (lib/threads.h): an object library, because the tests use them too and the shared library
# does not export them. Debug, sanitizer and chaos builds check the locks (a relock or a foreign unlock aborts).
if(WIN32)
    add_library(ffaudio_threads OBJECT lib/threads_win32.c)
else()
    add_library(ffaudio_threads OBJECT lib/threads_posix.c)
endif()
set_target_properties(ffaudio_threads PROPERTIES POSITION_INDEPENDENT_CODE ON C_VISIBILITY_PRESET hidden)
target_compile_options(ffaudio_threads PRIVATE ${FFAUDIO_WARNINGS} ${SAN_FLAGS})
if(CMAKE_BUILD_TYPE MATCHES "Debug" OR FFAUDIO_CHAOS OR (FFAUDIO_SANITIZER AND NOT FFAUDIO_SANITIZER STREQUAL "none"))
    target_compile_definitions(ffaudio_threads PRIVATE FFAUDIO_CHECKED_LOCKS)
endif()
if(NOT WIN32)
    find_package(Threads REQUIRED)
endif()

# Shared only (static builds were dropped in 4.0): one copy of the player's process-wide state, and FFmpeg and SDL
# come along as the library's own dependencies
add_library(ffaudio SHARED
        ${FFAUDIO_PUBLIC_HEADERS}
        lib/ffaudio.c
        lib/play_options.c
        lib/filters.c
        lib/metadata.c
        lib/loudness.c
        lib/gain_cache.c
        lib/gain_cache.h
        lib/gain_scan.c
        lib/network.c
        lib/input.c
        lib/ogg_chain.c
        lib/playlist.c
        lib/playlist_list.c
        lib/play_queue.c
        lib/text_list.c
        lib/cue.c
        lib/meters.c
        lib/picture.c
        lib/decoder.c
        lib/waveform.c
        lib/lyrics.c
        lib/numbers.c
        lib/events.c
        lib/events.h
        lib/numbers.h
        lib/network.h
        lib/once.h
        lib/threads.h
        lib/metadata.h
        lib/track.c
        lib/track.h
        lib/output.c
        lib/output.h
        lib/mixer.c
        lib/output_app.c
        lib/fingerprint.c
        lib/filtergraph.c
        lib/filtergraph.h
        lib/packet_queue_utils.c
        lib/packet_queue_utils.h
        lib/sample_ring.c
        lib/sample_ring.h
        lib/atomics.h
        lib/decoder_utils.c
        lib/decoder_utils.h
        lib/globals.h)
# The same name as find_package(ffaudio) gives, for projects that build ffaudio along with themselves
add_library(ffaudio::ffaudio ALIAS ffaudio)

target_include_directories(ffaudio PUBLIC
        $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/lib>
        $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}/ffaudio>)

# The public headers include neither SDL nor FFmpeg, so consumers do not need their headers
target_link_libraries(ffaudio PRIVATE PkgConfig::FFMPEG)
if(FFAUDIO_HAVE_CHROMAPRINT)
    target_link_libraries(ffaudio PRIVATE PkgConfig::CHROMAPRINT)
    target_compile_definitions(ffaudio PRIVATE FFAUDIO_HAVE_CHROMAPRINT)
endif()
if(FFAUDIO_SDL_USED STREQUAL "SDL2")
    target_sources(ffaudio PRIVATE lib/output_sdl2.c)
    target_link_libraries(ffaudio PRIVATE ${FFAUDIO_SDL2})
    target_compile_definitions(ffaudio PRIVATE FFAUDIO_HAVE_SDL2)
elseif(FFAUDIO_SDL_USED STREQUAL "SDL3")
    target_sources(ffaudio PRIVATE lib/output_sdl3.c)
    target_link_libraries(ffaudio PRIVATE ${FFAUDIO_SDL3})
    target_compile_definitions(ffaudio PRIVATE FFAUDIO_HAVE_SDL3)
    if(FFAUDIO_SDL_STATIC)
        # Its symbols stay inside libffaudio (scripts/dev/check_symbols.sh checks what is exported)
        target_compile_definitions(ffaudio PRIVATE FFAUDIO_SDL3_STATIC)
        if(APPLE)
            # Only the API: SDL3 also has globals without its prefix (ConvertAudio, the yuv converters)
            target_link_options(ffaudio PRIVATE "LINKER:-exported_symbol,_au_*")
        else()
            target_link_options(ffaudio PRIVATE "LINKER:--exclude-libs,ALL")
        endif()
    elseif(CMAKE_SYSTEM_NAME STREQUAL "Linux")
        target_link_libraries(ffaudio PRIVATE ${CMAKE_DL_LIBS})   # dladdr(): do the SDL calls reach SDL3?
    endif()
endif()
if(UNIX)
    target_link_libraries(ffaudio PRIVATE m)
endif()
target_sources(ffaudio PRIVATE $<TARGET_OBJECTS:ffaudio_threads>)
if(NOT WIN32)
    target_link_libraries(ffaudio PRIVATE Threads::Threads)
endif()

target_compile_definitions(ffaudio PRIVATE FFAUDIO_BUILDING)
if(FFAUDIO_CHAOS)
    target_sources(ffaudio PRIVATE lib/chaos.c)
    target_compile_definitions(ffaudio PRIVATE FFAUDIO_CHAOS)
endif()
target_compile_options(ffaudio PRIVATE ${FFAUDIO_WARNINGS} ${SAN_FLAGS})
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang")
    # Nothing reads errno after a math call; this lets the compiler inline lrintf() and friends in the mixer
    target_compile_options(ffaudio PRIVATE -fno-math-errno)
endif()
target_link_options(ffaudio PRIVATE ${SAN_FLAGS})

if(FFAUDIO_RELOCATABLE AND NOT WIN32)
    if(APPLE)
        set_target_properties(ffaudio PROPERTIES INSTALL_RPATH "@loader_path")
    else()
        set_target_properties(ffaudio PROPERTIES INSTALL_RPATH "$ORIGIN")
    endif()
endif()

set_target_properties(ffaudio PROPERTIES
        C_VISIBILITY_PRESET hidden
        VERSION ${PROJECT_VERSION}
        # The soname follows the major version only: minor releases add to the ABI and never change it
        SOVERSION ${PROJECT_VERSION_MAJOR}
        PUBLIC_HEADER "${FFAUDIO_PUBLIC_HEADERS}")

#+-----------------------------------------------------+
#| Install                                             |
#+-----------------------------------------------------+

if(FFAUDIO_INSTALL)
    configure_file(ffaudio.pc.in ${CMAKE_CURRENT_BINARY_DIR}/ffaudio.pc @ONLY)

    install(TARGETS ffaudio
            EXPORT ffaudioTargets
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            RUNTIME DESTINATION ${CMAKE_INSTALL_BINDIR}
            PUBLIC_HEADER DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}/ffaudio)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ffaudio.pc DESTINATION ${CMAKE_INSTALL_LIBDIR}/pkgconfig)
    install(EXPORT ffaudioTargets NAMESPACE ffaudio:: DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ffaudio)

    # find_package(ffaudio) -> ffaudio::ffaudio
    include(CMakePackageConfigHelpers)
    file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/ffaudioConfig.cmake
            "include(\"\${CMAKE_CURRENT_LIST_DIR}/ffaudioTargets.cmake\")\n")
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/ffaudioConfigVersion.cmake
            COMPATIBILITY SameMajorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/ffaudioConfig.cmake ${CMAKE_CURRENT_BINARY_DIR}/ffaudioConfigVersion.cmake
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/ffaudio)
endif()

#+-----------------------------------------------------+
#| Tests                                               |
#+-----------------------------------------------------+

function(ffaudio_test_exe name src)
    add_executable(${name} ${src})
    # Tests use ffaudio's own threads and clocks (tests/tc_platform.h), compiled in: the library does not export them
    target_sources(${name} PRIVATE $<TARGET_OBJECTS:ffaudio_threads>)
    target_link_libraries(${name} PRIVATE ffaudio)
    if(UNIX)
        target_link_libraries(${name} PRIVATE m Threads::Threads)
    endif()
    target_compile_options(${name} PRIVATE ${SAN_FLAGS})
    target_link_options(${name} PRIVATE ${SAN_FLAGS})
    set_target_properties(${name} PROPERTIES RUNTIME_OUTPUT_DIRECTORY ${CMAKE_BINARY_DIR})
endfunction()

if(FFAUDIO_BUILD_TOOLS)
    ffaudio_test_exe(manual_player tests/manual_player.c)
endif()
if(FFAUDIO_BUILD_TOOLS AND CMAKE_SYSTEM_NAME STREQUAL "Linux")
    # Long-running soak test with memory sampling (Linux /proc and glibc's malloc); not part of CTest
    ffaudio_test_exe(soak tests/soak.c)
endif()
if(FFAUDIO_BUILD_TOOLS)
    ffaudio_test_exe(loudness_scan tests/loudness_scan.c)
    # The application output's example (readme): files to a WAV with au_render_offline()
    ffaudio_test_exe(render_wav examples/render_wav.c)
    # au_render() from the application's own SDL3 output (its own SDL, whatever ffaudio itself uses)
    if(NOT TARGET SDL3::SDL3 AND NOT TARGET SDL3::SDL3-static)
        find_package(SDL3 3.2 QUIET CONFIG)
    endif()
    if(TARGET SDL3::SDL3 OR TARGET SDL3::SDL3-static)
        ffaudio_test_exe(render_sdl3 examples/render_sdl3.c)
        target_link_libraries(render_sdl3 PRIVATE $<IF:$<TARGET_EXISTS:SDL3::SDL3>,SDL3::SDL3,SDL3::SDL3-static>)
    endif()
endif()

if(FFAUDIO_BUILD_TESTS)
    enable_testing()
    find_program(FFMPEG_EXECUTABLE ffmpeg)
    find_program(BASH_EXECUTABLE bash)

    # The playback tests' fixtures come from a pinned archive (fetch, the default): the output of
    # tests/fixtures/make_fixtures.sh, published as a release asset and verified by hash, so no machine running
    # the tests needs an FFmpeg with the libvorbis/libopus/libmp3lame encoders. -DFFAUDIO_FIXTURES_MODE=generate
    # restores local generation with make_fixtures.sh (the nightly golden-render job uses it: the reference and
    # current renders must both use the runner's FFmpeg).
    set(FFAUDIO_FIXTURES_MODE "fetch" CACHE STRING "fetch: download the pinned fixture archive; generate: run make_fixtures.sh")
    set(FFAUDIO_FIXTURES_VERSION "v2")
    set(FFAUDIO_FIXTURES_SHA256 "fb2d9f2bf9b5f296e5b7c8d3717ac2e51802893adf699fe2af009786a13484c1")
    set(FFAUDIO_FIXTURES_URL "https://github.com/Odalith/FFaudio/releases/download/fixtures-${FFAUDIO_FIXTURES_VERSION}/ffaudio-fixtures-${FFAUDIO_FIXTURES_VERSION}.tar.xz")
    if(NOT FFAUDIO_FIXTURES_MODE STREQUAL "fetch" AND NOT FFAUDIO_FIXTURES_MODE STREQUAL "generate")
        message(FATAL_ERROR "ffaudio: FFAUDIO_FIXTURES_MODE must be fetch or generate")
    endif()

    ffaudio_test_exe(test_filters tests/test_filters.c)
    add_test(NAME test_filters COMMAND test_filters ${CMAKE_BINARY_DIR})
    ffaudio_test_exe(test_ring tests/test_ring.c)
    add_test(NAME test_ring COMMAND test_ring)
    ffaudio_test_exe(test_threads tests/test_threads.c)
    add_test(NAME test_threads COMMAND test_threads)
    # Renders a fixed playlist for before/after comparisons of the output; not a CTest (see the file)
    ffaudio_test_exe(golden_render tests/golden_render.c)
    # How late sleeping threads wake on this machine; CI prints it to compare runners (not a CTest)
    ffaudio_test_exe(timer_jitter tests/timer_jitter.c)

    if(NOT FFAUDIO_FIXTURES_MODE STREQUAL "fetch" AND (NOT FFMPEG_EXECUTABLE OR NOT BASH_EXECUTABLE))
        if(FFAUDIO_REQUIRE_TESTS)
            message(FATAL_ERROR "ffaudio: ffmpeg or bash not found, the playback tests can not be built")
        endif()
        message(WARNING "ffaudio: ffmpeg or bash not found, playback tests are disabled")
    else()
        set(FIXTURE_DIR ${CMAKE_BINARY_DIR}/fixtures)
        if(FFAUDIO_FIXTURES_MODE STREQUAL "fetch")
            set(FFAUDIO_FIXTURE_COMMAND ${CMAKE_COMMAND} -DFIXTURE_DIR=${FIXTURE_DIR}
                    -DFIXTURES_URL=${FFAUDIO_FIXTURES_URL} -DFIXTURES_SHA256=${FFAUDIO_FIXTURES_SHA256}
                    -P ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/fetch_fixtures.cmake)
            # The pinned version as a file that only changes with it: a new archive is fetched into existing trees too
            file(CONFIGURE OUTPUT ${CMAKE_BINARY_DIR}/fixtures.version
                 CONTENT "${FFAUDIO_FIXTURES_VERSION} ${FFAUDIO_FIXTURES_SHA256}\n")
            set(FFAUDIO_FIXTURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/fetch_fixtures.cmake
                    ${CMAKE_BINARY_DIR}/fixtures.version)
            set(FFAUDIO_FIXTURE_COMMENT "Fetching audio fixtures")
        else()
            set(FFAUDIO_FIXTURE_COMMAND ${BASH_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/make_fixtures.sh ${FIXTURE_DIR})
            set(FFAUDIO_FIXTURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/tests/fixtures/make_fixtures.sh)
            set(FFAUDIO_FIXTURE_COMMENT "Generating audio fixtures")
        endif()
        add_custom_command(
                OUTPUT ${FIXTURE_DIR}/.stamp
                COMMAND ${FFAUDIO_FIXTURE_COMMAND}
                DEPENDS ${FFAUDIO_FIXTURE_DEPENDS}
                COMMENT "${FFAUDIO_FIXTURE_COMMENT}")
        # Made by a test that every playback test requires (a CTest fixture), not by the build: an FFmpeg without an
        # encoder the fixtures need fails the tests, not the build. Building the target again is a no-op.
        add_custom_target(ffaudio_fixtures DEPENDS ${FIXTURE_DIR}/.stamp)
        add_test(NAME ffaudio_fixtures
                COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target ffaudio_fixtures --config $<CONFIG>)
        set_tests_properties(ffaudio_fixtures PROPERTIES FIXTURES_SETUP fixtures TIMEOUT 600)

        # The ReplayGain cache's default location, inside the build tree: XDG_DATA_HOME on Linux, LOCALAPPDATA on
        # Windows, HOME on macOS (the tests never touch the user's real one)
        set(FFAUDIO_TEST_DATA_ENV "XDG_DATA_HOME=${CMAKE_BINARY_DIR}/xdg-data")
        if(WIN32)
            string(APPEND FFAUDIO_TEST_DATA_ENV ";LOCALAPPDATA=${CMAKE_BINARY_DIR}/localappdata")
        elseif(APPLE)
            # ~/Library/Application Support/ffaudio
            string(APPEND FFAUDIO_TEST_DATA_ENV ";HOME=${CMAKE_BINARY_DIR}/home")
        endif()
        # FFAUDIO_TEST_BACKEND=application (set it in the environment) runs these on the application output; a build
        # without SDL always does (tests/test_common.h)
        set(FFAUDIO_TEST_BACKEND_ENV "")
        if(FFAUDIO_SDL_USED STREQUAL "none")
            set(FFAUDIO_TEST_BACKEND_ENV "FFAUDIO_TEST_BACKEND=application;")
        endif()
        foreach(t test_basic test_lifecycle test_stress test_output test_metadata test_loudness test_gain_cache test_gain_scan test_network test_playlist test_cue test_decoder test_lyrics test_play_queue test_render test_fingerprint)
            ffaudio_test_exe(${t} tests/${t}.c)
            add_test(NAME ${t} COMMAND ${t} ${FIXTURE_DIR})
            if((t STREQUAL "test_network" OR t STREQUAL "test_decoder" OR t STREQUAL "test_render" OR
                t STREQUAL "test_fingerprint") AND WIN32)
                target_link_libraries(${t} PRIVATE ws2_32)   # the test's HTTP server
            endif()
            if(t STREQUAL "test_metadata")
                # Watches FFmpeg's own log messages (av_log_set_callback)
                target_link_libraries(${t} PRIVATE PkgConfig::FFMPEG)
            endif()
            # test_output renders about three minutes of audio in real time: twice the limit
            set(timeout ${FFAUDIO_TEST_TIMEOUT})
            if(t STREQUAL "test_output")
                math(EXPR timeout "${FFAUDIO_TEST_TIMEOUT} * 2")
            endif()
            set_tests_properties(${t} PROPERTIES
                    FIXTURES_REQUIRED fixtures
                    TIMEOUT ${timeout}
                    ENVIRONMENT "${FFAUDIO_TEST_BACKEND_ENV}SDL_AUDIODRIVER=dummy;SDL_AUDIO_DRIVER=dummy;${FFAUDIO_TEST_DATA_ENV};ASAN_OPTIONS=detect_leaks=1:abort_on_error=1;TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
        endforeach()

        if(FFAUDIO_BUILD_TOOLS)
            add_test(NAME example_render_wav
                    COMMAND render_wav ${CMAKE_BINARY_DIR}/render_wav_test.wav ${FIXTURE_DIR}/long_6s.flac
                    ${FIXTURE_DIR}/long_6s.flac)
            # Two 6 s files with the example's 2 s crossfade
            set_tests_properties(example_render_wav PROPERTIES FIXTURES_REQUIRED fixtures TIMEOUT 60
                    PASS_REGULAR_EXPRESSION "render_wav_test.wav: 10\\.00 s")
        endif()

        # The application's SDL events stay in SDL's queue: only where the application can share ffaudio's SDL
        if(FFAUDIO_SDL_USED STREQUAL "SDL2" OR (FFAUDIO_SDL_USED STREQUAL "SDL3" AND NOT FFAUDIO_SDL_STATIC))
            ffaudio_test_exe(test_sdl_events tests/test_sdl_events.c)
            if(FFAUDIO_SDL_USED STREQUAL "SDL3")
                target_link_libraries(test_sdl_events PRIVATE ${FFAUDIO_SDL3})
                target_compile_definitions(test_sdl_events PRIVATE FFAUDIO_TEST_SDL3)
            else()
                target_link_libraries(test_sdl_events PRIVATE ${FFAUDIO_SDL2})
            endif()
            target_compile_definitions(test_sdl_events PRIVATE SDL_MAIN_HANDLED)   # plain main() on Windows
            add_test(NAME test_sdl_events COMMAND test_sdl_events ${FIXTURE_DIR})
            set_tests_properties(test_sdl_events PROPERTIES
                    FIXTURES_REQUIRED fixtures
                    TIMEOUT ${FFAUDIO_TEST_TIMEOUT}
                    ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_AUDIO_DRIVER=dummy;${FFAUDIO_TEST_DATA_ENV};ASAN_OPTIONS=detect_leaks=1:abort_on_error=1;TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
        endif()

        # The bindings (Python: bindings/python and the player in player/; C#: bindings/csharp), with the library just
        # built. Not with a sanitizer: an instrumented library can not be loaded into a runtime that is not.
        find_package(Python3 COMPONENTS Interpreter)
        find_program(FFAUDIO_DOTNET dotnet)
        set(FFAUDIO_DOTNET_TFM "")
        if(FFAUDIO_DOTNET)
            # Needs an SDK (bindings/csharp/global.json: 8.0.100 or newer) and a runtime of a framework the tests target
            execute_process(COMMAND ${FFAUDIO_DOTNET} --version WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR}/bindings/csharp
                    RESULT_VARIABLE FFAUDIO_DOTNET_NO_SDK OUTPUT_QUIET ERROR_QUIET)
            execute_process(COMMAND ${FFAUDIO_DOTNET} --list-runtimes OUTPUT_VARIABLE FFAUDIO_DOTNET_RUNTIMES ERROR_QUIET)
            if(NOT FFAUDIO_DOTNET_NO_SDK EQUAL 0)
                message(STATUS "ffaudio: no usable .NET SDK (8.0.100 or newer), the C# bindings' tests are left out")
            elseif(FFAUDIO_DOTNET_RUNTIMES MATCHES "Microsoft.NETCore.App 8\\.")
                set(FFAUDIO_DOTNET_TFM net8.0)
            elseif(FFAUDIO_DOTNET_RUNTIMES MATCHES "Microsoft.NETCore.App 10\\.")
                set(FFAUDIO_DOTNET_TFM net10.0)
            else()
                message(STATUS "ffaudio: no .NET 8 or 10 runtime, the C# bindings' tests are left out")
            endif()
        endif()
        # (Not without SDL: they play through the device output)
        set(FFAUDIO_BINDINGS_TESTS OFF)
        if(NOT FFAUDIO_SDL_USED STREQUAL "none" AND (FFAUDIO_SANITIZER STREQUAL "" OR FFAUDIO_SANITIZER STREQUAL "none"))
            set(FFAUDIO_BINDINGS_TESTS ON)
        endif()
        if((Python3_FOUND OR FFAUDIO_DOTNET_TFM) AND FFAUDIO_BINDINGS_TESTS)
            # Prints every struct's layout as the C compiler sees it, for the bindings' layout tests
            add_executable(ffaudio_layout bindings/python/tests/layout.c)
            target_include_directories(ffaudio_layout PRIVATE lib)
            set(FFAUDIO_BINDINGS_ENV "FFAUDIO_LIBRARY=$<TARGET_FILE:ffaudio>;FFAUDIO_FIXTURES=${FIXTURE_DIR};SDL_AUDIODRIVER=dummy;SDL_AUDIO_DRIVER=dummy;${FFAUDIO_TEST_DATA_ENV}")
            if(FFAUDIO_DOTNET_TFM)
                # The tests build into the build tree (--artifacts-path); the first run restores xunit from nuget.org
                add_test(NAME csharp_bindings
                        COMMAND ${FFAUDIO_DOTNET} test ${CMAKE_CURRENT_SOURCE_DIR}/bindings/csharp/tests/FFAudioSharp.Tests/FFAudioSharp.Tests.csproj
                        -c Release -f ${FFAUDIO_DOTNET_TFM} --artifacts-path ${CMAKE_BINARY_DIR}/csharp)
                set_tests_properties(csharp_bindings PROPERTIES FIXTURES_REQUIRED fixtures TIMEOUT ${FFAUDIO_TEST_TIMEOUT}
                        ENVIRONMENT "${FFAUDIO_BINDINGS_ENV};FFAUDIO_LAYOUT=$<TARGET_FILE:ffaudio_layout>;FFAUDIO_SYMBOLS=${CMAKE_CURRENT_SOURCE_DIR}/abi/ffaudio.symbols;DOTNET_NOLOGO=1;DOTNET_CLI_TELEMETRY_OPTOUT=1")
            endif()
        endif()
        if(Python3_FOUND AND FFAUDIO_BINDINGS_TESTS)
            set(FFAUDIO_PYTHON_ENV "${FFAUDIO_BINDINGS_ENV};PYTHONDONTWRITEBYTECODE=1")
            if(APPLE)
                # HOME is redirected for the tests (the ReplayGain cache above), and Python finds `pip install --user`
                # packages (Textual) through HOME: give it the real user base
                execute_process(COMMAND ${Python3_EXECUTABLE} -m site --user-base OUTPUT_VARIABLE FFAUDIO_PY_USER_BASE
                        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
                if(FFAUDIO_PY_USER_BASE)
                    string(APPEND FFAUDIO_PYTHON_ENV ";PYTHONUSERBASE=${FFAUDIO_PY_USER_BASE}")
                endif()
            endif()
            add_test(NAME python_bindings
                    COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/bindings/python/tests)
            set_tests_properties(python_bindings PROPERTIES FIXTURES_REQUIRED fixtures TIMEOUT ${FFAUDIO_TEST_TIMEOUT}
                    ENVIRONMENT "${FFAUDIO_PYTHON_ENV};FFAUDIO_LAYOUT=$<TARGET_FILE:ffaudio_layout>")
            execute_process(COMMAND ${Python3_EXECUTABLE} -c "import textual" RESULT_VARIABLE FFAUDIO_NO_TEXTUAL
                    OUTPUT_QUIET ERROR_QUIET)
            if(FFAUDIO_NO_TEXTUAL EQUAL 0)
                add_test(NAME player
                        COMMAND ${Python3_EXECUTABLE} -m unittest discover -s ${CMAKE_CURRENT_SOURCE_DIR}/player/tests)
                set_tests_properties(player PROPERTIES FIXTURES_REQUIRED fixtures TIMEOUT ${FFAUDIO_TEST_TIMEOUT}
                        ENVIRONMENT "${FFAUDIO_PYTHON_ENV}")
            else()
                message(STATUS "ffaudio: Textual not found for ${Python3_EXECUTABLE}, the player's tests are left out")
            endif()
        endif()

        if(FFAUDIO_CHAOS)
            # Races of docs/threading.md pinned down: a delay forced at the chaos point that opens each one's window
            ffaudio_test_exe(test_races tests/test_races.c)
            if(WIN32)
                target_link_libraries(test_races PRIVATE ws2_32)   # the test's HTTP server
            endif()
            set(FFAUDIO_RACES
                    "registration@registration@create_track: worker started=100000"
                    "failed_track_mixer_first@failed_track@eos stored, failure not posted=200000"
                    "failed_track_failure_first@failed_track@mixer_render=20000"
                    "pause_after_queue@pause_after_queue@cmd_set_next=100000"
                    "play_then_queue@play_then_queue@au_queue=20000|ensure_device=200000"
                "opened_before_started@opened_before_started@control_thread woke=300000"
                "stop_during_open@stop_during_open@track_thread: opened, queue not started=500000")
            foreach(race ${FFAUDIO_RACES})
                string(REPLACE "@" ";" parts "${race}")
                list(GET parts 0 name)
                list(GET parts 1 case)
                list(GET parts 2 point)
                add_test(NAME race_${name} COMMAND test_races ${FIXTURE_DIR} ${case})
                set_tests_properties(race_${name} PROPERTIES
                        FIXTURES_REQUIRED fixtures
                        TIMEOUT ${FFAUDIO_TEST_TIMEOUT}
                        ENVIRONMENT "SDL_AUDIODRIVER=dummy;SDL_AUDIO_DRIVER=dummy;${FFAUDIO_TEST_DATA_ENV};FFAUDIO_CHAOS_AT=${point};TSAN_OPTIONS=halt_on_error=1:second_deadlock_stack=1:suppressions=${CMAKE_CURRENT_SOURCE_DIR}/tests/tsan.supp")
            endforeach()
        endif()
    endif()
endif()
