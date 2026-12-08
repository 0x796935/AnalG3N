#!/usr/bin/env bash
# Doppelklick-Starter für macOS Finder
cd "$(dirname "$0")"
./install.sh "$@" || true
echo ""
read -r -p "Drücke Enter zum Schließen..." _
