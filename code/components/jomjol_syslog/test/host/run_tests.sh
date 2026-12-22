#!/bin/bash
# Host unit tests for the pure parts of jomjol_syslog (formatting, config parsing, log ring,
# rate limit, send retries: send_retry.h).
# Usage: code/components/jomjol_syslog/test/host/run_tests.sh
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
SRC="$HERE/../.."
OUT=$(mktemp -d)
trap 'rm -rf "$OUT"' EXIT
g++ -std=c++17 -Wall -Wextra -Werror -g -O1 -fsanitize=address,undefined -fno-sanitize-recover=all \
    -I"$SRC" "$HERE/test_syslog.cpp" "$SRC/syslog_format.cpp" "$SRC/log_ring.cpp" -o "$OUT/test_syslog"
TZ=UTC "$OUT/test_syslog"
