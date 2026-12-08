#!/usr/bin/env bash
# Double-click maintenance & recovery menu for macOS Finder:
#   [1] Uninstall  |  [2] Reinstall / Repair  |  [3] Emergency Backup Restore  |  [4] Status
cd "$(dirname "$0")"
if [ $# -eq 0 ]; then
    ./install.sh --menu || true
else
    ./install.sh "$@" || true
fi
echo ""
read -r -p "Press Enter to close..." _
