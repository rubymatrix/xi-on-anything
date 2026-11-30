#!/bin/sh
# Regression test for folders named outside ASCII (runtime/portable/vfs.c, vfs_host_path): a mounted
# folder is a host path and is used as it is given; only the game's part of a path is read in the
# game's code page. The game's own file calls, through FFXiMain's imports, with its USER folder under
# "Jürgen", its folder under "Café" and the data folder named "Déjà": CreateFileA makes USER\folders.dat
# in the USER folder, and FindFirstFileA and CreateFileA find FTABLE.DAT in the game's folder and the
# viewer's name dictionary, a stand-in in the data folder (name_dic_test). An all-ASCII run is the control.
#
# On Windows host64's arguments are in the ANSI code page, and only the USER mount converts its folder
# to UTF-8 (host64.c): there the game and data folders keep ASCII names, and the test is skipped on a
# code page that cannot hold the USER folder's name.
#
# Each game is reached through a link beside a PlayOnlineViewer folder of its own, as in name_dic_test.
#
#   tests/addons/folder_names_test.sh --game <FFXI folder> [--update]
set -e
here=$(cd "$(dirname "$0")" && pwd)
. "$here/common.sh"
args "$@"

u=$(printf '\303\274') e=$(printf '\303\251') a=$(printf '\303\240')
if command -v cygpath > /dev/null; then
    acp=$(reg query 'HKLM\SYSTEM\CurrentControlSet\Control\Nls\CodePage' //v ACP | tr -d '\r' | awk '$1 == "ACP" { print $3 }')
    case "$acp" in
        1250|1252|1254|1256|1257|1258|65001) ;;
        *) echo "folder_names_test: skipped (code page $acp cannot hold the USER folder's name)"; exit 0 ;;
    esac
    other=g other_data=d
else
    other="Caf$e" other_data="D${e}j$a"
fi
data=$(mktemp -d "${TMPDIR:-/tmp}/folders.XXXXXX")
# the links go first (cmd's rmdir removes a junction and leaves what it points at), then the folder
unlink_game() {
    if command -v cygpath > /dev/null; then cmd //c rmdir "$(cygpath -w "$1/FINAL FANTASY XI")" 2> /dev/null || true
    elif [ -d "$1/FINAL FANTASY XI" ]; then
        find "$1/FINAL FANTASY XI" -mindepth 1 -maxdepth 1 -type l -exec rm -f {} + && rmdir "$1/FINAL FANTASY XI"
    fi
}
trap 'unlink_game "$data/g"; unlink_game "$data/$other"
    [ -e "$data/g/FINAL FANTASY XI" ] || [ -e "$data/$other/FINAL FANTASY XI" ] || rm -rf "$data"' EXIT
# <parent>/FINAL FANTASY XI: a junction to the game on Windows, elsewhere a folder of links to its files
link_game() {
    mkdir -p "$1/PlayOnlineViewer"
    if command -v cygpath > /dev/null; then
        cmd //c mklink //J "$(cygpath -w "$1/FINAL FANTASY XI")" "$(cygpath -w "$game")" > /dev/null
    else
        mkdir "$1/FINAL FANTASY XI"
        for f in "$game"/*; do ln -s "$f" "$1/FINAL FANTASY XI/"; done
    fi
}

addon() {
    mkdir -p "$1/xi/addons/folders"
    cat > "$1/xi/addons/folders/folders.lua" <<'EOF'
local m = xi.memory
-- FFXiMain's import of a kernel32 function, from its import directory
local function import(name)
    local base = m.module('FFXiMain.dll')
    local pe = base + m.read_uint32(base + 0x3c)
    local dir = base + m.read_uint32(pe + 0x80)
    while m.read_uint32(dir + 12) ~= 0 do
        local names, iat = m.read_uint32(dir), base + m.read_uint32(dir + 16)
        names = names ~= 0 and base + names or iat
        for i = 0, 4096 do
            local hint = m.read_uint32(names + 4 * i)
            if hint == 0 then break end
            if hint < 0x80000000 and m.read_string(base + hint + 2) == name then return m.read_uint32(iat + 4 * i) end
        end
        dir = dir + 20
    end
end
function create(path)
    local file = m.call(import('CreateFileA'), 's', 'u:iiiiiii', path, 0x40000000, 0, 0, 2, 0x80, 0)
    if file ~= 0xFFFFFFFF then m.call(import('CloseHandle'), 's', 'i:i', file) end
    return path .. ': CreateFileA (CREATE_ALWAYS) ' .. (file ~= 0xFFFFFFFF and 'made it' or 'failed')
end
function look(path)
    local data = m.alloc(320)
    local find = m.call(import('FindFirstFileA'), 's', 'u:ii', path, data)
    local found = find ~= 0xFFFFFFFF and 'found' or 'not found'
    if find ~= 0xFFFFFFFF then m.call(import('FindClose'), 's', 'i:i', find) end
    local file = m.call(import('CreateFileA'), 's', 'u:iiiiiii', path, 0x80000000, 1, 0, 3, 0, 0)
    if file ~= 0xFFFFFFFF then m.call(import('CloseHandle'), 's', 'i:i', file) end
    m.free(data)
    return path .. ': FindFirstFileA ' .. found .. '; CreateFileA ' .. (file ~= 0xFFFFFFFF and 'opened' or 'failed')
end
EOF
}

# run <game's parent> <data folder> <USER folder>. The guest paths are relative to the game's folder, its
# current directory, so none is named in the game's code page. host64 takes the last --user-dir, this
# one, not common.sh's.
run() {
    addon "$2"
    mkdir -p "$3"
    printf '%s\n' 'load folders xi' 'lua folders create([[USER\folders.dat]])' 'lua folders look([[FTABLE.DAT]])' \
        'lua folders look([[..\PlayOnlineViewer\data\dic\entryz.dic]])' > "$2/script.txt"
    FFXI_ADDONS_LUA="$root/host/addons/lua" "$host64" --game "$1/FINAL FANTASY XI" --data-dir "$2" --user-dir "$3" \
        --addon-harness "$2/script.txt" > "$2/raw.txt" 2>&1 || true
    grep -a '^\[harness\]' "$2/raw.txt" || true
    [ -f "$3/folders.dat" ] && echo 'USER\folders.dat is in the USER folder' || echo 'USER\folders.dat is not in the USER folder'
}

out="$data/out.txt"
{
    echo "-- folders named in ASCII"
    link_game "$data/g"
    run "$data/g" "$data/c" "$data/c/USER"
    echo "-- folders named outside ASCII"
    [ -d "$data/$other/FINAL FANTASY XI" ] || link_game "$data/$other"
    run "$data/$other" "$data/$other_data" "$data/J${u}rgen/USER"
} > "$out"

compare folder_names_test "$out"
