#!/bin/bash
# Downloads REAPER for Linux, installs it to ~/opt/REAPER (user-local, no sudo),
# integrates it into the desktop menu, and drops our built reaper_osara.so
# into REAPER's UserPlugins directory.
#
# Idempotent: re-running just refreshes the plugin.

set -e

REAPER_VERSION=773
REAPER_URL="https://www.reaper.fm/files/7.x/reaper${REAPER_VERSION}_linux_x86_64.tar.xz"
INSTALL_DIR="$HOME/opt/REAPER"
REPO_ROOT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
PLUGIN_SRC="$REPO_ROOT/osara/build/reaper_osara.so"
KEYMAP_SRC="$REPO_ROOT/osara/config/linux/reaper-kb.ini"
USERPLUGINS_DIR="$HOME/.config/REAPER/UserPlugins"
KEYMAPS_DIR="$HOME/.config/REAPER/KeyMaps"

echo "==> Plugin source:    $PLUGIN_SRC"
echo "==> REAPER install:   $INSTALL_DIR"
echo "==> Plugin destination: $USERPLUGINS_DIR"
echo

if [ ! -f "$PLUGIN_SRC" ]; then
    echo "ERROR: $PLUGIN_SRC not found. Build it first with 'scons' in osara/."
    exit 1
fi

if [ ! -x "$INSTALL_DIR/REAPER/reaper" ]; then
    echo "==> REAPER not found at $INSTALL_DIR; downloading and installing."
    TMPDIR=$(mktemp -d)
    trap 'rm -rf "$TMPDIR"' EXIT
    cd "$TMPDIR"
    echo "    fetching $REAPER_URL"
    curl -L -o reaper.tar.xz "$REAPER_URL"
    echo "    extracting"
    tar xf reaper.tar.xz
    cd reaper_linux_x86_64
    mkdir -p "$INSTALL_DIR"
    echo "    running REAPER installer (non-interactive)"
    ./install-reaper.sh --install "$INSTALL_DIR" --integrate-user-desktop --quiet
    cd /
else
    echo "==> REAPER already installed at $INSTALL_DIR; skipping download."
fi

echo "==> Ensuring $USERPLUGINS_DIR exists"
mkdir -p "$USERPLUGINS_DIR"

echo "==> Copying plugin"
cp -v "$PLUGIN_SRC" "$USERPLUGINS_DIR/reaper_osara.so"

if [ -f "$KEYMAP_SRC" ]; then
    mkdir -p "$KEYMAPS_DIR"
    cp -v "$KEYMAP_SRC" "$KEYMAPS_DIR/OSARA.ReaperKeyMap"
    echo "==> OSARA keymap available at $KEYMAPS_DIR/OSARA.ReaperKeyMap"
    echo "    Import in REAPER via:"
    echo "    Options → Preferences → Keyboard/Multitouch → Keyboard shortcuts → Import"
    echo "    (R = Record, Ctrl+R = toggle repeat, etc.)"
fi

echo
echo "==> Done."
echo "    Launch REAPER:  $INSTALL_DIR/REAPER/reaper"
echo "    (or use the desktop menu entry if the installer registered it)"
