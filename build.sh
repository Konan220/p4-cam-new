#!/bin/bash
# ESP_P4_CAT build/flash wrapper for macOS (bash 3.2 compatible).
# Reproduces the known-good environment:
#   IDF_PATH=/Users/a1/dev/espidf/v6.0.2/esp-idf
#   IDF_PYTHON_ENV_PATH = the interpreter recorded in build/CMakeCache.txt
#
# Usage:
#   ./build.sh build
#   ./build.sh -p /dev/tty.usbmodem1101 flash
#   ./build.sh menuconfig
set -e

PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"
CACHE_FILE="${PROJECT_DIR}/build/CMakeCache.txt"
IDF_DIR="${IDF_PATH:-${HOME}/dev/espidf/v6.0.2/esp-idf}"
DEFAULT_PY_ENV="${HOME}/.espressif/python_env/idf6.0_py3.12_env"

# Prefer the interpreter that actually configured the existing build tree.
CACHE_PY=""
if [ -f "${CACHE_FILE}" ]; then
  CACHE_PY="$(grep -E '^PYTHON:(UNINITIALIZED|FILEPATH|STRING)=' "${CACHE_FILE}" | head -n 1 | cut -d= -f2-)"
fi
PYTHON="${CACHE_PY:-${DEFAULT_PY_ENV}/bin/python}"

case "${PYTHON}" in
  */bin/python|*/bin/python3) PY_ENV="${PYTHON%/bin/*}" ;;
  *)
    printf 'ERROR: unexpected python path: %s\n' "${PYTHON}" >&2
    exit 1
    ;;
esac

if [ ! -x "${PYTHON}" ]; then
  printf 'ERROR: python not found: %s\n' "${PYTHON}" >&2
  exit 1
fi
if [ ! -f "${IDF_DIR}/tools/idf.py" ]; then
  printf 'ERROR: idf.py not found under: %s\n' "${IDF_DIR}" >&2
  exit 1
fi

# Clear inherited EIM/tools-venv hints so export.sh computes a clean PATH.
unset IDF_TOOLS_PATH
unset IDF_PYTHON_ENV_PATH

export IDF_PATH="${IDF_DIR}"
. "${IDF_DIR}/export.sh" >/dev/null

# Pin the environment that configured the build directory.
export IDF_PYTHON_ENV_PATH="${PY_ENV}"

cd "${PROJECT_DIR}"
exec "${PYTHON}" "${IDF_DIR}/tools/idf.py" "$@"
