# Nintendo Wii (homebrew, experimental)

The game for a Wii with the Homebrew Channel, built with devkitPPC and libogc. As on every other
port, `FFXiMain.dll` and `FFXi.dll` are recompiled to C from your own install. The C is compiled
for the Wii's PowerPC CPU, and Direct3D 8 is drawn on the Wii's GX through xiwl, the port's own
graphics and platform library (`third_party/xiwl`).

> [!IMPORTANT]
> **Status**: experimental. On a console it boots, signs in, reaches the lobby and zones, and plays
> with sound, a Classic Controller and the Wii Remote's pointer. It is slow: about 15 fps in a crowded
> town and single digits in character creation. Many speed features are on by default (below) and the
> work goes on. Dolphin runs it too, but only a console's timings count.

## How the port fits the Wii

| | |
| --- | --- |
| CPU | Broadway, PowerPC 750CL at 729 MHz, big-endian, 256 KB L2, paired singles |
| Memory | MEM1 24 MB (fast), MEM2 64 MB (slower) |
| GPU | Hollywood (GX): fixed function, 16 TEV stages, 1 MB of texture memory, a 640x528 frame buffer |
| Storage | SD/SDHC card, USB mass storage |
| Network | IOS sockets over Wi-Fi (or a USB LAN adapter) |

The PC client expects far more memory than 88 MB. The port makes it fit like this:

- **Guest memory is paged to the SD card.** The guest's 512 MB address space sits in the Broadway's
  own MMU, through a hashed page table (`platforms/wii/mmu_wii.c`). A guest address is the host
  address of its byte, so the game's images stay at their own bases. A page gets a MEM2 frame on its
  first touch. When the frames run out, a clock takes pages back and writes changed ones to
  `swap.bin` on the card, then reads them back with their neighbours on the next touch. A low-priority
  thread writes dirty pages ahead of time, and the pages of freed heap blocks are dropped.
- **Guest memory stays little-endian.** The generated code reads and writes it only through
  `rd*`/`wr*` (`runtime/guest.h`), which byte-swap on the Wii.
- **The translation is smaller.** `XI_TRANSLATE_WII` turns on cuts that drop register and flag moves
  nobody reads, keep the x87 stack in locals and fuse x87 compares (`recomp/wii_cuts.py`). Hot code
  stays in MEM1. Cold code can live in a paged region (`xicode`) read from the card on demand.
- **The engine is held to the PS2 client's limits.** The PS2 version fits in 32 MB, so its caps are a
  safe guide: at most 15 characters drawn, nearest first, the PS2's model detail, and actors that are
  off screen not posed. The settings are in `platforms/wii/wii.reg`.
- **Hot engine code runs natively.** The zone, characters, skinning, shadows, lighting and matrix
  math have native versions that draw straight to GX (`host/gx*.c`, `host/kz*.c`, `host/mathfast.c`).

The picture follows Wii Settings: 4:3, or anamorphic 16:9. It does not have to match the PC's
image exactly, only look right.

## What you need

- A Mac or Linux machine to build on (Windows through WSL2).
- Docker, or devkitPro's devkitPPC r50 (GCC 16.1.0) and libogc 3.1.0. Newer versions build too,
  but the code sizes differ.
- Python 3 with `capstone` and `pefile`, for the translation.
- Your `FINAL FANTASY XI` folder, prepared once (see [Platforms](README.md#common-to-every-build-from-source)).
- A server: a LandSandBoat server or HorizonXI.
- To play: a Wii with the Homebrew Channel ([Wii Hacks Guide](https://wii.hacks.guide/)), an SD card
  (FAT32, with room for the game, about 16 GB), a Wii Remote and ideally a Classic Controller.
- To try it without a console: [Dolphin](https://dolphin-emu.org/).

## 1. The toolchain

The easy way is Docker. `tools/build_wii.py` finds no devkitPro and runs itself in devkitPro's
image, pinned by digest (`tools/wii_toolchain.py`). Nothing else to install.

On Linux or WSL2, the setup script installs the pinned toolchain into `~/devkitpro-wii`, without
Docker or root:

```bash
python3 tools/setup_wii_toolchain.py --apt
python3 tools/build_wii.py toolchain-check     # ends with "matches the lock"
```

The pins are in `platforms/wii/toolchain/wii.lock.json`. If your shell sets `DEVKITPRO` to another
install, that one wins: point it at the locked one or unset it. The build keeps the compiler's full
version in each object's key, so a different compiler rebuilds everything.

## 2. Build

```bash
python3 tools/build_posix.py prepare --game /path/to/"FINAL FANTASY XI"
python3 tools/build_wii.py host           # the game: build/wii/xi-on-anything.dol
python3 tools/build_wii.py launcher-app   # the menu: build/wii/xi-launcher.dol
python3 tools/build_wii.py loader         # the resident loader: build/wii/xi-loader.dol
```

`host` translates the game first, on this machine (it needs the Python with `capstone` and `pefile`),
then compiles in Docker if needed. Add `--no-translate` to keep the translation in
`generated/wii-all` and `generated/wii-ffxi` as it is.

`host` links the hot code first in `.text`, in the order a console profile ran it
(`platforms/wii/layout/crowd-c347.ld`). `--layout <file>` or `XI_WII_LAYOUT=<file>` picks another
order, and `XI_WII_LAYOUT=none` links in the plain order.

Other targets:

| Target | What |
| --- | --- |
| `plat-test` | The platform layer's self-test (`build/wii/plat_test.dol`): memory, paging, files, threads, time |
| `setup` | Puts the programs, settings and game on an SD card or a folder (step 3) |
| `net-run` | Sends a DOL to a console over the network and collects its log (step 4) |

Build settings: `XI_WII_BUILD_DIR` (output, default `build/wii`), `XI_WII_BSS_OLD=1` (some tables at
their desktop sizes), `XI_WII_MEMFASTOLD=1` (newlib's `memcpy` and friends, not xiwl's).

## 3. The SD card

```bash
python3 tools/build_wii.py setup --sd /Volumes/SDCARD --dol build/wii/xi-on-anything.dol \
    --game /path/to/"FINAL FANTASY XI"
```

Try it on an empty folder first, then copy that folder's `apps/xi-on-anything` and `xi` to the card.
Back the card up first, and never overwrite other homebrew. `--game` copies only what is missing or
changed, and `--files <list>` limits it to the files a run read. `--arg "<arguments>"` adds arguments
for the game,
`--no-launcher` makes the game itself `boot.dol`, and `--no-reg` leaves `wii.reg` out.

| On the card | What |
| --- | --- |
| `apps/xi-on-anything/boot.dol` | The launcher, which the Homebrew Channel starts |
| `apps/xi-on-anything/xi-on-anything.dol` | The game |
| `apps/xi-on-anything/meta.xml`, `run.args` | The Homebrew Channel's entry, and the game's arguments one a line |
| `apps/xi-on-anything/settings.ini` | The launcher's settings |
| `apps/xi-on-anything/NOTICE.txt` | The licences of xiwl, libdvm's cache and the DejaVu font |
| `apps/xi-on-anything/*.log`, `swap.bin`, `seed.bin` | Logs, the pager's swap file (256 MB, kept between runs) and the TLS seed |
| `xi/FINAL FANTASY XI/` | The game install |
| `xi/wii.reg` | The Wii's game settings, the PS2 limits among them |
| `xi/xi-update/` | Downloads of game updates in progress |

`settings.ini` holds `key=value` lines: the server, account name, game folder, the widescreen choice
and the password, the last only when "Remember password" is on. The launcher writes it; other keys are
kept.

## 4. Run on a console

**From the Homebrew Channel.** Start XI on Anything. The launcher shows its menu:

- **Play** asks for anything missing, then starts the game with your settings.
- **Server**: HorizonXI (`play.horizonxi.com`) or a custom address.
- **Account name**, **Password**, **Remember password** (off by default).
- **Widescreen**: follow Wii Settings, always 4:3, or always 16:9.
- **Game folder**: `sd:/xi/FINAL FANTASY XI` by default. Left and Right swap `sd:/` and `usb:/`.
- **Check for updates** fetches HorizonXI's game updates on the console (below).
- **Exit** goes back to the loader.

The launcher starts the game itself, the way the loader does: it reads the DOL into MEM2, checks every
section, puts the command line in place, shuts the system down and jumps in. IOS is not reloaded, so
the game keeps the Homebrew Channel's IOS with its hardware access.

**Game updates.** HorizonXI ships updates as zips behind BitTorrent magnets. The launcher has a small
BitTorrent client (`platforms/wii/update`): it reads the update list over HTTPS, gets the zips from
peers, checks every piece and applies the files one by one. A cut download or install resumes on the
next run. The installed version is read from `version.json` in or beside the game folder. Applying an
update writes to the card, so it asks first. `FFXI_WII_UPDATE=check|apply` runs the updater with no
menu.

**Over the network, for development.** Send the resident loader once through the Homebrew Channel,
then send programs straight to it:

```bash
python3 tools/build_wii.py net-run --wii <wii-ip> build/wii/xi-loader.dol
python3 tools/build_wii.py net-run --wii <wii-ip> --loader build/wii/xi-on-anything.dol -- \
    --arg=--game '--arg=sd:/xi/FINAL FANTASY XI' --arg=--server --arg=<address>
```

The loader keeps a copy of itself in MEM2 and puts its own reload stub where the Homebrew Channel's
was. Every way out of a run, an exit, a crash or the watchdog, comes back to it. It reloads IOS,
brings the network up with no limit on tries and waits on port 7779. It keeps the last program on the
card, so sending the same DOL again sends no bytes. Reset while it waits returns to the Homebrew
Channel. A power cycle clears it.

`tools/wii_net_run.py` does the same with more control: runs files, a listening or dialling log
stream on port 7777, and `--card-log` to read a run's log back from the card when the live stream
lost some of it. The game's log streams to the PC as checksummed records, and the run's files come
back with it.

## 5. Run in Dolphin

```bash
python3 tools/build_wii.py setup --sd build/wii/sd --dol build/wii/xi-on-anything.dol \
    --game /path/to/"FINAL FANTASY XI" --arg "--server <address> --user <name> --pass <password>"
python3 tools/dolphin_run.py build/wii/xi-on-anything.dol --sd build/wii/sd --play
```

`tools/dolphin_run.py` gives Dolphin a user folder of its own and syncs `--sd` in as the card. By
default it sets Dolphin up as close to a console as it gets: one CPU thread in lockstep with the GPU,
the console's clock, the MMU, the data cache and floating-point results emulated exactly, and frame
buffer copies written to memory. That is slow, and right for tests and crashes.

`--play` trades exactness for speed: two threads, no cache emulation and Dolphin's GPU shortcuts. Use
it to play. Either way Dolphin's frame times only hint at problems.

`--pad ds4` (the default) maps a DualShock 4 to Wii Remote 1 with a Classic Controller. `--pad none`
leaves the pads alone. Other options: `--until`/`--fail` to end a test run on a log line,
`--screenshot`, `--backtrace` (through Dolphin's GDB stub), `--sd-out` to copy out what the run
wrote. `XI_DOLPHIN` names Dolphin's executable.

Dolphin hides some console faults: it does not clip at the far plane, accepts socket calls the console
rejects and times nothing exactly. Check a fix on a console.

## Controls

The Wii Remote and its Classic Controller act as the PC client's gamepad and mouse. The game's own
button map is unchanged.

| Classic Controller | The game (PC default map) |
| --- | --- |
| A / B | Select, confirm / Cancel |
| X / Y | Active window / Main menu |
| L / R | Autorun / Soft keyboard |
| ZL / ZR | Macro palettes (Ctrl / Alt) |
| + / - | Logout menu / Hide menus |
| Sticks, D-pad | Move, camera, menu directions |
| HOME, held 1 s | Back to the loader |

| Wii Remote | Does |
| --- | --- |
| Pointing at the TV | The mouse cursor |
| A / B | Left / right mouse button |
| + / - | Mouse wheel |
| D-pad | The gamepad's D-pad |
| 1 / 2 | Left / right stick press (Heal or lock target, change view) |
| HOME, held 1 s | Back to the loader |

There is no keyboard. The game's own soft keyboard (R) is the only way to type. `FFXI_WII_PAD=0`
turns the controllers off.

## Speed features and their switches

These are on by default. Each has a switch back, set as an argument (`FFXI_X=0`) or in `run.args`.
`FFXI_LEVERS=list` logs every lever, and `FFXI_LEVERS=<name>=<value>` sets one by name.

| Feature | Switch |
| --- | --- |
| Zone draws on GX: display lists, the zone instance natively, draws as list calls | `FFXI_GX_ZONE`, `FFXI_GX_WORLD`, `FFXI_GX_ZONE4` |
| The zone's packet runtime, and its fast path | `FFXI_GX_ZPKTX=0`, `FFXI_GX_ZPKT_FAST=0` |
| Native GX zone draws, with a fallback per submesh | `FFXI_GX_ZONEGX=0` |
| Native GX lighting on terrain strips | `FFXI_GX_ZONEGX_MARKET_LIGHTS=0` |
| Zone lists keyed without fog values | `FFXI_GX_ZONE4_FOGKEY=1` (the old key) |
| Zone lamps lit by GX, the zone cull | `FFXI_GX_LAMPSGX`, `FFXI_GX_ZONECULL` |
| Bright vertex-coloured strips lit by GX | `FFXI_GX_BRIGHTVTX=0` |
| Characters drawn natively, vertices read by index | `FFXI_GX_CHARS`, `FFXI_GX_CHARS_NRM` |
| Characters on the packet runtime | `FFXI_GX_CPKT=0` |
| Skinning in paired singles, and by GX's matrix palette | `FFXI_GX_SKINPS=0`, `FFXI_GX_PALSKIN=0` |
| The player's silhouette natively | `FFXI_GX_CHARS_SIL=0` |
| Native posing in single precision | `FFXI_KZPOSE` |
| The ground shadow walked natively | `FFXI_GX_SHADOWRX=0` |
| The native writer for DrawPrimitiveUP (interface, shadows, names) | `FFXI_GX_UPWRITER=0` |
| Lights derived once per light and view | `FFXI_LIGHTCACHE` |
| Matrix math, environment getters and `_ftol` natively | `FFXI_MATHFAST=0`, `FFXI_ENVGET=0`, `FFXI_FTOL` |
| Fast exact `sqrt` and `sqrtf` | `FFXI_WII_FASTSQRT=0` |
| The PS2's character cap of 15, nearest first | `FFXI_WII_CHARS_MAX=24`, `FFXI_NEARFIRST=0` |
| The PS2's object cap, and off-screen actors not posed | `FFXI_DISPOBJ=0`, `FFXI_PS2_POSE=0` |
| A MEM2 floor for the zone lists | `FFXI_GX_MEM_FLOOR_KB=0` |
| `GX_PixModeSync` before TEV register loads (fixes crowd colours) | `FFXI_GX_TEVREGSYNC` |
| Speculative cache access | `FFXI_WII_SPD0=0` |
| Freed heap pages dropped, and the write-behind cleaner | `FFXI_WII_DISCARD`, `FFXI_WII_CLEAN=0` |
| x87 compares fused into one C compare (at translation) | `XI_RECOMP_X87CMP=0` |
| Hot code first in `.text` (at link) | `XI_WII_LAYOUT=none` |
| One copy of each texture: the GX copy kept, the guest's freed (mip levels too) | `FFXI_D3D_TEX_ONCE=0` |
| The texture arena compacted while its largest free piece is 1.5 MB or less | `FFXI_GX_COMPACT_KB=0` |
| The memory alert (no free piece of 1 MB): one load opened a frame | `FFXI_PS2_MEMALERT=0` |
| Idle resources freed while the memory alert is up | `FFXI_PS2_RESFREE=0` |
| Fixed MEM2 arenas for the characters' arrays and the zone lists | `FFXI_WII_ARENA_CHARS_KB=0`, `FFXI_WII_ARENA_ZONE_KB=0` |

Built but off: `FFXI_WII_GHEAP_DISCARD` (size-class heap frees), `FFXI_PS2_RESFREE=1` (resources
freed at their last release, not only under the alert), `FFXI_WII_DATDIRECT` (sector-direct DAT reads) and
`FFXI_GX_CREATOR_PRELIT` (a direct writer for character creation).

Other useful switches: `FFXI_WII_GFX=0` (draw nothing), `FFXI_WII_WIDESCREEN=0|1`,
`FFXI_WII_SWAP_MB` (the swap file's size), `FFXI_WII_STACK_KB` (thread stacks), `FFXI_WII_PROFILE`
(a sampling profile into the log) and `FFXI_WII_TIMEOUT` (end a test run after that many seconds).

## Known limits

- **Slow.** Well short of 30 fps in crowds and character creation. Loading pauses while the pager
  reads from the card, more so on a slow or tired card.
- **Memory is tight.** In big crowds MEM2 can run low. Some character meshes then fall back to the
  game's own, slower skinning.
- **No keyboard.** Chat is typed with the game's soft keyboard only.
- **No GameCube pad or USB keyboard.**
- **IOS quirks.** A blocking socket call stalls every thread, and an SD write can stall for a long
  time on a tired card. The way out is bounded at every step and a watchdog finishes it. If the
  screen shows a row of coloured squares on exit, they mark how far the exit got.
- **Dolphin is a crash filter only.** Its timings and some of its pictures differ from a console's.
- The game's files must be on the card or a USB drive. The Wii does not read them over the network.

## Credits

The Wii port was made by [@wize-logic](https://github.com/wize-logic), with xiwl, the launcher, the
resident loader and the updater. The launcher's font is DejaVu Sans (its licence is in
`platforms/wii/launcher/DejaVu-LICENSE.txt`).
