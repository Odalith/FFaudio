# Downloads the pinned test-fixture archive and extracts it into FIXTURE_DIR, then writes the .stamp the
# ffaudio_fixtures target is keyed on. Run by that target at test time (see FFAUDIO_FIXTURES_MODE in
# CMakeLists.txt). The archive is the output of make_fixtures.sh, published as a GitHub release asset
# (tag fixtures-v<N>); to cut a new one, run make_fixtures.sh on a machine whose FFmpeg has the
# libvorbis/libopus/libmp3lame encoders, tar.xz the fixture directory's contents, upload it as the new
# release's asset, and bump FFAUDIO_FIXTURES_VERSION and FFAUDIO_FIXTURES_SHA256 in CMakeLists.txt.
# Inputs (cmake -D): FIXTURE_DIR, FIXTURES_URL, FIXTURES_SHA256.
if(NOT FIXTURE_DIR OR NOT FIXTURES_URL OR NOT FIXTURES_SHA256)
    message(FATAL_ERROR "fetch_fixtures: FIXTURE_DIR, FIXTURES_URL and FIXTURES_SHA256 must all be set")
endif()

# Three tries: GitHub's release downloads fail now and then (both Windows CI legs once got an HTTP error at the same
# moment). The hash is checked after the download: with EXPECTED_HASH, a failed download stops file(DOWNLOAD) itself
# ("cannot compute hash on failed download") before its status can be read or the download tried again.
set(archive "${FIXTURE_DIR}/.fixtures-download.tar.xz")
file(MAKE_DIRECTORY "${FIXTURE_DIR}")
set(ok FALSE)
foreach(attempt 1 2 3)
    file(REMOVE "${archive}")
    file(DOWNLOAD "${FIXTURES_URL}" "${archive}" STATUS status TIMEOUT 300 TLS_VERIFY ON)
    list(GET status 0 status_code)
    if(status_code EQUAL 0)
        file(SHA256 "${archive}" got)
        if(got STREQUAL FIXTURES_SHA256)
            set(ok TRUE)
            break()
        endif()
        message(WARNING "fetch_fixtures: try ${attempt}: the download has sha256 ${got}, expected ${FIXTURES_SHA256}")
    else()
        list(GET status 1 status_message)
        message(WARNING "fetch_fixtures: try ${attempt}: download failed (${status_code}: ${status_message}): ${FIXTURES_URL}")
    endif()
    if(attempt LESS 3)
        execute_process(COMMAND "${CMAKE_COMMAND}" -E sleep 10)
    endif()
endforeach()
if(NOT ok)
    file(REMOVE "${archive}")
    message(FATAL_ERROR "fetch_fixtures: no good copy of ${FIXTURES_URL} after 3 tries")
endif()

file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${FIXTURE_DIR}")
file(REMOVE "${archive}")
file(TOUCH "${FIXTURE_DIR}/.stamp")
