#!/bin/bash
# Builds and installs FINAL FANTASY XI on this Mac from this repo's sources.
# Players use the launcher (install.sh) instead. Paste into Terminal:
#
#   curl -fsSL https://raw.githubusercontent.com/ff-on-anything/xi-on-anything/main/tools/install-source.sh | bash
#
# Run the same line again to update: it fetches the newest sources and rebuilds what changed.
# Options go to tools/setup.py after `bash -s --`, e.g.
#   curl -fsSL .../tools/install-source.sh | bash -s -- --game ~/Games/"FINAL FANTASY XI"
#
# It installs Xcode's command line tools if missing (clang, git: Apple shows a
# dialog, click Install). It puts the sources in
# ~/Library/Application Support/xi-on-anything/source and runs tools/setup.py
# there. That translates and compiles the game's code on this Mac from the
# player's own game files, and puts "Final Fantasy XI.app" in /Applications.
#
# FFXI_SOURCE (folder), FFXI_REPO (git URL) and FFXI_BRANCH (default main)
# override where the sources go, where they come from, and which branch.

# Everything is inside main, so a download cut short runs nothing.
main() {
    set -e
    local repo="${FFXI_REPO:-https://github.com/ff-on-anything/xi-on-anything.git}"
    local branch="${FFXI_BRANCH:-main}"
    local base="$HOME/Library/Application Support"
    local src="${FFXI_SOURCE:-$base/xi-on-anything/source}"
    # The folder's old name. The game and tools/paths.py move it the same way.
    if [ -d "$base/FFXIRecompile" ] && [ ! -e "$base/xi-on-anything" ]; then
        mv "$base/FFXIRecompile" "$base/xi-on-anything"
    fi

    if [ "$(uname -s)" != "Darwin" ]; then
        echo "This installer is for macOS. On Windows, see the README." >&2
        exit 1
    fi
    if [ "$(uname -m)" != "arm64" ]; then
        echo "FINAL FANTASY XI for Mac needs Apple silicon (M1 or later)." >&2
        exit 1
    fi

    if ! xcode-select -p >/dev/null 2>&1 || ! xcrun --find clang >/dev/null 2>&1; then
        echo "First, this Mac needs Apple's command line tools (free, about 1 GB)."
        echo "A dialog opens: click Install. This carries on when they are in."
        xcode-select --install >/dev/null 2>&1 || true
        until xcode-select -p >/dev/null 2>&1 && xcrun --find clang >/dev/null 2>&1; do
            sleep 5
        done
        echo "Command line tools installed."
    fi

    if [ -d "$src/.git" ]; then
        echo "Updating the sources in $src"
        git -C "$src" fetch --depth 1 origin "$branch"
        git -C "$src" checkout -q -B "$branch" FETCH_HEAD
    else
        echo "Getting the sources into $src"
        mkdir -p "$(dirname "$src")"
        git clone --depth 1 --branch "$branch" "$repo" "$src"
    fi

    # relative folders (--game, --dats, answers) are the player's, from where they ran this
    export FFXI_CALLER_DIR="$PWD"
    cd "$src"
    # stdin is this script when piped from curl; setup asks its questions on the terminal
    if (exec </dev/tty) 2>/dev/null; then
        /usr/bin/python3 tools/setup.py --open "$@" </dev/tty
    else
        /usr/bin/python3 tools/setup.py --open "$@"
    fi
}

main "$@"
