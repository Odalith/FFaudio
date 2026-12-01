#!/bin/bash
# Prints every thread's backtrace from the core dumps a test run left (Linux CI, after a failure):
#   ci_backtraces.sh <build-dir> <core-dir>
# The test step sets kernel.core_pattern to <core-dir>/core.%e.%p and ulimit -c unlimited first. The test
# programs are not stripped, so even a Release build shows function names (without line numbers).
build=${1:?usage: ci_backtraces.sh <build-dir> <core-dir>}
dir=${2:?usage: ci_backtraces.sh <build-dir> <core-dir>}
shopt -s nullglob
cores=("$dir"/core.*)
if [ ${#cores[@]} -eq 0 ]; then
    echo "no core dumps in $dir"
    exit 0
fi
command -v gdb > /dev/null || sudo apt-get install -y -qq --no-install-recommends gdb > /dev/null
for core in "${cores[@]}"; do
    name=$(basename "$core")
    exe=${name#core.}
    exe=${exe%.*}                                   # %e: the program's name (at most 15 characters)
    bin=$(find "$build" -maxdepth 1 -type f -perm -u+x -name "$exe*" | head -1)
    echo "== $name: $bin"
    [ -n "$bin" ] || { echo "(no such program in $build)"; continue; }
    gdb -q -batch -ex "info sharedlibrary" -ex "thread apply all bt" "$bin" "$core" 2>&1 | grep -v '^\[New LWP'
done
