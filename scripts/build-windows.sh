#!/bin/sh
# Cross-build muliemu.exe for 64-bit Windows from Linux.
#
# Toolchain selection:
#   1. MinGW-w64 (x86_64-w64-mingw32-g++)          -> native cross build
#   2. Zig (zig cc/c++ --target=x86_64-windows-gnu) -> no extra system deps
#
# Set ZIG=/path/to/zig if zig is not on $PATH.  For the pip package
# (`pip install ziglang`) the binary lives inside site-packages; point ZIG at it.
set -eu

cd "$(dirname "$0")/.."
BUILD=build-win

if command -v x86_64-w64-mingw32-g++ >/dev/null 2>&1; then
  echo "using MinGW-w64"
  cmake -S . -B "$BUILD" \
    -DCMAKE_TOOLCHAIN_FILE=cmake/toolchain-mingw-w64.cmake \
    -DCMAKE_BUILD_TYPE=Release
elif [ -n "${ZIG:-}" ] || command -v zig >/dev/null 2>&1; then
  ZIG=${ZIG:-$(command -v zig)}
  WRAP="$BUILD/zigwrap"
  mkdir -p "$WRAP"
  printf '#!/bin/sh\nexec "%s" cc --target=x86_64-windows-gnu "$@"\n' "$ZIG" > "$WRAP/cc"
  printf '#!/bin/sh\nexec "%s" c++ --target=x86_64-windows-gnu "$@"\n' "$ZIG" > "$WRAP/cxx"
  chmod +x "$WRAP/cc" "$WRAP/cxx"
  echo "using Zig: $ZIG"
  cmake -S . -B "$BUILD" \
    -DCMAKE_SYSTEM_NAME=Windows \
    -DCMAKE_C_COMPILER="$PWD/$WRAP/cc" \
    -DCMAKE_CXX_COMPILER="$PWD/$WRAP/cxx" \
    -DCMAKE_BUILD_TYPE=Release
else
  echo "error: no Windows toolchain found." >&2
  echo "Install mingw-w64, or set ZIG=/path/to/zig and re-run." >&2
  exit 1
fi

cmake --build "$BUILD" -j
ls -l "$BUILD/muliemu.exe"
