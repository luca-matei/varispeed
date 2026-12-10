#!/bin/bash
# Cross-builds Varispeed for Windows (x64) from Linux or macOS with MinGW-w64.
#   Ubuntu/Debian: sudo apt install g++-mingw-w64-x86-64 cmake
#   macOS:         brew install mingw-w64 cmake
# Output: build/windows-mingw/{VarispeedASIO.dll, Varispeed.exe, vsasiohost.exe, vs_core_test.exe}
set -euo pipefail
cd "$(dirname "$0")/.."
TOOLCHAIN=build/mingw-toolchain.cmake
mkdir -p build
cat > "$TOOLCHAIN" <<'EOF'
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)
set(CMAKE_C_COMPILER x86_64-w64-mingw32-gcc-posix)
set(CMAKE_CXX_COMPILER x86_64-w64-mingw32-g++-posix)
set(CMAKE_RC_COMPILER x86_64-w64-mingw32-windres)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
EOF
# Homebrew and some distros only ship the plain names (already posix-threaded).
if ! command -v x86_64-w64-mingw32-g++-posix >/dev/null; then
  sed -i.bak 's/-posix)/)/' "$TOOLCHAIN"
fi
cmake -S windows -B build/windows-mingw -DCMAKE_TOOLCHAIN_FILE="$PWD/$TOOLCHAIN" -DCMAKE_BUILD_TYPE=Release
cmake --build build/windows-mingw -j"$(nproc 2>/dev/null || sysctl -n hw.ncpu)"
echo "Built: build/windows-mingw/VarispeedASIO.dll and Varispeed.exe"
