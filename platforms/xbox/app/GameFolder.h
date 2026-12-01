/*
 * Finds the FINAL FANTASY XI install, with the PlayOnlineViewer folder
 * beside it as retail puts them. The first of:
 * - the folder named on LocalState\game.txt's first line (a network share,
 *   say)
 * - SquareEnix\FINAL FANTASY XI beside the app: the loose app with the game
 *   uploaded next to it (tools/xbox.py setup, docs/xbox-install.md)
 * - LocalState\SquareEnix\FINAL FANTASY XI: a copy made by the first
 *   XI on Xbox
 * Returns "" when none of them holds FFXiMain.dll.
 */
#pragma once

#include <string>

std::wstring FindGameFolder();
