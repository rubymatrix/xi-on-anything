#!/bin/sh
# Completed Ashita tasks are collected, and pending tasks remain cancellable.
#
#   tests/addons/ashita_tasks_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

data=$(mktemp -d "${TMPDIR:-/tmp}/ashtasks.XXXXXX")
trap 'rm -rf "$data"' EXIT
mkdir -p "$data/ashita/addons"
cp -R "$here/ashtest" "$data/ashita/addons/"

out="$data/out.txt"
FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$data" \
    --addon-harness "$here/ashita_tasks_test.txt" > "$data/raw.txt" 2>&1 || true
grep -E '^\[harness\] |error' "$data/raw.txt" > "$out" || true
if ! (compare ashita_tasks_test "$out"); then
    cat "$data/raw.txt" >&2
    exit 1
fi
