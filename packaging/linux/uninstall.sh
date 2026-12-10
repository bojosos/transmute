#!/usr/bin/env bash
# Removes the user-level Alchemy desktop installation (keeps your installed macOS apps in ~/.local/share/alchemy/root).
set -euo pipefail

DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
BIN_HOME="$HOME/.local/bin"

rm -f "$DATA_HOME/applications/alchemy.desktop"
rm -f "$DATA_HOME/icons/hicolor/scalable/apps/alchemy.svg"
rm -f "$DATA_HOME/icons/hicolor/256x256/apps/alchemy.png"
rm -f "$BIN_HOME/Alchemy" "$BIN_HOME/alchemy-fx" "$BIN_HOME/alchemy"
rm -rf "$DATA_HOME/alchemy/app"

command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$DATA_HOME/applications" >/dev/null 2>&1 || true
echo "Alchemy desktop installation removed. Your installed macOS apps in $DATA_HOME/alchemy/root were preserved."
