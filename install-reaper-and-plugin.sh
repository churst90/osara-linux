#!/bin/bash
# Installs REAPER, the SWS/S&M extension, and our built reaper_osara.so into a
# user-local REAPER setup. No sudo required — everything lands under $HOME.
#
# Idempotent: re-running refreshes the plugin and leaves an existing REAPER
# install alone.
#
# Usage:
#   ./install-reaper-and-plugin.sh              everything
#   ./install-reaper-and-plugin.sh --no-reaper  skip the REAPER download
#   ./install-reaper-and-plugin.sh --no-sws     skip the SWS extension
#   ./install-reaper-and-plugin.sh --plugin-only  just copy reaper_osara.so

set -e

# REAPER and SWS both ship per-architecture builds; pick the right pair.
case "$(uname -m)" in
	x86_64)         REAPER_ARCH=x86_64;  SWS_ARCH=x86_64 ;;
	aarch64|arm64)  REAPER_ARCH=aarch64; SWS_ARCH=aarch64 ;;
	armv7l)         REAPER_ARCH=armv7l;  SWS_ARCH=armv7l ;;
	i686|i386)      REAPER_ARCH=i686;    SWS_ARCH=i686 ;;
	*)
		echo "ERROR: unsupported architecture $(uname -m)" >&2
		exit 1
		;;
esac

REAPER_VERSION=778
REAPER_URL="https://www.reaper.fm/files/7.x/reaper${REAPER_VERSION}_linux_${REAPER_ARCH}.tar.xz"

# SWS publishes its Linux builds as release assets on GitHub. Pinned rather
# than tracking "latest" so a surprise upstream release can't change what this
# script installs underneath you.
SWS_VERSION=v2.14.0.7
SWS_URL="https://github.com/reaper-oss/sws/releases/download/${SWS_VERSION}/reaper_sws-${SWS_ARCH}.so"

INSTALL_DIR="$HOME/opt/REAPER"
REPO_ROOT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
PLUGIN_SRC="$REPO_ROOT/osara/build/reaper_osara.so"
KEYMAP_SRC="$REPO_ROOT/osara/config/linux/reaper-kb.ini"

# REAPER honours $REAPER_RESPATH for its config root; fall back to the default.
RESPATH="${REAPER_RESPATH:-$HOME/.config/REAPER}"
USERPLUGINS_DIR="$RESPATH/UserPlugins"
KEYMAPS_DIR="$RESPATH/KeyMaps"

DO_REAPER=1
DO_SWS=1
case "$1" in
	--no-reaper)   DO_REAPER=0 ;;
	--no-sws)      DO_SWS=0 ;;
	--plugin-only) DO_REAPER=0; DO_SWS=0 ;;
esac

echo "==> Architecture:       $(uname -m) (reaper: $REAPER_ARCH, sws: $SWS_ARCH)"
echo "==> Plugin source:      $PLUGIN_SRC"
echo "==> REAPER install:     $INSTALL_DIR"
echo "==> REAPER resources:   $RESPATH"
echo

if [ ! -f "$PLUGIN_SRC" ]; then
	echo "ERROR: $PLUGIN_SRC not found." >&2
	echo "       Build it first:  cd osara && scons" >&2
	exit 1
fi

# --- REAPER ------------------------------------------------------------------
if [ "$DO_REAPER" = 1 ]; then
	if [ ! -x "$INSTALL_DIR/REAPER/reaper" ]; then
		echo "==> REAPER not found at $INSTALL_DIR; downloading $REAPER_VERSION."
		TMP=$(mktemp -d)
		trap 'rm -rf "$TMP"' EXIT
		echo "    fetching $REAPER_URL"
		curl -fL --progress-bar -o "$TMP/reaper.tar.xz" "$REAPER_URL"
		echo "    extracting"
		tar xf "$TMP/reaper.tar.xz" -C "$TMP"
		mkdir -p "$INSTALL_DIR"
		echo "    running REAPER's installer (non-interactive)"
		( cd "$TMP/reaper_linux_${REAPER_ARCH}" && \
		  ./install-reaper.sh --install "$INSTALL_DIR" \
		      --integrate-user-desktop --quiet )
		rm -rf "$TMP"
		trap - EXIT
	else
		echo "==> REAPER already installed at $INSTALL_DIR; skipping download."
	fi
fi

mkdir -p "$USERPLUGINS_DIR"

# --- SWS extension -----------------------------------------------------------
# OSARA supports a number of SWS actions, and its readme calls the extension
# "highly recommended", so install it alongside rather than leaving it as a
# manual step.
if [ "$DO_SWS" = 1 ]; then
	SWS_DEST="$USERPLUGINS_DIR/reaper_sws-${SWS_ARCH}.so"
	if [ -f "$SWS_DEST" ]; then
		echo "==> SWS already present at $SWS_DEST; skipping."
		echo "    (delete it and re-run to upgrade to $SWS_VERSION)"
	else
		echo "==> Installing SWS $SWS_VERSION"
		echo "    fetching $SWS_URL"
		if curl -fL --progress-bar -o "$SWS_DEST.part" "$SWS_URL"; then
			mv "$SWS_DEST.part" "$SWS_DEST"
			echo "    installed $SWS_DEST"
		else
			rm -f "$SWS_DEST.part"
			echo "    WARNING: SWS download failed — continuing without it." >&2
			echo "    Grab it manually from https://www.sws-extension.org/" >&2
		fi
	fi
fi

# --- OSARA -------------------------------------------------------------------
echo "==> Installing OSARA"
cp -v "$PLUGIN_SRC" "$USERPLUGINS_DIR/reaper_osara.so"

if [ -f "$KEYMAP_SRC" ]; then
	mkdir -p "$KEYMAPS_DIR"
	cp "$KEYMAP_SRC" "$KEYMAPS_DIR/OSARA.ReaperKeyMap"
	echo "    keymap -> $KEYMAPS_DIR/OSARA.ReaperKeyMap"
fi

cat <<EOF

==> Done.

    Installed to $USERPLUGINS_DIR:
$(ls -1 "$USERPLUGINS_DIR" | sed 's/^/      /')

    Launch REAPER:  $INSTALL_DIR/REAPER/reaper
    (or the desktop menu entry, if the installer registered one)

    The OSARA keymap is not applied automatically — REAPER only reads it on
    import. In REAPER:
      Options -> Preferences -> Keyboard/Multitouch -> Keyboard shortcuts
        -> Import, then pick OSARA.ReaperKeyMap
    Without that import, R will not start recording and the OSARA-specific
    shortcuts will be missing.
EOF
