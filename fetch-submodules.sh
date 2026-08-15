#!/bin/bash
# Fetch just the submodule sources (WDL, tinygettext, fmt, simpleson) without
# touching system packages.
#
# This used to carry its own copy of the clone logic, which drifted out of sync
# with setup.sh. It's now a thin alias so there's only one implementation.
exec "$(dirname "$(readlink -f "$0")")/setup.sh" --no-deps
