#!/usr/bin/env bash
# AnalG3N - One-Click Permanent Analog FPV & QoL Installer (macOS / Linux)
# https://codeberg.org/yi5/AnalG3N (based on OpenDJI)
set -euo pipefail
cd "$(dirname "$0")"

export PATH="$PWD/platform-tools:/opt/homebrew/bin:/usr/local/bin:$HOME/Library/Android/sdk/platform-tools:$HOME/Android/Sdk/platform-tools:$PATH"
export DYLD_LIBRARY_PATH="/opt/homebrew/lib:/usr/local/lib:${DYLD_LIBRARY_PATH:-}"

PYTHON="python3"
if [ -x ".venv/bin/python3" ]; then
    PYTHON=".venv/bin/python3"
elif ! command -v "$PYTHON" >/dev/null 2>&1; then
    echo "[FAIL] python3 was not found."
    if [ "$(uname -s)" = "Darwin" ]; then
        echo "       Install Python 3: brew install python3  (or https://www.python.org/downloads/)"
    else
        echo "       Install Python 3: sudo apt install python3 python3-venv python3-pip"
    fi
    exit 1
fi

"$PYTHON" installer.py "$@"
