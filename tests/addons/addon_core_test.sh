#!/bin/sh
# Regression test for the addon host's core (host/addons/): runs tests/addons/addon_core_test.txt in the
# addon harness with the test addon tests/addons/coretest and compares the output with
# tests/addons/addon_core_test.expected.
#
#   tests/addons/addon_core_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

data=$(mktemp -d "${TMPDIR:-/tmp}/coretest.XXXXXX")
trap 'rm -rf "$data"' EXIT
mkdir -p "$data/xi/addons"
cp -R "$here/coretest" "$data/xi/addons/"

out="$data/out.txt"
FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$data" \
    --addon-harness "$here/addon_core_test.txt" > "$data/raw.txt" 2>&1 || true
grep -E '^\[chat |^\[game\]|^\[harness\]|unbalanced|error' "$data/raw.txt" | grep -v 'patch.ver' > "$out" || true

compare addon_core_test "$out"
