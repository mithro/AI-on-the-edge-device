#!/bin/bash
# Build the firmware with plain ESP-IDF 5.3.1 (no PlatformIO), offline from the component registry.
# Usage: tools/idf/build.sh [build-dir]
set -e
HERE=$(cd "$(dirname "$0")/../.." && pwd)
export AIOTE_IDF_BUILD=1 IDF_PYTHON_CHECK_CONSTRAINTS=no IDF_COMPONENT_MANAGER=0
source "${IDF_PATH:-/home/user/fw/esp-idf}/export.sh" > /dev/null
cd "$HERE/code"
idf.py -B "${1:-$HERE/build}" build
