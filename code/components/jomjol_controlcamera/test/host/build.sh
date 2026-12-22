#!/bin/bash
# Build and run the jomjol_controlcamera host unit tests (ASan + UBSan): camera_wake_check.cpp (idle mode and camera
# clock settings and defaults, settle time, light wake check verdicts with the OV2640 register map, reboot-loop guard;
# pure, no ESP-IDF).
# Usage: code/components/jomjol_controlcamera/test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$CXX $FLAGS -fno-exceptions -fno-rtti -I"$SRC" "$SRC/camera_wake_check.cpp" "$HERE/test_camera_wake_check.cpp" -o "$OUT/test_camera_wake_check"
"$OUT/test_camera_wake_check"
