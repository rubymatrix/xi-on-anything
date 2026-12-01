#!/bin/sh
# Regression test for the pack of D3DX's surface loads (host/texcache.c).
# Runs tests/addons/texcache_test.txt in the addon harness many times on one
# data folder, and compares the loads' hashes, the cache's log lines and the
# pack's size with tests/addons/texcache_test.expected. It checks that:
# - the surfaces are the same without the pack, filling it, from it, and
#   checked against D3DX;
# - a damaged payload, a batch cut short, another build's pack, and a pack an
#   earlier encoder wrote each fall back to D3DX and are written again;
# - FFXI_TEXCACHE_MB bounds the pack.
# Needs a build with the d3dx_load_surface wrap (2026-11-02).
#
#   tests/addons/texcache_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

tmp=$(mktemp -d "${TMPDIR:-/tmp}/texcache.XXXXXX")
trap 'rm -rf "$tmp"' EXIT
mkdir -p "$tmp/data"
pack="$tmp/data/texcache.pack"
out="$tmp/out.txt"
: > "$out"
for s in 0 1 2 3 4 5 6 7; do echo "d3dx_load dxt3 256 256 256 256 10$s"; done > "$tmp/a.txt"
for s in 0 1 2 3 4 5 6 7; do echo "d3dx_load dxt3 256 256 256 256 20$s"; done > "$tmp/b.txt"

# run <title> <script> [VAR=value...]: one harness run, its loads and the cache's lines, then the pack's size
run() {
    echo "--- $1" >> "$out"
    script=$2
    shift 2
    (
        [ $# -eq 0 ] || export "$@"
        FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$tmp/data" \
            --addon-harness "$script" > "$tmp/raw.txt" 2>&1
    ) || true
    tr -d '\r' < "$tmp/raw.txt" | grep -E '^\[harness\] d3dx_load|\[texcache\]|error' |
        sed -e 's#^.*\[texcache\] [^ ]*texcache\.pack#[texcache] texcache.pack#' -e 's#^.*\[texcache\]#[texcache]#' \
            -e 's/^\[texcache\] at [0-9.]* s: /[texcache] /' -e 's/; [0-9.]* ms$//' >> "$out" || true
    if [ -f "$pack" ]; then echo "[pack] $(wc -c < "$pack") bytes" >> "$out"; else echo "[pack] none" >> "$out"; fi
}
size() { wc -c < "$pack"; }

run "without the pack" "$here/texcache_test.txt" FFXI_TEXCACHE=0
run "an empty pack: every load a miss but the repeat" "$here/texcache_test.txt"
run "every load from the pack" "$here/texcache_test.txt"
run "check: D3DX on every hit, compared" "$here/texcache_test.txt" FFXI_TEXCACHE=check

printf 'XTCX' | dd of="$pack" bs=1 seek=$(($(size) - 4)) conv=notrunc 2> /dev/null
run "the last payload's bytes changed: that load from D3DX, written again" "$here/texcache_test.txt"
run "every load from the pack again" "$here/texcache_test.txt"

head -c $(($(size) - 100)) "$pack" > "$tmp/cut" && mv "$tmp/cut" "$pack"
run "the pack cut short in its last batch: cut before it; its load (damaged in the batch before) written again" \
    "$here/texcache_test.txt"

printf 'XXXXXXXX' | dd of="$pack" bs=1 seek=8 conv=notrunc 2> /dev/null
run "another build's pack: started over" "$here/texcache_test.txt"

# the identity this build's pack has for texload's encoder version 0, one before TEXLOAD_VERSION's first
echo "texcache_id 0" > "$tmp/id.txt"
id=$(FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$tmp/id" \
    --addon-harness "$tmp/id.txt" 2>&1 | tr -d '\r' | sed -n 's/^\[harness\] texcache_id 0: //p')
printf "$id" | dd of="$pack" bs=1 seek=8 conv=notrunc 2> /dev/null
run "a pack an earlier encoder wrote: started over" "$here/texcache_test.txt"

rm -f "$pack"
run "bounded at 1 MB: half a megabyte" "$tmp/a.txt" FFXI_TEXCACHE_MB=1
run "another half megabyte would pass it: started over" "$tmp/b.txt" FFXI_TEXCACHE_MB=1
run "the first loads are gone" "$tmp/a.txt" FFXI_TEXCACHE_MB=1

compare texcache_test "$out"
