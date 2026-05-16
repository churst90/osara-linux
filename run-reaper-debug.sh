#!/bin/bash
# Launches REAPER with OSARA_DEBUG=1 and tees stderr to a log file so we can
# inspect what class names / inner-selection IDs the focus poller is seeing
# (especially for the Preferences category tree).
#
# Usage: ./run-reaper-debug.sh
# After REAPER exits, the log is at /tmp/osara-debug.log.

set -u

REAPER_BIN="$HOME/opt/REAPER/REAPER/reaper"
LOG_FILE="/tmp/osara-debug.log"

if [ ! -x "$REAPER_BIN" ]; then
    echo "ERROR: REAPER not found at $REAPER_BIN"
    echo "       Run install-reaper-and-plugin.sh first."
    exit 1
fi

echo "==> Logging to $LOG_FILE"
echo "==> Open Preferences, navigate the category tree, then quit REAPER."
echo "==> When done, the log will be at $LOG_FILE."
echo

# Filter stderr to OSARA-tagged lines only; everything else still goes to the
# console so REAPER startup errors aren't hidden.
OSARA_DEBUG=1 "$REAPER_BIN" 2> >(tee "$LOG_FILE" >&2)
