#!/bin/sh
# Flash the bridge and open the serial monitor.
#
#   tools/flash.sh            # /dev/ttyUSB0
#   tools/flash.sh /dev/ttyACM0
set -e

PORT="${1:-/dev/ttyUSB0}"
IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
PYENV_PY="${PYENV_PY:-$HOME/.pyenv/versions/3.11.10/bin}"

[ -d "$IDF_PATH" ] || { echo "ESP-IDF not found at $IDF_PATH" >&2; exit 1; }
export PATH="$PYENV_PY:$PATH"

# shellcheck disable=SC1091
. "$IDF_PATH/export.sh" >/dev/null

cd "$(dirname "$0")/.."
exec idf.py -p "$PORT" flash monitor
