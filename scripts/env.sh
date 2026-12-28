# shellcheck shell=bash
# Use the active ESP-IDF installation or load it from IDF_PATH.
if ! command -v idf.py >/dev/null 2>&1; then
  : "${IDF_PATH:?Set IDF_PATH to your ESP-IDF v6.0.1 installation}"
  source "$IDF_PATH/export.sh" >/dev/null
fi
