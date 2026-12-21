#!/bin/bash
# Build and run the jomjol_storage host unit tests (ASan + UBSan).
# Usage: test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-sanitize-recover=all -pthread"
# Writers and manifest parser.
$CXX $FLAGS -I"$SRC" -I"$HERE" \
    "$SRC/prealloc_text.cpp" "$SRC/prealloc_image.cpp" "$SRC/manifest.cpp" \
    "$HERE/test_storage.cpp" -o "$OUT/test_storage"
# storage_service.cpp against fake FreeRTOS / card / clock (test/host/fake).
$CXX $FLAGS -DSTORAGE_HOST_TEST -I"$SRC" -I"$HERE" -I"$HERE/fake" \
    "$SRC/prealloc_text.cpp" "$SRC/prealloc_image.cpp" "$SRC/manifest.cpp" \
    "$SRC/storage_service.cpp" "$HERE/test_service.cpp" -o "$OUT/test_service"
"$OUT/test_storage"
"$OUT/test_service"
