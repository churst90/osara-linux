#!/bin/bash
# OSARA Linux port — one-shot setup.
# Installs build dependencies and fetches the submodule sources OSARA needs.
# Safe to re-run: apt is idempotent and the git clones are skipped if present.

set -e

echo "==> Installing apt packages (you will be prompted for your sudo password)"
sudo apt-get update
sudo apt-get install -y \
    git \
    clang \
    scons \
    php-cli \
    libspeechd-dev \
    libatspi2.0-dev \
    libgtk-3-dev \
    pkg-config \
    build-essential

echo
echo "==> Fetching submodule sources into osara/include/"
cd "$(dirname "$(readlink -f "$0")")/osara/include"

clone_if_empty() {
    local dir="$1"
    local url="$2"
    if [ -d "$dir/.git" ] || [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
        echo "    $dir already populated, skipping"
        return
    fi
    rmdir "$dir" 2>/dev/null || true
    echo "    cloning $url into $dir"
    git clone --depth=1 "$url" "$dir"
}

clone_if_empty WDL          https://github.com/justinfrankel/WDL.git
clone_if_empty tinygettext  https://github.com/jcsteh/tinygettext.git
clone_if_empty fmt          https://github.com/fmtlib/fmt.git
clone_if_empty simpleson    https://github.com/gregjesl/simpleson.git
# nsis is Windows-installer only — skipping.

echo
echo "==> Done."
echo "    apt packages: installed"
echo "    submodules:   present in osara/include/"
echo "    Next step:    edit sconstruct to add the Linux branch."
