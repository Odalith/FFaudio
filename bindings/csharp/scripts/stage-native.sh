#!/usr/bin/env bash
# Stages the native libraries of ffaudio's release archives for the NuGet package: the files the package carries
# under runtimes/<rid>/native/ (FFAudioSharp.csproj packs <out>/runtimes and <out>/licenses when built with
# -p:FFAudioNative=<out>).
#
#   stage-native.sh <archives-dir> <out-dir> [--require-all]
#
# <archives-dir> holds the archives of one release, as attached to it (ffaudio-<v>-linux-x86_64.tar.xz,
# -linux-arm64.tar.xz (since 4.2), -windows-x86_64.zip, -macos-x86_64.tar.gz, -macos-arm64.tar.gz) and their .sha256
# files. Each is checked and unpacked; the libraries keep the names their dependents load them by:
#   linux-x64/-arm64  lib/*.so.<n> (the sonames, symlinks followed; RUNPATH $ORIGIN finds the others)
#   win-x64     bin/*.dll
#   osx-x64/-arm64  every library in lib/ under its install name (@rpath/<name>, read with otool: run this on macOS)
# --require-all fails when one of them is missing (a release); otherwise a missing one is left out with a note.
# The libraries are copied unchanged: the macOS ones keep their code signatures.
set -euo pipefail

in="$(cd "${1:?usage: stage-native.sh <archives-dir> <out-dir> [--require-all]}" && pwd)"
out="${2:?usage: stage-native.sh <archives-dir> <out-dir> [--require-all]}"
require="${3:-}"
rm -rf "$out"
mkdir -p "$out"
out="$(cd "$out" && pwd)"
work="$(mktemp -d)"
trap 'rm -rf "$work"' EXIT

sha256_check() { # <file>: against <file>.sha256 when there is one
    [ -f "$1.sha256" ] || { echo "note: no $(basename "$1").sha256, not checked"; return 0; }
    if command -v sha256sum > /dev/null; then (cd "$(dirname "$1")" && sha256sum -c "$(basename "$1").sha256" > /dev/null)
    else (cd "$(dirname "$1")" && shasum -a 256 -c "$(basename "$1").sha256" > /dev/null); fi
}

staged=0
for spec in linux-x64:linux-x86_64.tar.xz:libffaudio.so.4 linux-arm64:linux-arm64.tar.xz:libffaudio.so.4 \
            win-x64:windows-x86_64.zip:libffaudio.dll \
            osx-x64:macos-x86_64.tar.gz:libffaudio.4.dylib osx-arm64:macos-arm64.tar.gz:libffaudio.4.dylib; do
    rid=${spec%%:*}
    rest=${spec#*:}
    suffix=${rest%%:*}
    main=${rest#*:}
    archive=""
    for f in "$in"/ffaudio-*-"$suffix"; do [ -f "$f" ] && archive=$f; done
    if [ -z "$archive" ]; then
        if [ "$require" = --require-all ]; then echo "error: no ffaudio-*-$suffix in $in" >&2; exit 1; fi
        echo "note: no ffaudio-*-$suffix: the package has no $rid"
        continue
    fi
    sha256_check "$archive"
    mkdir -p "$work/$rid"
    case "$archive" in
        *.zip) unzip -q "$archive" -d "$work/$rid" ;;
        *)     tar -xf "$archive" -C "$work/$rid" ;;
    esac
    root=""
    for d in "$work/$rid"/ffaudio-*; do [ -d "$d" ] && root=$d; done
    [ -n "$root" ] || { echo "error: $archive has no ffaudio-* folder" >&2; exit 1; }
    dest="$out/runtimes/$rid/native"
    mkdir -p "$dest"
    case "$rid" in
        linux-x64|linux-arm64)
            for f in "$root"/lib/*.so.*; do
                n=$(basename "$f")
                case "$n" in *.so.*.*) continue ;; esac   # the fully versioned file: its soname link is taken
                cp -L "$f" "$dest/$n"
            done ;;
        win-x64)
            # An SDL2.dll that is sdl2-compat loads SDL3.dll with a plain LoadLibrary, which does not look in
            # runtimes/win-x64/native, and then waits on a message box: the archives before 4.1.0 have one (from 4.3
            # there is no SDL DLL at all: SDL3 is inside libffaudio.dll)
            # (grep without -q: -q would stop strings with SIGPIPE, which pipefail reads as "not found")
            if strings -a "$root/bin/SDL2.dll" 2>/dev/null | grep -x 'SDL3.dll' > /dev/null; then
                if [ "$require" = --require-all ]; then
                    echo "error: $(basename "$archive"): SDL2.dll is sdl2-compat, which can not work from a NuGet package" >&2
                    exit 1
                fi
                echo "note: $(basename "$archive"): SDL2.dll is sdl2-compat (it hangs a NuGet application): the package has no $rid"
                rmdir "$dest" "$(dirname "$dest")"
                continue
            fi
            cp "$root"/bin/*.dll "$dest/" ;;
        osx-*)
            command -v otool > /dev/null || { echo "error: the macOS archives need otool: run this on macOS" >&2; exit 1; }
            for f in "$root"/lib/*.dylib; do
                [ -L "$f" ] && continue
                id=$(otool -D "$f" | sed -n 2p)
                case "$id" in @rpath/*) ;; *) echo "error: $f is named '$id', not @rpath/..." >&2; exit 1 ;; esac
                cp "$f" "$dest/${id#@rpath/}"
            done ;;
    esac
    [ -f "$dest/$main" ] || { echo "error: $rid has no $main" >&2; exit 1; }
    mkdir -p "$out/licenses/$rid"
    cp -R "$root/share/licenses/." "$out/licenses/$rid/"
    cp "$root/README.txt" "$out/licenses/$rid/README.txt"
    echo "$rid: $(ls "$dest" | wc -l | tr -d ' ') libraries from $(basename "$archive")"
    staged=$((staged + 1))
done
[ $staged -gt 0 ] || { echo "error: no release archives in $in" >&2; exit 1; }
