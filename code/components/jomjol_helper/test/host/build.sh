#!/bin/bash
# Build and run the jomjol_helper host unit tests (ASan + UBSan): file_copy.cpp (CopyFile, CopyFileReplace,
# RenameFile on a POSIX host, with rename() injected to act like FatFS or a rename across mount points) and
# wlan_secret_path.cpp (linked, used by the copy functions). Pure, no ESP-IDF.
# Usage: code/components/jomjol_helper/test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$CXX $FLAGS -fno-exceptions -fno-rtti -I"$SRC" "$SRC/file_copy.cpp" "$SRC/wlan_secret_path.cpp" \
    "$HERE/test_file_copy.cpp" -o "$OUT/test_file_copy"
"$OUT/test_file_copy"
