#!/usr/bin/env bash
# Doppelklick-Wartungsmenü für macOS Finder:
#   [1] Uninstall  |  [2] Reinstall / Repair  |  [3] Notfall-Backup-Restore  |  [4] Status
cd "$(dirname "$0")"
if [ $# -eq 0 ]; then
    ./install.sh --menu || true
else
    ./install.sh "$@" || true
fi
echo ""
read -r -p "Drücke Enter zum Schließen..." _
