#!/bin/bash
# OSARA Linux port — one-shot setup.
# Installs build dependencies and fetches the submodule sources OSARA needs.
# Safe to re-run: package installs are idempotent and the git clones are
# skipped if already present.
#
# Usage:
#   ./setup.sh              detect the package manager, install deps, fetch sources
#   ./setup.sh --deps-only  stop after installing packages
#   ./setup.sh --no-deps    skip packages, just fetch the submodule sources
#   ./setup.sh --print-deps print the install command for this distro and exit

set -e

REPO_ROOT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"

# --- what we need, and what each distro calls it -----------------------------
#
# clang           OSARA is built with clang/clang++ on every platform.
# scons           the build system.
# php (cli)       SWELL's swell_resgen.php turns OSARA's .rc files into the
#                 .rc_mac_dlg / .rc_mac_menu headers reaper_osara.cpp includes.
#                 Build-time only; no web server involved.
# atk + atk-bridge  the AT-SPI bridge we publish accessible objects through.
# glib            GObject, which ATK is built on.
# speech-dispatcher the fallback speech path used when there's no AT-SPI bus.
# pkg-config      how the build finds all of the above.

deps_portage="llvm-core/clang dev-build/scons dev-lang/php app-accessibility/at-spi2-core app-accessibility/speech-dispatcher dev-libs/glib dev-util/pkgconf"
deps_apt="clang scons php-cli libspeechd-dev libatk1.0-dev libatk-bridge2.0-dev libglib2.0-dev pkg-config build-essential git"
deps_dnf="clang scons php-cli speech-dispatcher-devel atk-devel at-spi2-atk-devel glib2-devel pkgconf-pkg-config git"
deps_pacman="clang scons php speech-dispatcher atk at-spi2-core glib2 pkgconf git"
deps_zypper="clang scons php8-cli libspeechd-devel atk-devel at-spi2-atk-devel glib2-devel pkg-config git"

detect_pm() {
	# Order matters: check the distro-native manager before generic ones.
	if command -v emerge      >/dev/null 2>&1; then echo portage
	elif command -v apt-get   >/dev/null 2>&1; then echo apt
	elif command -v dnf       >/dev/null 2>&1; then echo dnf
	elif command -v pacman    >/dev/null 2>&1; then echo pacman
	elif command -v zypper    >/dev/null 2>&1; then echo zypper
	else echo unknown
	fi
}

install_cmd() {
	case "$1" in
		portage) echo "emerge -n --quiet-build $deps_portage" ;;
		apt)     echo "apt-get update && apt-get install -y $deps_apt" ;;
		dnf)     echo "dnf install -y $deps_dnf" ;;
		pacman)  echo "pacman -S --needed --noconfirm $deps_pacman" ;;
		zypper)  echo "zypper install -y $deps_zypper" ;;
		*)       echo "" ;;
	esac
}

PM=$(detect_pm)

if [ "$1" = "--print-deps" ]; then
	cmd=$(install_cmd "$PM")
	if [ -z "$cmd" ]; then
		echo "Unrecognised package manager. Install by hand:" >&2
		echo "  clang scons php-cli atk atk-bridge glib speech-dispatcher pkg-config" >&2
		exit 1
	fi
	echo "$cmd"
	exit 0
fi

install_deps() {
	echo "==> Detected package manager: $PM"
	cmd=$(install_cmd "$PM")
	if [ -z "$cmd" ]; then
		cat >&2 <<-EOF

		Could not detect a supported package manager.

		Install these by hand, then re-run with --no-deps:
		  clang, scons, php (cli), pkg-config,
		  development headers for: atk, atk-bridge-2.0, glib-2.0,
		  speech-dispatcher

		EOF
		exit 1
	fi

	echo "==> Installing: $cmd"
	if [ "$(id -u)" -eq 0 ]; then
		sh -c "$cmd"
	elif command -v sudo >/dev/null 2>&1; then
		echo "    (you will be prompted for your sudo password)"
		sudo sh -c "$cmd"
	else
		echo "ERROR: not root and no sudo available. Run this as root, or" >&2
		echo "       run '$0 --print-deps' and install them yourself." >&2
		exit 1
	fi
}

fetch_sources() {
	echo
	echo "==> Fetching submodule sources into osara/include/"
	mkdir -p "$REPO_ROOT/osara/include"
	cd "$REPO_ROOT/osara/include"

	clone_if_empty() {
		local dir="$1"
		local url="$2"
		if [ -d "$dir/.git" ] || [ -n "$(ls -A "$dir" 2>/dev/null)" ]; then
			echo "    $dir already populated, skipping"
			return
		fi
		rmdir "$dir" 2>/dev/null || true
		echo "    cloning $url into $dir"
		git clone --depth=1 --quiet "$url" "$dir"
	}

	# WDL first — it's the big one, and it contains SWELL.
	clone_if_empty WDL          https://github.com/justinfrankel/WDL.git
	clone_if_empty tinygettext  https://github.com/jcsteh/tinygettext.git
	clone_if_empty fmt          https://github.com/fmtlib/fmt.git
	clone_if_empty simpleson    https://github.com/gregjesl/simpleson.git
	# nsis is Windows-installer only — skipped deliberately.
}

verify() {
	echo
	echo "==> Verifying"
	local ok=0
	for tool in clang clang++ scons php pkg-config; do
		if command -v "$tool" >/dev/null 2>&1; then
			echo "    $tool: yes"
		else
			echo "    $tool: MISSING"
			ok=1
		fi
	done
	for mod in atk atk-bridge-2.0 glib-2.0 gobject-2.0 speech-dispatcher; do
		if pkg-config --exists "$mod" 2>/dev/null; then
			echo "    pkg-config $mod: yes ($(pkg-config --modversion "$mod"))"
		else
			echo "    pkg-config $mod: MISSING"
			ok=1
		fi
	done
	if [ -d "$REPO_ROOT/osara/include/WDL/WDL/swell" ]; then
		echo "    WDL/SWELL sources: yes"
	else
		echo "    WDL/SWELL sources: MISSING"
		ok=1
	fi
	return $ok
}

case "$1" in
	--deps-only) install_deps ;;
	--no-deps)   fetch_sources ;;
	*)           install_deps; fetch_sources ;;
esac

echo
if verify; then
	cat <<-EOF

	==> Ready.
	    Build:   cd osara && scons
	    Install: ./install-reaper-and-plugin.sh
	EOF
else
	echo
	echo "==> Some prerequisites are still missing (see above)."
	exit 1
fi
