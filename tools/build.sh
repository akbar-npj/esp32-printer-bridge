#!/bin/sh
# Build the bridge firmware. Requires ESP-IDF at ~/esp/esp-idf (see README.md).
#
# The IDF python environment was created with Python 3.11; the system python3
# on this machine is 3.15, which IDF 5.5 does not support, so pin PATH first.
set -e

IDF_PATH="${IDF_PATH:-$HOME/esp/esp-idf}"
PYENV_PY="${PYENV_PY:-$HOME/.pyenv/versions/3.11.10/bin}"

[ -d "$IDF_PATH" ] || { echo "ESP-IDF not found at $IDF_PATH" >&2; exit 1; }
export PATH="$PYENV_PY:$PATH"

# shellcheck disable=SC1091
. "$IDF_PATH/export.sh" >/dev/null

cd "$(dirname "$0")/.."
exec idf.py build "$@"
