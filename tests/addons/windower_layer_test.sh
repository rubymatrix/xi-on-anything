#!/bin/sh
# Regression test for the Windower layer (host/addons/lua/windower*.lua,
# windower_native.c). Runs tests/addons/windower_layer_test.txt in the addon
# harness with the test addon tests/addons/wlayer (a Windower addon using the
# raw windower.* API) and compares the output with
# tests/addons/windower_layer_test.expected. "@login" in the script stands for
# the login packets tools/addons/windower_survey.py uses (a zone-in, stats and
# vitals for the player "Tester").
#
#   tests/addons/windower_layer_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

data=$(mktemp -d "${TMPDIR:-/tmp}/wlayer.XXXXXX")
trap 'rm -rf "$data"' EXIT
mkdir -p "$data/windower/addons"
cp -R "$here/wlayer" "$data/windower/addons/"

login=$(cd "$root" && python3 -c "
import sys; sys.path.insert(0, 'tools/addons'); import windower_survey as w
print('\n'.join('packet_in ' + p for p in w.LOGIN))")
script="$data/script.txt"
# without the CR a CRLF checkout gives the lines, so "@login" matches
tr -d '\r' < "$here/windower_layer_test.txt" | while IFS= read -r line; do
    if [ "$line" = "@login" ]; then printf '%s\n' "$login"; else printf '%s\n' "$line"; fi
done > "$script"

out="$data/out.txt"
FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$game" --data-dir "$data" \
    --addon-harness "$script" > "$data/raw.txt" 2>&1 || true
# host64 names the data folder as Windows does (C:/...) on Windows, where cygpath gives that form
native=$(cygpath -m "$data" 2>/dev/null) || native=$data
grep -E '^\[chat |^\[game\]|^\[harness\]|error' "$data/raw.txt" | grep -v 'patch.ver' |
    sed -e "s|$data|<data>|g" -e "s|$native|<data>|g" > "$out"

compare windower_layer_test "$out"
