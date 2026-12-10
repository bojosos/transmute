#!/usr/bin/env bash
# Installs this Alchemy distribution for the current user on Linux:
#   - App directory:   ~/.local/share/alchemy/app
#   - Desktop entry:   ~/.local/share/applications/alchemy.desktop
#   - Icons:           ~/.local/share/icons/hicolor/{scalable,256x256}/apps/alchemy.{svg,png}
#   - CLI symlinks:    ~/.local/bin/{Alchemy,alchemy-fx,alchemy}
set -euo pipefail

SRC_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DATA_HOME="${XDG_DATA_HOME:-$HOME/.local/share}"
BIN_HOME="$HOME/.local/bin"
APP_DIR="$DATA_HOME/alchemy/app"
APPS_DIR="$DATA_HOME/applications"
ICON_SVG_DIR="$DATA_HOME/icons/hicolor/scalable/apps"
ICON_PNG_DIR="$DATA_HOME/icons/hicolor/256x256/apps"

if [[ ! -x "$SRC_DIR/alchemy-fx" ]]; then
    echo "Error: run install.sh from an extracted Alchemy Linux distribution directory." >&2
    exit 1
fi

echo "Installing Alchemy into $APP_DIR ..."
rm -rf "$APP_DIR"
mkdir -p "$APP_DIR" "$BIN_HOME" "$APPS_DIR" "$ICON_SVG_DIR" "$ICON_PNG_DIR"
cp -a "$SRC_DIR/." "$APP_DIR/"
chmod +x "$APP_DIR/alchemy-fx" "$APP_DIR/Alchemy" "$APP_DIR/install.sh" "$APP_DIR/uninstall.sh"
[[ -f "$APP_DIR/fx-cache-fold" ]] && chmod +x "$APP_DIR/fx-cache-fold"

if [[ -f "$APP_DIR/icons/alchemy.svg" ]]; then
    cp -f "$APP_DIR/icons/alchemy.svg" "$ICON_SVG_DIR/alchemy.svg"
fi
if [[ -f "$APP_DIR/icons/alchemy.png" ]]; then
    cp -f "$APP_DIR/icons/alchemy.png" "$ICON_PNG_DIR/alchemy.png"
fi

cat > "$APPS_DIR/alchemy.desktop" <<EOF
[Desktop Entry]
Type=Application
Name=Alchemy
GenericName=macOS ARM64 Application Runner
Comment=Install and run ARM64 macOS applications on Linux
Exec="$APP_DIR/Alchemy" %f
Icon=alchemy
Terminal=false
Categories=Utility;Emulator;Game;
StartupNotify=true
EOF

ln -sf "$APP_DIR/Alchemy" "$BIN_HOME/Alchemy"
ln -sf "$APP_DIR/alchemy-fx" "$BIN_HOME/alchemy-fx"
ln -sf "$APP_DIR/alchemy-fx" "$BIN_HOME/alchemy"

command -v update-desktop-database >/dev/null 2>&1 && update-desktop-database "$APPS_DIR" >/dev/null 2>&1 || true
command -v gtk-update-icon-cache >/dev/null 2>&1 && gtk-update-icon-cache -f -t "$DATA_HOME/icons/hicolor" >/dev/null 2>&1 || true

echo ""
echo "Alchemy installed!"
echo "  Desktop app: Launch 'Alchemy' from your application menu or run: $BIN_HOME/Alchemy"
echo "  CLI:         alchemy-fx --version"
echo "  Uninstall:   $APP_DIR/uninstall.sh"
