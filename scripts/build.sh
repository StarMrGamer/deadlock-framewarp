#!/usr/bin/env bash
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CC="${CC:-x86_64-w64-mingw32-gcc}"
CXX="${CXX:-x86_64-w64-mingw32-g++}"
BUILD="$ROOT/build"
DIST="$ROOT/dist"

if ! command -v "$CXX" >/dev/null 2>&1; then
  echo "error: $CXX not found (install mingw-w64)" >&2
  exit 1
fi

mkdir -p "$BUILD" "$DIST"

CFLAGS=(-O2 -D_WIN32_WINNT=0x0A00
  -I"$ROOT/third_party/minhook/include"
  -I"$ROOT/third_party/minhook/src")

OBJS=()
for src in \
  "$ROOT/third_party/minhook/src/buffer.c" \
  "$ROOT/third_party/minhook/src/hook.c" \
  "$ROOT/third_party/minhook/src/trampoline.c" \
  "$ROOT/third_party/minhook/src/hde/hde32.c" \
  "$ROOT/third_party/minhook/src/hde/hde64.c"; do
  obj="$BUILD/$(basename "${src%.c}").o"
  "$CC" "${CFLAGS[@]}" -c "$src" -o "$obj"
  OBJS+=("$obj")
done

"$CXX" -std=c++17 -O2 -shared \
  -static -static-libgcc -static-libstdc++ \
  -D_WIN32_WINNT=0x0A00 \
  -I"$ROOT/include" \
  -I"$ROOT/third_party/minhook/include" \
  "${OBJS[@]}" "$ROOT/src/framewarp.cpp" \
  -o "$DIST/framewarp.asi" \
  -luser32

# The game folder has no mingw runtime DLLs, so depending on one means the plugin silently fails to load.
if "${CXX%-g++}-objdump" -p "$DIST/framewarp.asi" | grep -E 'DLL Name: lib(winpthread|gcc|stdc\+\+)'; then
  echo "error: framewarp.asi depends on a mingw runtime DLL" >&2
  exit 1
fi

echo "built: $DIST/framewarp.asi"
