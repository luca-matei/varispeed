#!/bin/bash
# Builds and runs the engine simulation test on Linux or macOS (no Windows needed).
set -euo pipefail
cd "$(dirname "$0")/../.."
LSR=third_party/libsamplerate
mkdir -p build
c++ -std=c++17 -O2 -Wall -Wextra -DHAVE_CONFIG_H -I$LSR -c windows/core/VSCore.cpp -o build/VSCore.o
c++ -std=c++17 -O2 -Wall -Wextra -DHAVE_CONFIG_H -I$LSR -c windows/core/VSRecorder.cpp -o build/VSRecorder.o
for f in samplerate src_linear src_sinc src_zoh; do cc -O2 -DHAVE_CONFIG_H -I$LSR -c $LSR/$f.c -o build/lsr_$f.o; done
c++ -std=c++17 -O2 -Wall -Wextra windows/tests/core_test.cpp build/VSCore.o build/VSRecorder.o build/lsr_*.o -o build/vs_core_test -lpthread
build/vs_core_test
