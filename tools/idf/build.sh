#!/bin/bash
# Build the firmware with plain ESP-IDF 5.3.1 (no PlatformIO), offline from the component registry.
# Usage: IDF_PATH=/path/to/esp-idf tools/idf/build.sh [build-dir]
set -e
HERE=$(cd "$(dirname "$0")/../.." && pwd)
if [ -z "${IDF_PATH:-}" ]; then
    echo "error: IDF_PATH is not set. Set it to an ESP-IDF 5.3.1 checkout, e.g." >&2
    echo "  IDF_PATH=\$HOME/esp/esp-idf $0 ${1:-[build-dir]}" >&2
    exit 1
fi
if [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "error: IDF_PATH=$IDF_PATH has no export.sh (not an ESP-IDF checkout?)" >&2
    exit 1
fi
export AIOTE_IDF_BUILD=1 IDF_PYTHON_CHECK_CONSTRAINTS=no IDF_COMPONENT_MANAGER=0
source "$IDF_PATH/export.sh" > /dev/null
cd "$HERE/code"
idf.py -B "${1:-$HERE/build}" build
