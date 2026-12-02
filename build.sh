#!/usr/bin/env bash
# Builds native/superclip.dll with zig (x86_64-windows-gnu); same flags as the official public build.
# Needs zig 0.15 on PATH or ZIG=/path/to/zig. Licence: see LICENSE (building for your own private use only).
set -euo pipefail
cd "$(dirname "$(readlink -f "$0")")"
ZIG=${ZIG:-zig}
export ZIG_GLOBAL_CACHE_DIR=$PWD/build/zig-cache ZIG_LOCAL_CACHE_DIR=$PWD/build/zig-cache
mkdir -p build native
"$ZIG" c++ -target x86_64-windows-gnu -std=c++23 -O2 -Wall -Wextra -DSWOFTY_PUBLIC -Iinclude -Isrc -shared -s \
    -o native/superclip.dll src/*.cpp -lshell32 -luser32 -lgdi32 -lwinmm
rm -f native/*.lib native/*.pdb
echo "built native/superclip.dll"
