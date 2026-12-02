#!/bin/bash
# Run every suite of the trees made by build_all.sh: release, ASan and TSan (SDL3, the system's), the sdl2 tree on a
# real SDL2 (FFAUDIO_SDL2_LIB, default ~/.local/opt/sdl2-2.30/lib; the system's SDL2 may be sdl2-compat, which is
# SDL3 underneath) and on the system's SDL2, and the app tree (no SDL) on the application output.
#   run_all.sh <root> [tree...]
# Prints the ctest totals and the number of sanitizer reports per run; the logs stay in <root>/<tree>/*.log.
# Exit status: 0 when everything passed without a sanitizer report.
set -uo pipefail
root=${1:?usage: run_all.sh <root> [tree...]}
shift
trees=("$@")
[ ${#trees[@]} -eq 0 ] && trees=(release asan tsan)
real=${FFAUDIO_SDL2_LIB:-$HOME/.local/opt/sdl2-2.30/lib}
jobs=${FFAUDIO_TEST_JOBS:-3}
status=0

summary() { # log label
    local reports
    reports=$(grep -c "WARNING: ThreadSanitizer\|ERROR: AddressSanitizer\|ERROR: LeakSanitizer\|runtime error:" "$1")
    echo "$2: $(grep 'tests passed' "$1" || echo 'no result'), $reports sanitizer reports"
    grep -E "\*\*\*|Failed|Timeout" "$1" | grep -v "^ *0 " || true
    if ! grep -q "100% tests passed" "$1" || [ "$reports" != 0 ]; then return 1; fi
}

for t in "${trees[@]}"; do
    [ -d "$root/$t" ] || { echo "$t: no tree at $root/$t" >&2; status=1; continue; }
    (cd "$root/$t" && ctest -j"$jobs" --output-on-failure > sdl3.log 2>&1)
    summary "$root/$t/sdl3.log" "$t, SDL3" || status=1
done
if [ -d "$root/sdl2" ]; then
    if [ -d "$real" ]; then
        (cd "$root/sdl2" && LD_LIBRARY_PATH=$real ctest -j"$jobs" --output-on-failure > real_sdl2.log 2>&1)
        summary "$root/sdl2/real_sdl2.log" "sdl2, real SDL2" || status=1
    else
        echo "no real SDL2 at $real (set FFAUDIO_SDL2_LIB); skipping that run" >&2
        status=1
    fi
    (cd "$root/sdl2" && ctest -j"$jobs" --output-on-failure > system_sdl2.log 2>&1)
    summary "$root/sdl2/system_sdl2.log" "sdl2, system SDL2" || status=1
fi
# The tree without SDL (build_all.sh app): every suite on the application output
if [ -d "$root/app" ]; then
    (cd "$root/app" && ctest -j"$jobs" --output-on-failure > application.log 2>&1)
    summary "$root/app/application.log" "app, application output" || status=1
fi
exit $status
