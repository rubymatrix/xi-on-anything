#!/bin/bash
# Install the XI on Anything launcher. Paste into Terminal (on a Steam Deck:
# Desktop Mode, Konsole). Run it again to update:
#
#   curl -fsSL https://raw.githubusercontent.com/ff-on-anything/xi-on-anything/main/install.sh | bash
#
# macOS: installs "XI on Mac.app" from the latest XI-on-Mac-macos-arm64.zip
# into /Applications (~/Applications if that is not writable), then opens it.
#
# Linux (x86_64 or aarch64, Steam Deck): installs
# XI-on-Anything-linux-<arch>.AppImage into ~/Applications, with a menu
# entry and a Steam shortcut ("XI on Anything", under Non-Steam). On a Deck you then play from Game Mode; the
# launcher updates itself and builds the game there. Steam is closed while
# the shortcut is added, because it rewrites its shortcuts file when it quits.
# On a Deck, "Return to Gaming Mode" starts it again.
#
# Both check the download against the release's SHA256SUMS.
#
# Environment:
#   XI_LAUNCHER_VERSION=v0.1.0  install that release instead of the latest
#   XI_LAUNCHER_APPS            where the app goes
#   XI_LAUNCHER_NO_OPEN=1       do not open it
#
# To build the game from source instead, see tools/install-source.sh.

# Everything is inside main, so a download cut short runs nothing.
main() {
    set -e
    local repo="ff-on-anything/xi-on-anything"
    local asset="XI-on-Mac-macos-arm64.zip"
    local app_name="XI on Mac.app"
    local base="https://github.com/$repo/releases"
    local url
    if [ -n "$XI_LAUNCHER_VERSION" ]; then
        url="$base/download/$XI_LAUNCHER_VERSION"
    else
        url="$base/latest/download"
    fi

    if [ "$(uname -s)" = "Linux" ]; then
        linux "$url"
        return
    fi
    if [ "$(uname -s)" != "Darwin" ]; then
        echo "This installer is for macOS and Linux." >&2
        exit 1
    fi
    if [ "$(uname -m)" != "arm64" ]; then
        echo "XI on Anything needs Apple silicon (M1 or later)." >&2
        exit 1
    fi

    local tmp
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    echo "Downloading XI on Anything…"
    curl -fL --progress-bar -o "$tmp/$asset" "$url/$asset"
    curl -fsSL -o "$tmp/SHA256SUMS" "$url/SHA256SUMS"
    local want got
    want="$(awk -v f="$asset" '$2 == f || $2 == "*"f { print $1 }' "$tmp/SHA256SUMS")"
    got="$(shasum -a 256 "$tmp/$asset" | awk '{ print $1 }')"
    if [ -z "$want" ] || [ "$want" != "$got" ]; then
        echo "The download does not match the release's checksum; nothing was installed." >&2
        exit 1
    fi

    ditto -x -k "$tmp/$asset" "$tmp/unpacked"
    if [ ! -d "$tmp/unpacked/$app_name" ]; then
        echo "The download has no $app_name in it." >&2
        exit 1
    fi

    local apps="${XI_LAUNCHER_APPS:-/Applications}"
    if [ -z "$XI_LAUNCHER_APPS" ] && [ ! -w "$apps" ]; then
        apps="$HOME/Applications"
    fi
    mkdir -p "$apps"
    if pgrep -f "$apps/$app_name/Contents/MacOS/" >/dev/null 2>&1; then
        echo "Quitting the running launcher…"
        osascript -e 'tell application "XI on Mac" to quit' >/dev/null 2>&1 || true
        sleep 2
    fi
    rm -rf "$apps/$app_name"
    ditto "$tmp/unpacked/$app_name" "$apps/$app_name"
    echo "Installed $apps/$app_name"

    if [ -z "$XI_LAUNCHER_NO_OPEN" ]; then
        open "$apps/$app_name"
    fi
}

# Linux: the AppImage into ~/Applications, a menu entry, and a Steam shortcut.
linux() {
    local url="$1" arch
    arch="$(uname -m)"
    case "$arch" in
    x86_64 | aarch64) ;;
    *)
        echo "XI on Anything for Linux needs an x86_64 or aarch64 machine." >&2
        exit 1
        ;;
    esac
    local asset="XI-on-Anything-linux-$arch.AppImage"
    local tmp
    tmp="$(mktemp -d)"
    trap 'rm -rf "$tmp"' EXIT
    echo "Downloading XI on Anything…"
    if ! curl -fL --progress-bar -o "$tmp/$asset" "$url/$asset"; then
        echo "This release has no $asset." >&2
        exit 1
    fi
    curl -fsSL -o "$tmp/SHA256SUMS" "$url/SHA256SUMS"
    local want got
    want="$(awk -v f="$asset" '$2 == f || $2 == "*"f { print $1 }' "$tmp/SHA256SUMS")"
    got="$(sha256sum "$tmp/$asset" | awk '{ print $1 }')"
    if [ -z "$want" ] || [ "$want" != "$got" ]; then
        echo "The download does not match the release's checksum; nothing was installed." >&2
        exit 1
    fi

    local apps="${XI_LAUNCHER_APPS:-$HOME/Applications}" image
    image="$apps/XI-on-Anything.AppImage"
    mkdir -p "$apps"
    pkill -f "$image" >/dev/null 2>&1 || true
    install -m 755 "$tmp/$asset" "$image"
    echo "Installed $image"

    # Without FUSE 2 an AppImage cannot mount itself, so it unpacks each time.
    local launch=""
    if ! ldconfig -p 2>/dev/null | grep -q 'libfuse\.so\.2'; then
        launch="APPIMAGE_EXTRACT_AND_RUN=1 %command%"
    fi

    # Icon for the menu and the game's windows. Their app id is xi-on-anything
    # (host64.c), this entry's name, so docks and switchers find it here.
    # Icon= is a path, not a theme name: a shell indexes icon themes at login
    # and would miss one installed later. Fetched beside the old icon and
    # moved over it, so a cut download keeps the old one.
    local data="${XDG_DATA_HOME:-$HOME/.local/share}"
    local icon="$data/icons/xi-on-anything.png" icon_line=""
    mkdir -p "$data/icons"
    if curl -fsSL -o "$icon.tmp" "https://raw.githubusercontent.com/$repo/main/assets/icon.png"; then
        mv -f "$icon.tmp" "$icon"
    else
        rm -f "$icon.tmp"
    fi
    if [ -s "$icon" ]; then
        icon_line="Icon=$icon"
    fi

    # Written beside the old entry and moved over it. Shells watch the folder,
    # and an edit in place does not change it, so they would keep the old entry.
    local entry="$data/applications/xi-on-anything.desktop"
    mkdir -p "$data/applications"
    cat > "$entry.tmp" <<DESKTOP
[Desktop Entry]
Type=Application
Name=XI on Anything
Comment=FINAL FANTASY XI, recompiled for this machine
Exec=env ${launch:+APPIMAGE_EXTRACT_AND_RUN=1 }"$image"
${icon_line}
StartupWMClass=xi-on-anything
Categories=Game;
Terminal=false
DESKTOP
    mv -f "$entry.tmp" "$entry"

    local steam=""
    for d in "$HOME/.steam/steam" "$HOME/.local/share/Steam"; do
        if [ -d "$d/userdata" ]; then
            steam="$d"
            break
        fi
    done
    if [ -z "$steam" ]; then
        echo "No Steam here: start XI on Anything from your applications menu."
        return
    fi
    if pgrep -x steam >/dev/null 2>&1 || pgrep -x steamwebhelper >/dev/null 2>&1; then
        echo "Closing Steam to add the shortcut…"
        steam -shutdown >/dev/null 2>&1 || true
        for _ in $(seq 60); do
            pgrep -x steam >/dev/null 2>&1 || break
            sleep 1
        done
    fi
    python3 - "$steam" "$image" "$launch" <<'PY'
# Adds or updates the "XI on Anything" shortcut in every Steam user's
# shortcuts.vdf. It is binary KeyValues: 0x00 a map, 0x01 a string,
# 0x02 an int32, 0x08 the end of a map.
import glob, os, struct, sys, zlib

steam, image, launch = sys.argv[1:4]
NAME = "XI on Anything"
exe = '"%s"' % image

def read(b):
    def node(i):
        out = []
        while True:
            t = b[i]; i += 1
            if t == 8:
                return out, i
            k = b.index(0, i); key = b[i:k].decode("utf-8", "replace"); i = k + 1
            if t == 0:
                v, i = node(i)
            elif t == 1:
                k = b.index(0, i); v = b[i:k].decode("utf-8", "replace"); i = k + 1
            elif t == 2:
                v = struct.unpack_from("<i", b, i)[0]; i += 4
            elif t == 7:
                v = struct.unpack_from("<Q", b, i)[0]; i += 8
            else:
                raise ValueError("type %d" % t)
            out.append((key, t, v))
    if not b:
        return [("shortcuts", 0, [])]
    top, _ = node(0)
    return top

def write(items):
    out = bytearray()
    for key, t, v in items:
        out.append(t); out += key.encode() + b"\0"
        if t == 0:
            out += write(v); out.append(8)
        elif t == 1:
            out += v.encode() + b"\0"
        elif t == 2:
            out += struct.pack("<i", v)
        elif t == 7:
            out += struct.pack("<Q", v)
    return bytes(out)

appid = (zlib.crc32((exe + NAME).encode()) & 0xFFFFFFFF) | 0x80000000
entry = [
    ("appid", 2, struct.unpack("<i", struct.pack("<I", appid))[0]),
    ("AppName", 1, NAME), ("Exe", 1, exe), ("StartDir", 1, '"%s"' % os.path.dirname(image)),
    ("icon", 1, ""), ("ShortcutPath", 1, ""), ("LaunchOptions", 1, launch),
    ("IsHidden", 2, 0), ("AllowDesktopConfig", 2, 1), ("AllowOverlay", 2, 1), ("OpenVR", 2, 0),
    ("Devkit", 2, 0), ("DevkitGameID", 1, ""), ("DevkitOverrideAppID", 2, 0), ("LastPlayTime", 2, 0),
    ("FlatpakAppID", 1, ""), ("tags", 0, []),
]
users = [d for d in glob.glob(os.path.join(steam, "userdata", "*")) if os.path.basename(d).isdigit() and os.path.basename(d) != "0"]
for user in users:
    path = os.path.join(user, "config", "shortcuts.vdf")
    os.makedirs(os.path.dirname(path), exist_ok=True)
    data = open(path, "rb").read() if os.path.exists(path) else b""
    top = read(data)
    shortcuts = next((v for k, t, v in top if k.lower() == "shortcuts"), None)
    if shortcuts is None:
        shortcuts = []; top.append(("shortcuts", 0, shortcuts))
    # an earlier shortcut to the launcher is replaced, the rest renumbered
    keep = [v for k, t, v in shortcuts if not any(kk == "AppName" and vv == NAME for kk, tt, vv in v)]
    keep.append(entry)
    shortcuts[:] = [(str(i), 0, v) for i, v in enumerate(keep)]
    if data:
        open(path + ".bak", "wb").write(data)
    open(path, "wb").write(write(top) + b"\x08")
    print("Steam shortcut added for user %s" % os.path.basename(user))
PY
    if [ -e /etc/os-release ] && grep -qi steamos /etc/os-release; then
        echo
        echo "Done. Double-click \"Return to Gaming Mode\" on the desktop: XI on Anything is in your Library under Non-Steam."
    else
        echo
        echo "Done. Start Steam again: XI on Anything is in your Library under Non-Steam, and in your applications menu."
    fi
}

main "$@"
