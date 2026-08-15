#!/bin/bash
# Re-sync the vendored osara/ tree onto a newer upstream OSARA.
#
# The Linux port is a small, well-contained patch on top of upstream: five
# modified files plus a handful of new ones (see UPSTREAM for the list). That
# makes "update to latest upstream" a rebase, which is what this script does:
#
#   1. Clone/refresh upstream into a scratch dir.
#   2. Reconstruct the Linux patch as a commit on top of the recorded base.
#   3. Rebase that commit onto upstream master.
#   4. Copy the result back into osara/ and update the base recorded in UPSTREAM.
#
# If step 3 conflicts, the script stops and leaves the scratch clone in place
# so you can resolve by hand, then re-run with --continue.

set -e

REPO_ROOT="$(cd "$(dirname "$(readlink -f "$0")")" && pwd)"
WORK="${OSARA_SYNC_WORK:-$REPO_ROOT/.upstream-sync}"
CLONE="$WORK/osara-upstream"
UPSTREAM_FILE="$REPO_ROOT/UPSTREAM"

# Files the port modifies in-place; these are what can conflict.
MODIFIED=(
	sconstruct
	src/archBuild_sconscript
	src/osara.h
	src/reaper_osara.cpp
	src/updateCheck.cpp
)
# Files the port adds; these never conflict.
ADDED=(
	src/linuxa11y.cpp
	src/linuxa11y_atk.c
	src/linuxa11y_atk.h
	src/linuxa11y_wrapper.h
	config/linux/reaper-kb.ini
)

read_base() {
	grep -E '^base=' "$UPSTREAM_FILE" | head -1 | cut -d= -f2
}
read_repo() {
	grep -E '^repo=' "$UPSTREAM_FILE" | head -1 | cut -d= -f2
}

finish() {
	# Copy the rebased tree back over osara/, refresh UPSTREAM, clean up.
	echo "==> Copying rebased tree back into osara/"
	git -C "$CLONE" archive linux-port | tar x -C "$REPO_ROOT/osara/"

	local new_base new_date new_subject
	new_base=$(git -C "$CLONE" rev-parse master)
	new_date=$(git -C "$CLONE" log -1 --format=%ad --date=short master)
	new_subject=$(git -C "$CLONE" log -1 --format=%s master)

	# Rewrite just the three tracking lines, leave the explanatory text alone.
	sed -i \
		-e "s|^base=.*|base=$new_base|" \
		-e "s|^base_date=.*|base_date=$new_date|" \
		-e "s|^base_subject=.*|base_subject=$new_subject|" \
		"$UPSTREAM_FILE"

	echo
	echo "==> Synced to upstream $new_base ($new_date)"
	echo "    $new_subject"
	echo
	echo "    Review with: git -C $REPO_ROOT diff"
	echo "    Then rebuild: cd osara && scons"
	echo
	echo "    Scratch clone left at $CLONE (delete when happy)."
}

if [ "$1" = "--continue" ]; then
	if [ ! -d "$CLONE/.git" ]; then
		echo "ERROR: no in-progress sync at $CLONE" >&2
		exit 1
	fi
	echo "==> Resuming after manual conflict resolution"
	if ! git -C "$CLONE" rebase --continue; then
		echo "ERROR: rebase still not complete. Resolve, then re-run --continue." >&2
		exit 1
	fi
	finish
	exit 0
fi

BASE=$(read_base)
UPSTREAM_URL=$(read_repo)
if [ -z "$BASE" ] || [ -z "$UPSTREAM_URL" ]; then
	echo "ERROR: could not read base= / repo= from $UPSTREAM_FILE" >&2
	exit 1
fi

echo "==> Current base: $BASE"
mkdir -p "$WORK"
if [ -d "$CLONE/.git" ]; then
	echo "==> Refreshing existing clone at $CLONE"
	git -C "$CLONE" fetch --quiet origin
	git -C "$CLONE" checkout --quiet master
	git -C "$CLONE" reset --hard --quiet origin/master
	git -C "$CLONE" branch -D linux-port >/dev/null 2>&1 || true
else
	echo "==> Cloning $UPSTREAM_URL"
	git clone --quiet "$UPSTREAM_URL" "$CLONE"
fi

NEW_HEAD=$(git -C "$CLONE" rev-parse master)
if [ "$NEW_HEAD" = "$BASE" ]; then
	echo "==> Already up to date with upstream ($BASE). Nothing to do."
	exit 0
fi
echo "==> Upstream head: $NEW_HEAD"
echo "==> $(git -C "$CLONE" rev-list --count "$BASE..$NEW_HEAD") new upstream commits"

# Identity is only needed to create the throwaway patch commit.
git -C "$CLONE" config user.email "osara-linux-sync@localhost"
git -C "$CLONE" config user.name "osara-linux sync"

echo "==> Reconstructing the Linux patch on top of $BASE"
git -C "$CLONE" checkout --quiet -B linux-port "$BASE"
for f in "${MODIFIED[@]}" "${ADDED[@]}"; do
	mkdir -p "$CLONE/$(dirname "$f")"
	cp "$REPO_ROOT/osara/$f" "$CLONE/$f"
done
git -C "$CLONE" add -A
git -C "$CLONE" commit --quiet -m "Linux port"

echo "==> Rebasing onto upstream master"
if ! git -C "$CLONE" rebase master; then
	echo
	echo "!!  Rebase hit conflicts. Resolve them in:"
	echo "      $CLONE"
	echo "    then run:  $0 --continue"
	echo
	echo "    Conflicted files:"
	git -C "$CLONE" diff --name-only --diff-filter=U | sed 's/^/      /'
	exit 1
fi

finish
