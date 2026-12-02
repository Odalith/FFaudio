#!/usr/bin/env bash
# Builds the SDL3 that release builds link into libffaudio (FFAUDIO_SDL_STATIC): a static, position-independent
# library with only what ffaudio uses, audio and events (zlib license). Video, rendering, GPU, camera, joysticks,
# haptics, HIDAPI, sensors, power, dialogs and the tray are left out: it is a private SDL, no application shares it.
# On Linux the audio backends (PipeWire, PulseAudio, ALSA, JACK, sndio) and D-Bus (rtkit thread priority) are loaded
# at run time when they are there, so the library needs nothing of them; their development headers have to be
# installed for the build to include them (CMake's summary lists the backends found).
#
# Usage: scripts/build-sdl3.sh <install-prefix> [work-dir]       (scripts/build-deps.sh runs it; CI's Linux legs too)
# Environment: JOBS (default: all cores), CMAKE_GENERATOR, MACOSX_DEPLOYMENT_TARGET
set -euo pipefail

SDL3_VERSION=3.4.20
SDL3_SHA256=f3bb06f55bed9557227a700af2ea62e49497ebdf58037732a731a5fb3ef8581f

prefix="${1:?usage: build-sdl3.sh <install-prefix> [work-dir]}"
work="${2:-$PWD/deps-build}"
jobs="${JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}"
mkdir -p "$prefix" "$work"
prefix="$(cd "$prefix" && pwd)"
work="$(cd "$work" && pwd)"
cd "$work"

sha256() {
    if command -v sha256sum > /dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi
}

tarball="SDL3-$SDL3_VERSION.tar.gz"
if [ ! -f "$tarball" ] || [ "$(sha256 "$tarball")" != "$SDL3_SHA256" ]; then
    rm -f "$tarball"
    curl -fsSL --retry 3 -o "$tarball.part" \
        "https://github.com/libsdl-org/SDL/releases/download/release-$SDL3_VERSION/$tarball" && mv "$tarball.part" "$tarball"
fi
got=$(sha256 "$tarball")
[ "$got" = "$SDL3_SHA256" ] || { echo "error: $tarball has sha256 $got, expected $SDL3_SHA256" >&2; exit 1; }

rm -rf "SDL3-$SDL3_VERSION" sdl3-build
tar xf "$tarball"
cmake -S "SDL3-$SDL3_VERSION" -B sdl3-build -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$prefix" \
    -DSDL_SHARED=OFF -DSDL_STATIC=ON -DCMAKE_POSITION_INDEPENDENT_CODE=ON \
    -DSDL_TESTS=OFF -DSDL_TEST_LIBRARY=OFF -DSDL_EXAMPLES=OFF \
    -DSDL_VIDEO=OFF -DSDL_RENDER=OFF -DSDL_GPU=OFF -DSDL_CAMERA=OFF -DSDL_JOYSTICK=OFF -DSDL_HAPTIC=OFF \
    -DSDL_HIDAPI=OFF -DSDL_SENSOR=OFF -DSDL_POWER=OFF -DSDL_DIALOG=OFF -DSDL_TRAY=OFF -DSDL_UNIX_CONSOLE_BUILD=ON \
    ${CMAKE_GENERATOR:+-G "$CMAKE_GENERATOR"} > sdl3-configure.log 2>&1 || { tail -40 sdl3-configure.log; exit 1; }
# The audio drivers this build has (CMake's summary)
grep "Audio drivers:" sdl3-configure.log | sed 's/^-- */SDL3: /' || true
cmake --build sdl3-build --parallel "$jobs" > sdl3-build.log 2>&1 || { tail -40 sdl3-build.log; exit 1; }
cmake --install sdl3-build > sdl3-install.log 2>&1 || { tail -20 sdl3-install.log; exit 1; }   # (ranlib warns about empty objects)
rm -rf "$prefix/share/licenses/SDL3"   # SDL's own copy (the same folder as ours where names ignore case)
mkdir -p "$prefix/share/licenses/sdl3"
cp "SDL3-$SDL3_VERSION/LICENSE.txt" "$prefix/share/licenses/sdl3/"
echo "SDL3 $SDL3_VERSION ($tarball, sha256 $SDL3_SHA256), static, audio and events only; linked into libffaudio" \
    > "$prefix/share/licenses/sdl3/BUILD.txt"
echo "SDL3 $SDL3_VERSION installed in $prefix"
