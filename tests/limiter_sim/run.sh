#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Builds and runs the limiter simulator on the host (no Windows, no GPU).
#   sh tests/limiter_sim/run.sh [limiter.cpp] [frames] [seeds]
# The first argument picks the limiter source (default src/dll/limiter.cpp),
# e.g. a copy from `git show HEAD:src/dll/limiter.cpp` for an A/B.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
src=${1:-$root/src/dll/limiter.cpp}
out=${TMPDIR:-/tmp}/tessera_limiter_sim
cxx=${CXX:-clang++}
"$cxx" -std=c++20 -O2 -I"$here/shim" -I"$root/src/dll" "$here/sim.cpp" "$src" -o "$out"
"$out" "${2:-4800}" "${3:-5}"
