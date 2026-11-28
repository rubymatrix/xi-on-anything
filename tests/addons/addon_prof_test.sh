#!/bin/sh
# Regression test for the addons' profile (host/addons/prof.c) and cached pattern scans: runs
# tests/addons/addon_prof_test.txt in the addon harness with the test addon tests/addons/proftest and
# compares the output with tests/addons/addon_prof_test.expected, every number in it written N (times vary).
#
#   tests/addons/addon_prof_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

data=$(mktemp -d "${TMPDIR:-/tmp}/proftest.XXXXXX")
trap 'rm -rf "$data"' EXIT
mkdir -p "$data/xi/addons"
cp -R "$here/proftest" "$data/xi/addons/"

out="$data/out.txt"
FFXI_ADDON_SLOW=100 FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$data" \
    --addon-harness "$here/addon_prof_test.txt" > "$data/raw.txt" 2>&1 || true
grep -E '^\[chat |^\[game\]|^\[harness\]|^\[addons\] slow|unbalanced|error' "$data/raw.txt" | grep -v 'patch.ver' |
    grep -v 'codepatch' | sed -E 's/[0-9]+([.:][0-9]+)*/N/g; s/  +/ /g' > "$out"

compare addon_prof_test "$out"
