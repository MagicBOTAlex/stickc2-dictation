#!/usr/bin/env bash
# Wrapper around idf.py for this machine. The ESP-IDF 6.0.1 source and Xtensa
# toolchain come from the existing PlatformIO packages; the Python environment
# is the isolated ESP-IDF venv. Override any path through the environment.
set -euo pipefail

PIO_PACKAGES="${PIO_PACKAGES:-/home/botmain/.platformio/packages}"
export IDF_PATH="${IDF_PATH:-$PIO_PACKAGES/framework-espidf}"
export IDF_PYTHON_ENV_PATH="${IDF_PYTHON_ENV_PATH:-/home/botmain/.local/share/esp-idf-venv}"
export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-/home/botmain/.espressif}"
export ESP_IDF_VERSION="${ESP_IDF_VERSION:-6.0.1}"
export ESP_ROM_ELF_DIR="${ESP_ROM_ELF_DIR:-$PIO_PACKAGES/tool-esp-rom-elfs/}"

export PATH="$PIO_PACKAGES/toolchain-xtensa-esp-elf/bin:$PIO_PACKAGES/tool-esptoolpy:$PIO_PACKAGES/tool-cmake/bin:$PIO_PACKAGES/tool-ninja/bin:$PIO_PACKAGES/tool-esp-rom-elfs:$IDF_PYTHON_ENV_PATH/bin:$PATH"

exec "$IDF_PYTHON_ENV_PATH/bin/python" "$IDF_PATH/tools/idf.py" "$@"
