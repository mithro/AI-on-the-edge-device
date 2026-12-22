#!/bin/bash
# Build and run the jomjol_image_proc host unit tests (ASan + UBSan): who owns which image buffer and the shared PSRAM
# region through a reading round. CImageBasis.cpp, jomjol_helper/psram.cpp and make_stb.cpp (the real stb decoder and
# encoder, STBI_MALLOC / STBI_FREE into psram.cpp) against fake heap_caps_* that count every allocation and free, a
# fake current task and a fake card log (test/host/fake). No ESP-IDF.
# Usage: code/components/jomjol_image_proc/test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
HELPER=$(cd "$SRC/../jomjol_helper" && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
SAN="-fsanitize=address,undefined -fno-sanitize-recover=all"
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror $SAN -pthread"
# The fakes first: they stand in for jomjol_helper/Helper.h and the ESP-IDF headers
INC="-I$HERE/fake -I$HELPER -I$SRC -DBOARD_ESP32CAM_AITHINKER"
# stb itself (third-party, unchanged): built without -Werror and without UBSan (its JPEG writer shifts negative values)
$CXX -std=c++17 -O1 -g -w -fsanitize=address $INC -c "$SRC/make_stb.cpp" -o "$OUT/make_stb.o"
# CImageBasis.cpp: crop_image() (stock, unchanged) compares int with unsigned
$CXX $FLAGS -Wno-sign-compare $INC -c "$SRC/CImageBasis.cpp" -o "$OUT/CImageBasis.o"
$CXX $FLAGS $INC -c "$HELPER/psram.cpp" -o "$OUT/psram.o"
$CXX $FLAGS $INC "$HERE/test_image_psram.cpp" "$OUT/CImageBasis.o" "$OUT/psram.o" "$OUT/make_stb.o" \
    -o "$OUT/test_image_psram"
"$OUT/test_image_psram"
