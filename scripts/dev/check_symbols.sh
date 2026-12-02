#!/bin/bash
# Compare the functions a built libffaudio exports with abi/ffaudio.symbols: check_symbols.sh <libffaudio.so> [--update]
# Every change to the public API changes this list on purpose; --update rewrites it from the library.
set -euo pipefail
export LC_ALL=C   # one sort order everywhere (some locales ignore "_" when sorting)
src=$(cd "$(dirname "$0")/../.." && pwd)
lib=${1:?usage: check_symbols.sh <libffaudio.so|.dll> [--update]}
list="$src/abi/ffaudio.symbols"
case "$lib" in
    *.dll)   symbols=$(objdump -p "$lib" | awk '/\[Ordinal\/Name Pointer\] Table/ { on = 1; next } on && NF == 0 { on = 0 }
                                                 on && /\[ *[0-9]+\]/ { print $NF }' | tr -d '\r' | sort) ;;
    *.dylib) symbols=$(nm -gU "$lib" | awk '$2 == "T" { sub(/^_/, "", $3); print $3 }' | sort) ;;
    *)       symbols=$(nm -D --defined-only "$lib" | awk '$2 == "T" { print $3 }' | sort) ;;
esac
if [ "${2:-}" = --update ]; then
    mkdir -p "$src/abi"
    echo "$symbols" > "$list"
    echo "abi/ffaudio.symbols: $(wc -l < "$list") functions"
    exit 0
fi
# The list without CR: a Windows checkout (core.autocrlf) gives it CRLF line ends
expected=$(tr -d '\r' < "$list")
if ! diff <(echo "$symbols") <(echo "$expected") > /dev/null; then
    echo "Exported functions differ from abi/ffaudio.symbols (< built library, > list):" >&2
    diff <(echo "$symbols") <(echo "$expected") >&2 || true
    echo "If the API change is intended: scripts/dev/check_symbols.sh <lib> --update" >&2
    exit 1
fi
echo "exports match abi/ffaudio.symbols ($(echo "$symbols" | wc -l) functions)"
