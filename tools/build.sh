#!/bin/sh
# Builds Project Dark Moon with the private toolchain in _toolchain (which is not part of a release).
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
TC="$ROOT/_toolchain"
PATH="$(echo "$TC"/llvm-mingw-*)/bin:$(echo "$TC"/cmake-*)/bin:$TC:$PATH"
export PATH
if [ ! -f "$ROOT/build/build.ninja" ]; then
    cmake -S "$ROOT" -B "$ROOT/build" -G Ninja -DCMAKE_BUILD_TYPE="${1:-Release}" -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++ \
        -DCMAKE_RC_COMPILER=llvm-windres -DCMAKE_CXX_SCAN_FOR_MODULES=OFF || exit 1
fi
cmake --build "$ROOT/build" || exit 1
# The program lives at the top of the project, with its data next to it.
cp "$ROOT/build/ProjectDarkMoon.exe" "$ROOT/ProjectDarkMoon.exe"
