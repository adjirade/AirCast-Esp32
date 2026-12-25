#!/usr/bin/env bash
# ESP-IDF environment for this project ONLY. Nothing is installed outside the
# project folder.
#
# Layout (inside the repo, gitignored through `.tools/`):
#   .tools/esp-idf-v6.1                    ESP-IDF v6.1.1
#   .tools/espressif                       idf_tools.py installed toolchains
#   .tools/chrome-test                     headless Chrome for UI screenshots
#
# usage:  source tools/idf/env.sh
#         idf build          # or: flame, see tools/idf/build.sh

PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
TOOLS_ROOT="$PROJECT_ROOT/.tools"

# Shell and PATH need POSIX paths (/d/...), a drive letter inside PATH would be
# split at its colon. ESP-IDF, Python and CMake get native paths (D:/...).
TOOLS_WIN="$(cygpath -m "$TOOLS_ROOT" 2>/dev/null || echo "$TOOLS_ROOT")"

export IDF_PATH="$TOOLS_WIN/esp-idf-v6.1"
export IDF_TOOLS_PATH="${IDF_TOOLS_PATH:-$TOOLS_WIN/espressif}"
export ESP_ROM_ELF_DIR="$IDF_TOOLS_PATH/tools/esp-rom-elfs/20260528/esp-rom-elfs"
export IDF_PYTHON_ENV_PATH="$IDF_TOOLS_PATH/python_env/idf6.1_py3.15_env"
export ESP_IDF_VERSION="6.1.1"

# Full toolchain on PATH (the Windows extract of xtensa-esp-elf is patched,
# see tools/idf/README.md).
PY_ENV_POSIX="$TOOLS_ROOT/espressif/python_env/idf6.1_py3.15_env"
XTENSA="$TOOLS_ROOT/espressif/tools/xtensa-esp-elf/esp-15.2.0_20251204/xtensa-esp-elf/bin"
export PATH="$PY_ENV_POSIX/Scripts:$XTENSA:$TOOLS_ROOT/espressif/tools/cmake/4.0.3/bin:$TOOLS_ROOT/espressif/tools/ninja/1.12.1:$TOOLS_ROOT/espressif/tools/idf-exe/1.0.3:$TOOLS_ROOT/espressif/tools/ccache/4.12.1:$PATH"

# ESP-IDF refuses to run from Git Bash / MSYS: the wrapper clears MSYSTEM.
idf() {
    python_exe="$PY_ENV_POSIX/Scripts/python.exe"
    if [ ! -x "$python_exe" ]; then python_exe=python; fi
    (cd "$PROJECT_ROOT" && "$python_exe" "$PROJECT_ROOT/tools/idf/run_idf.py" "$@")
}

export -f idf 2>/dev/null || true
