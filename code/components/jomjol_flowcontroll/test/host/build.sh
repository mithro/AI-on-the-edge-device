#!/bin/bash
# Build and run the jomjol_flowcontroll host unit tests (ASan + UBSan): flow_card_gate.cpp (card state of the flow
# endpoints from the boot card flags, their 503 text, the /doinit and /flow_start refusal on any critical boot error,
# /editflow tasks that need a usable card, request path without query; pure, no ESP-IDF) and prevalue_age.cpp (age
# decision for a saved prevalue: only with a set clock; round time; saved-time parse with its offset; pure).
# Usage: code/components/jomjol_flowcontroll/test/host/build.sh [output-dir]
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC=$(cd "$HERE/../.." && pwd)
OUT=${1:-$HERE/build}
mkdir -p "$OUT"
CXX=${CXX:-g++}
FLAGS="-std=c++17 -O1 -g -Wall -Wextra -Werror -fsanitize=address,undefined -fno-sanitize-recover=all"
$CXX $FLAGS -fno-exceptions -fno-rtti -I"$SRC" "$SRC/flow_card_gate.cpp" "$HERE/test_flow_card_gate.cpp" -o "$OUT/test_flow_card_gate"
"$OUT/test_flow_card_gate"
$CXX $FLAGS -fno-exceptions -fno-rtti -I"$SRC" "$SRC/prevalue_age.cpp" "$HERE/test_prevalue_age.cpp" -o "$OUT/test_prevalue_age"
"$OUT/test_prevalue_age"
