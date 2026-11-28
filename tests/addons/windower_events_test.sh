#!/bin/sh
# Regression test for host/addons/lua/windower_events.lua (Windower's packet-derived events and
# state): runs tests/addons/windower_events_test.txt in the addon harness with the test addon
# tests/addons/wevtest and compares its output with tests/addons/windower_events_test.expected.
#
#   tests/addons/windower_events_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

data=$(mktemp -d "${TMPDIR:-/tmp}/wevtest.XXXXXX")
trap 'rm -rf "$data"' EXIT
mkdir -p "$data/xi/addons"
cp -R "$here/wevtest" "$data/xi/addons/"

out="$data/out.txt"
FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$data" \
    --addon-harness "$here/windower_events_test.txt" > "$data/raw.txt" 2>&1 || true
# the lines that matter: events, getter results, section markers, packets out
grep -E '^EV |^\[harness\] (=|lua error|packet_out|packet_in: [0-9]+ bytes in, 28 out)|^--- |error' "$data/raw.txt" \
    | sed -E 's/^\[harness\] packet_in: ([0-9]+) bytes in, 28 out.*/[harness] packet_in blocked/' > "$out"

compare windower_events_test "$out"
