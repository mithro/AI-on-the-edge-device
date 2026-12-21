#!/bin/bash
# Build and run the jomjol_fileserver_ota host unit tests (ASan + UBSan): isWlanSecretFile(),
# server_path_protected() and the read rules (server_path_read_refused / _sensitive), linked with the
# real storage_path_protected() (storage_service). The Host header rules: jomjol_wlan/test/host.
# Usage: test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
COMP=$(cd "$SRC/.." && pwd)
STORAGE="$COMP/jomjol_storage"
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fno-exceptions -fno-rtti -fsanitize=address,undefined -fno-sanitize-recover=all -pthread"
$CXX $FLAGS -DSTORAGE_HOST_TEST -I"$SRC" -I"$COMP/jomjol_helper" -I"$STORAGE" -I"$STORAGE/test/host" \
    -I"$STORAGE/test/host/fake" \
    "$SRC/server_path.cpp" "$COMP/jomjol_helper/wlan_secret_path.cpp" \
    "$STORAGE/prealloc_text.cpp" "$STORAGE/prealloc_image.cpp" "$STORAGE/manifest.cpp" \
    "$STORAGE/storage_service.cpp" "$HERE/fake_storage.cpp" "$HERE/test_server_path.cpp" \
    -o "$OUT/test_server_path"
"$OUT/test_server_path"
