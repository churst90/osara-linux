#!/bin/bash
# Fetch the submodules OSARA needs. Uses upstream master for each; we can pin
# specific commits later if the build breaks against newer revisions.
set -e
cd "$(dirname "$0")/osara/include"

# WDL first - this is the big one (contains SWELL)
if [ ! -d WDL/.git ] && [ -z "$(ls -A WDL 2>/dev/null)" ]; then
    rmdir WDL 2>/dev/null || true
    git clone --depth=1 https://github.com/justinfrankel/WDL.git WDL
fi

if [ -z "$(ls -A tinygettext 2>/dev/null)" ]; then
    rmdir tinygettext 2>/dev/null || true
    git clone --depth=1 https://github.com/jcsteh/tinygettext.git tinygettext
fi

if [ -z "$(ls -A fmt 2>/dev/null)" ]; then
    rmdir fmt 2>/dev/null || true
    git clone --depth=1 https://github.com/fmtlib/fmt.git fmt
fi

if [ -z "$(ls -A simpleson 2>/dev/null)" ]; then
    rmdir simpleson 2>/dev/null || true
    git clone --depth=1 https://github.com/gregjesl/simpleson.git simpleson
fi

# Skip nsis (Windows installer only)

echo "All submodules fetched."
ls -la
