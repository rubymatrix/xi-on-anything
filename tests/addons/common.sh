# Sourced by tests/addons/*_test.sh once `here` is this folder. It handles
# the arguments, host64 and the comparison with the expected output.
#
#   args "$@"                  sets game and update from
#                              --game <FFXI folder> [--update]
#   "$host64" ...              build/host64, or build/host64.exe on Windows
#                              (where build/host64 is build.py's object folder).
#                              Always pass the test's own --data-dir <folder>
#                              and --user-dir <folder>/USER. Without
#                              --user-dir the game writes the player's settings
#                              in the install's USER folder. A call without
#                              --data-dir fails.
#   compare <test> <output>    with --update, the output becomes
#                              <test>.expected; otherwise diffs the two and
#                              exits 1 when they differ
#
# A test's grep keeps going on no lines (`|| true`). No output at all (host64
# did not run) is then a failure the diff shows, not a silent exit under set -e.
root=$(dirname "$(dirname "$here")")
host64_exe="$root/build/host64"
[ -f "$host64_exe.exe" ] && host64_exe="$host64_exe.exe"

host64_in_data() {
    data_dir=""
    prev=""
    for a in "$@"; do
        [ "$prev" = "--data-dir" ] && data_dir=$a
        prev=$a
    done
    if [ -z "$data_dir" ]; then
        echo "host64 without --data-dir: a harness test runs in a folder of its own" >&2
        return 2
    fi
    "$host64_exe" --user-dir "$data_dir/USER" "$@"
}
host64=host64_in_data

args() {
    game=""
    update=0
    while [ $# -gt 0 ]; do
        case "$1" in
            --game) game="$2"; shift 2 ;;
            --update) update=1; shift ;;
            *) echo "usage: $0 --game <FFXI folder> [--update]"; exit 2 ;;
        esac
    done
    [ -n "$game" ] || { echo "usage: $0 --game <FFXI folder> [--update]"; exit 2; }
}

# A CR at line end is not a difference: a CRLF checkout (core.autocrlf) adds
# one to the expected file. Both files are compared without it, as copies
# beside the output, by plain diff -u (macOS 12's diff has no
# --strip-trailing-cr).
compare() {
    if [ "$update" -eq 1 ]; then
        cp "$2" "$here/$1.expected"
        echo "updated $1.expected"
        exit 0
    fi
    cr=$(printf '\r')
    sed "s/$cr\$//" "$here/$1.expected" > "$2.expected"
    sed "s/$cr\$//" "$2" > "$2.got"
    if diff -u "$2.expected" "$2.got"; then
        echo "$1: PASS"
    else
        echo "$1: FAIL"
        exit 1
    fi
}
