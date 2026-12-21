#!/bin/bash
# Build and run the jomjol_wlan host unit tests (ASan + UBSan):
#  - host_header_allowed() and host_check_parse_list() (host_check.cpp, the Host header rules of basic_auth_host_ok());
#  - the unconfirmed WiFi settings marker and decisions (wlan_confirm.cpp, pure, no ESP-IDF).
# Usage: code/components/jomjol_wlan/test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$CXX $FLAGS -fno-exceptions -fno-rtti -I"$SRC" "$SRC/host_check.cpp" "$HERE/test_host_check.cpp" -o "$OUT/test_host_check"
"$OUT/test_host_check"
$CXX $FLAGS -I"$SRC" "$SRC/wlan_confirm.cpp" "$HERE/test_wlan_confirm.cpp" -o "$OUT/test_wlan_confirm"
"$OUT/test_wlan_confirm"
