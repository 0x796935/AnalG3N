#!/usr/bin/env bash
# Double-click launcher for macOS Finder
cd "$(dirname "$0")"
./install.sh "$@" || true
echo ""
read -r -p "Press Enter to close..." _
