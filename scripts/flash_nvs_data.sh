#!/bin/bash
# Writes nvs_data.csv to the device's nvs partition. This replaces the whole
# partition, so order_counter etc. reset to the CSV's values.
#
# Usage: scripts/flash_nvs_data.sh [port]
#   port defaults to idf.port in .vscode/settings.json. IDF_PATH and
#   IDF_PYTHON default to the selected EIM install (~/.espressif/tools/eim_idf.json).
set -euo pipefail

DIR="$( cd "$( dirname "${BASH_SOURCE[0]}" )" >/dev/null 2>&1 && pwd )"
ROOT="$DIR/.."
EIM_JSON="$HOME/.espressif/tools/eim_idf.json"

eim_field() {
  /usr/bin/python3 -c '
import json, sys
config = json.load(open(sys.argv[1]))
install = next(i for i in config["idfInstalled"] if i["id"] == config["idfSelectedId"])
print(install[sys.argv[2]])
' "$EIM_JSON" "$1"
}

if [ -z "${IDF_PATH:-}" ] || [ -z "${IDF_PYTHON:-}" ]; then
  if [ ! -f "$EIM_JSON" ]; then
    echo "Set IDF_PATH and IDF_PYTHON, or install ESP-IDF with EIM." >&2
    exit 1
  fi
  IDF_PATH="${IDF_PATH:-$(eim_field path)}"
  IDF_PYTHON="${IDF_PYTHON:-$(eim_field python)}"
fi
export IDF_PATH

PORT="${1:-$(sed -n 's/.*"idf\.port": *"\([^"]*\)".*/\1/p' "$ROOT/.vscode/settings.json")}"
if [ -z "$PORT" ]; then
  echo "No port given and no idf.port in .vscode/settings.json." >&2
  exit 1
fi
if [ ! -e "$PORT" ]; then
  echo "Port $PORT not found. Connected boards:" >&2
  ls /dev/tty.usbmodem* >&2 2>/dev/null || echo "  (none)" >&2
  exit 1
fi

TEMP_DIR=$(mktemp -d)
trap 'rm -rf "$TEMP_DIR"' EXIT
NVS_BIN="$TEMP_DIR/nvs_data.bin"

"$IDF_PYTHON" -m esp_idf_nvs_partition_gen generate --version 2 "$ROOT/nvs_data.csv" "$NVS_BIN" 0x3000
"$IDF_PYTHON" "$IDF_PATH/components/partition_table/parttool.py" --port "$PORT" \
  write_partition --partition-name=nvs --input "$NVS_BIN"
