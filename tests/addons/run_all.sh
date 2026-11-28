#!/bin/sh
# Runs every tests/addons/*_test.sh with these arguments and names the ones that failed; exits 1 when any did.
#
#   tests/addons/run_all.sh --game <FFXI folder> [--update]
here=$(cd "$(dirname "$0")" && pwd)
failed=""
for t in "$here"/*_test.sh; do
    sh "$t" "$@" || failed="$failed $(basename "$t" .sh)"
done
if [ -n "$failed" ]; then
    echo "failed:$failed"
    exit 1
fi
echo "all passed"
