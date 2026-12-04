# Running `host64`

`host64` does what the retail launcher and COM do on Windows: it maps the game's DLLs, starts
them, and runs the game with its own gamecore in place of the retail one. Options are
`--name value` pairs. To build it, see [Building](building.md). Every in-game setting is in the
[options catalog](options.md).

```
build/host64 --game <FINAL FANTASY XI folder> [options]
```

## The sign-in screen

Without a way in on its command line (`--session`, `--pol-status stdio`, or `--user` with a
password or token), `host64` shows its own sign-in screen first.

- It uses the game's UI art from the install (window themes, font, title art; `host/ui/datui.c`),
  in the window the game then takes over.
- It signs in to a **LandSandBoat server** (username, password, one-time code).
- Its **Settings** hold the server, the window theme, and whether to remember the password (in the
  macOS Keychain, the Windows Credential Manager, or the Secret Service on Linux).

It keeps its files in its data folder (or `--data-dir`):

| system | data folder |
| --- | --- |
| macOS | `~/Library/Application Support/xi-on-anything/FFXI/` |
| Windows | `%APPDATA%\xi-on-anything\FFXI\` |
| Linux | `~/.local/share/xi-on-anything/FFXI/` |

The data folder holds:

- `signin.cfg`
- `settings.reg`: the display settings, written once with defaults
- `saved.reg`: the game's own saves
- `modern.cfg`, `addons.cfg` and the addon folders (`xi`, `ashita`, `windower`)
- `textures/` (optional)
- `patch.<version>.ver`, for an install without a `patch.ver`
- `entryz.dic`, an empty name dictionary that character creation needs, for an install without
  the viewer's
- `host64.log`, when started from Finder
- `background.png`/`.jpg` behind the screen (optional)

Closing the window or Ctrl+C quits at any point (on macOS also Cmd+Q and the Dock's Quit).

The button art is the screen's own (`tools/make_ui_art.py`, `assets/ui/`);
`third_party/stb/stb_image.h` (public domain) reads pictures.

## Signing in from the command line

To sign in to a LandSandBoat server without the sign-in screen:

```
build/host64 --game ~/SquareEnix/"FINAL FANTASY XI" \
    --server <server name> --user <account> \
    --reg assets/ffxi.reg --reg-overlay build/settings.reg --dats ~/FFXI/DATs
```

## Options

| option | what it does |
| --- | --- |
| `--game <folder>` | **Required**, except in a macOS app bundle with an `FFXIGameFolder` default. The `FINAL FANTASY XI` folder, with the viewer folder beside it if the install has one. On macOS both are mounted where a retail Windows install puts them. |
| `--server <name or a.b.c.d>` | Where the game's servers are. The lobby and every other host under the game's domain resolve here, not through DNS; the LandSandBoat sign-in connects here too. Default `127.0.0.1`. `--lobby` is an older name. With `--session` or `--pol-status` it names a private PlayOnline server: the launcher signed in there, and the game's hosts go there too. |
| `--session <V>` | A session value (16 characters, or 32 hex digits) from a launcher that signed in and keeps the sign-in open while the game runs. Skips the sign-in screen. The game's hosts resolve through DNS, unless `--server` is given (a private PlayOnline server). |
| `--auth <block>` | With `--session`: the 0x34-byte authCode block the game sends its lobby (104 hex digits), as the launcher made it. Passed to the game unchanged. Without it the block is zeros, which a LandSandBoat lobby accepts. |
| `--pol-status stdio` | For a launcher that holds a PlayOnline session, in place of `--session`. The game's own PlayOnline requests go to the launcher, as retail's core sends them: the status requests (the lobby's, which brings the session value; the one naming the character at character select; the one on leaving the world) and the message client's (list, read and delete messages, which the game keeps under the Viewer's `pub\homeNN\msg` folders). One line out on stdout per request, `[pol-req] begin <id> <verb> <data hex>`, and one back on stdin, `pol-req <id> <result> [<payload hex>]`. `FFXI_POL_CONTENTS` carries the member's content table (64 records of 0x68 bytes, 13312 hex digits), `FFXI_POL_HANDLES` its handle table (64 records of 0x28 bytes, 5120 hex digits) and `FFXI_POL_STATUS` its status, id and the key its ids are kept under (`<handle> <chr> <mode> <openstat> <class> <id hex> <key hex>`), as the game's core hands them out. The game's hosts resolve through DNS, unless `--server` is given (a private PlayOnline server). |
| `--user <account>` | Sign in to a LandSandBoat server with this account before anything loads. |
| `--pass <password>` | The account's password. Without it, `host64` reads `FFXI_PASSWORD`, else the sign-in screen asks. Prefer those: a password on the command line lands in your shell history. |
| `--otp <code>` | The two-factor code, for an account that has one. |
| `--login-token <token>` | A single-use token from a server's own launcher (a Discord login, say), in place of the password. |
| `--trust on\|off` | xiloader's "trust this computer": after a two-factor code, the server hands out a token that replaces the code for 30 days. It is kept in the keychain per `--server` name and account (the sign-in screen's Settings has the same switch). Without `--server`, or without a password store (a Linux desktop with no Secret Service), nothing is kept. |
| `--authport`, `--dataport`, `--viewport` | LandSandBoat's ports, by default 54231 (sign-in, TLS), 54230 (data), 54001 (lobby view). With loader 3 and later, the data and view ports speak TLS too: `host64` opens the data connection over TLS and carries the game's view connection to the server through a TLS relay on 127.0.0.1. |
| `--loader-version <a.b.c>` | The loader version sent at sign-in, `2.2.0` by default. LandSandBoat refuses a version it does not expect. When the refusal names the one it wants (current servers want `3.0.x`), `host64` signs in again with that (an `x` as 0). The sign-in screen remembers it (`loader_version=` in `signin.cfg`). The version signed in with picks the lobby's protocol: TLS on the data and view ports from 3 on, plain TCP before. With `FFXI_LSB_SESSION` there is no sign-in here, so this option picks it. The Xbox app and the browser build have no TLS lobby: against a loader 3 server they stop at sign-in with a message. |
| `--reg <file.reg>` | A registry export to load (up to 8; later files win). The game reads its settings (resolution, window mode, sound) from its registry keys. Start from this repo's `assets/ffxi.reg`. |
| `--reg-overlay <file.reg>` | Where the game saves settings it changes. Loaded after the `--reg` files, which are never rewritten. |
| `--data-dir <folder>` | Where `host64` keeps its own files (see above). Default: the sign-in screen's data folder; with no sign-in screen, none (the `patch.<version>.ver` and `entryz.dic` then go beside `host64`). |
| `--reg-final <file.reg>` | Loaded after the overlay, so it wins over what the game saved (up to 8). Without one, `<data dir>/settings.reg` is loaded here. |
| `--dats <folder>` | DAT overlays, the way XIPivot does them (up to 8; the first folder given wins). See below. |
| `--textures <folder>` | A texture pack: high-resolution replacements for the game's textures (up to 8; the first with a texture wins). Default `<data dir>/textures`. The bundled packs come after these. |
| `--user-dir <folder>` | The game's `USER` folder (settings, macros) here instead of in the install. |
| `--fps-divisor <n>` | The game's frame divisor: `1` is 60 fps (the default here), `2` is 30 fps as shipped, `0` uncapped. Uncapped keeps the world at its speed in game builds with frame sites (`tools/version/frame_sites.py`); in others the world runs as fast as the frames (for measurements). `--fps-limit <n>` holds uncapped to n a second. The 2009 and 2010 clients have no divisor: `1` runs their frame loop at one sixtieth in the world (`frame60`), the title and lobby at 30. |
| `--features` | Print which of `host64`'s additions this game build has, as JSON (`id`, `title`, `on`, `why`), and exit. From `recomp/meta/features.json`; see [Features by client build](options.md#features-by-client-build). |
| `--ui-aspect <w:h>` | Keep the interface at this shape, full height and centered, in a wider window (`16:9` on an ultrawide), not stretched. The 3D world still fills the window. The mouse is mapped to match, so the sides can't be clicked. Off by default; an app bundle's `FFXIUIAspect` key sets the default. Best with a 16:9 menu resolution (960x540). |
| `--nameplates fix\|off` | The names over characters' heads. The game sizes them by the window's width and height, so they widen with the window (1.8 times at 3440x1440). `fix`, the default, keeps their 4:3 shape. Only builds with a `nameplate_scale` hook in `recomp/meta/builds.json`. |
| `--nameplate-scale <s>` | Their size: `1.25`, or across x down (`1x1.2`). 1 by default. |
| `--draw-distance <k>` | How far the world is drawn: a factor from 0.5 to 20 (1 as the game draws), or world x characters (`3x1.5`). |
| `--lod near\|game` | `near`, the default, draws the world's most detailed models at every distance; `game` lets the game pick. |
| `--cexi off\|items\|full` | A CatsEyeXI-style server's custom item and gear ids (`items`), and its spells and abilities too (`full`). Off by default. |
| `--addon-harness <script>` | Developers: run addons with this script, without the game (`host/addons/harness.c`). |

The game writes its `USER` folder in the install unless `--user-dir` moves it. If host64 can't
write there (a retail install in Program Files), `USER` moves to `<data dir>/USER`. The first time,
it copies the install's `USER` there, and on Windows the VirtualStore's copy over it. Nothing else
in the install is written. The registry's install paths are set to where the game is. An install with no
`patch.ver` (common for private servers) gets `patch.<version>.ver` for its build's version, in the
data folder, else next to `host64`.

## DAT overlays (`--dats`)

Private servers often ship their own DATs: era item and spell text, zones, menus. `--dats` loads
them without touching the install. A folder can be:

- **one overlay**: it holds `ROM`, `ROM2`, …, `sound`, `sound2`, … folders laid out like the
  install's; or
- **a folder of overlays**: each subfolder that holds those is an overlay, in name order.

```
DATs/
  era-dats/
    ROM/301/12.DAT
    ROM2/14/5.DAT
    ROM255/6/1.DAT
```

When the game opens a path through a `ROM<n>\` or `sound<n>\` folder, `host64` looks for the rest
(`ROM2\14\5.DAT`, ignoring case) in the overlays first, then in the install. Folders only in an
overlay (`ROM255` above) work too. Overlays are indexed once at start-up, and the log lists each:
`[recomp] dats: era-dats, 163 files`.

## Reporting stutter

A frame trace records every frame for a while: how long each part took, what
the frame pacer did, which display refresh showed it, and how far the player
and camera moved. Ask a player who sees stutter for one:

1. In the world, where it stutters, type `/frametrace` in chat. It records for
   60 seconds (`/frametrace 120` for longer, `/frametrace stop` to end early).
   Keep playing as usual: walk, turn the camera.
2. Send the `frametrace-<date>-<time>.csv` named in chat, and `host64.log`.
   Both are in the data folder.

Without addons, start the game with `FFXI_FRAMETRACE=60`. It starts on first
entering the world.

Read a trace with:

```bash
python3 tools/debug/frametrace_report.py frametrace-20261202-101500.csv
```

It ends with what the numbers point to. The summary at the end of the trace
is in `host64.log` too (`[frametrace]` lines).

Every back end reports its waits for the GPU, the window and the render
thread. When each frame reached the display shows only where the system
says: Direct3D 11 and 12, Metal, and Vulkan with `VK_GOOGLE_display_timing`
(most Android phones, some Linux drivers). macOS does not time frames of a
window that is hidden.

## Environment variables

| variable | what it does |
| --- | --- |
| `FFXI_PASSWORD` | The LandSandBoat password when `--pass` is not given. |
| `FFXI_DATS_TRACE=1` | Log every file an overlay supplies: `[dats] <game path> -> <overlay file>`. |
| `FFXI_FRAMETRACE=<seconds>` | Record a frame trace from first entering the world (see [Reporting stutter](#reporting-stutter)). |
| `FFXI_PROFILE=1` | Every 2 seconds, log a frame breakdown (game code, API calls, draws, GPU time) and the most-called APIs. |
| `FFXI_FPS=0` | Hide the frame-rate overlay. A saved fps setting from Config > Advanced has the last word. |
| `FFXI_FPS_LIMIT=<n>` | Hold uncapped frames to n a second, over the setting. |
| `FFXI_DISPLAY_PACE=1` | Time frames to the display's refreshes (experimental, off by default). Where the graphics back end says when frames go up and can hold one for its refresh (Metal), each frame is aimed at a refresh and the world moves by the time between them, so motion on screen stays even. `/framepace` shows its state, `/framepace on` or `off` switches it in game. |
| `FFXI_BG_FPS=<n>` | Hold uncapped frames to n a second while another app has the focus (30; 0 never). |
| `FFXI_FX_FILE=<file>` | The saved graphics settings file, in place of `fx.txt` in the cache folder. |
| `FFXI_ADDONS=0` | No addons. |
| `FFXI_BUNDLED_TEXTURES=0` | Skip the bundled texture packs. |
| `FFXI_GPU=<name>` | Vulkan: prefer the GPU whose name contains this. |
| `FFXI_RT_OFF=1` | Vulkan: no ray tracing. |
| `FFXI_NET_TRACE=1` | Log every connect and the first bytes of every packet; `2` logs whole packets. It logs sign-in hashes too. |
| `FFXI_D3D12_DEBUG=1` | Direct3D 12 debug layer. |
| `FFXI_VK_VALIDATION=1` | Vulkan: the Khronos validation layer. |
| `FFXI_VK_LOADER=<path>` | Vulkan: the loader SDL opens for the window, and the renderer uses (`libvulkan`). On a Mac, Homebrew's is tried next, then SDL's own search. The start line names the loader in use. |
| `FFXI_DISCORD=0` | No Discord Rich Presence. |
| `FFXI_DISCORD_NAME=0` | Rich Presence without the character's name (jobs and zone only). |
| `FFXI_DISCORD_APP_ID` | The Discord application the presence is shown as, in place of the built-in one. |
| `FFXI_DISCORD_SERVER` | The server name the presence shows, in place of `--server`. The launcher sets it. |
| `FFXI_DISCORD_START` | When the presence's elapsed time starts, in Unix seconds. The launcher passes the time it opened. |
| `FFXI_PROBE=gpu` | Read the game's 16×16 occlusion probe from the GPU. By default it answers "visible" at once, saving 7–8 ms a frame. |
| `FFXI_PROBE_DRAW=1` | Draw the characters' occlusion probes though nothing reads them. By default the 2025-11-12 build skips them: up to 3 ms of GPU time a frame in crowds. |
| `FFXI_FADE_SCISSOR=0` | Composite a fading character's scratch target over the whole scene, not just the part it was drawn in. |
| `FFXI_DRAWLOG=<file>` | While `<file>.go` exists, write the next frame's draws to `<file>` (guest-stack return addresses, texture, vertex box), then remove `.go`. Shows which game code draws what. |
| `FFXI_GPU_TIMES=<file>` | Vulkan: GPU timestamps around each run of draws from one game call site, each effects pass, the sun maps and present. Each second, `<file>` gets the GPU time and draws per site (`t <epoch> frames <n> gpu_ms <ms>`, then `<site> <ns> <draws> <runs>`; a site is the draw's return address, with the next return address up the stack above it). |
| `FFXI_ASYNC_READBACK=1` | Small read-only surface locks take the newest finished copy instead of waiting for the GPU. |
| `FFXI_VSYNC=0` | Never wait for the display, to measure frame rates past its refresh rate. |
| `FFXI_NATIVE_GEOMETRY=1` | Skin characters with SSE-order kernels (NEON or SSE2, `runtime/portable/geometry/geometry_simd.c`) instead of the translated x87 code, on builds with a verified layout (2025-11-12). Same output as the original's SSE path; no measured FPS gain on desktop. |
| `FFXI_TEXLOAD=0` | Build zone textures' DXT blocks and normal maps with the translated D3DX and game code instead of `host/texload.c`'s C. Both give the same bytes; the C cuts a zone change's frameless stretch from about 700 ms to 270 ms. `FFXI_TEXLOAD=check` runs both on every block and normal map and logs the counts per zone change and any difference. |
| `FFXI_TEXCACHE=0` | Load every zone texture's surfaces with D3DX instead of `host/texcache.c`'s pack. The pack, `<data dir>/texcache.pack` (the cache folder without one), keeps the bytes of each D3DX surface load the game makes, keyed by a hash of its source bytes, formats and sizes, so a zone visited before skips D3DX: its loads take about 4 ms instead of about 110 ms. A damaged or partial pack is cut back to its last whole batch and those loads are written again; a pack from another FFXiMain.dll starts over. `FFXI_TEXCACHE=check` runs D3DX on every hit too and logs any difference from the pack. Each zone change logs its hits, misses and time as `[texcache]`. |
| `FFXI_TEXCACHE_MB=<n>` | The pack's size limit in megabytes (default 1024). Twelve outdoor zones and the sign-in filled 45 MB, so the default holds about 250 zones. A zone change whose new loads would pass the limit starts the pack over. |
| `FFXI_CACHE_DIR` | Where `fx.txt` and the pipeline cache go. Default `~/Library/Caches/FFXI` on macOS, `$XDG_CACHE_HOME/FFXI` (or `~/.cache/FFXI`) on Linux, `%LOCALAPPDATA%\FFXI` on Windows. |
| `FFXI_RECOMP_TRACE=1` | Log every shim call, and every failed `CreateFileA` / `FindFirstFileA` path. |
| `FFXI_RECOMP_MISSING=1` | Log imports that have no shim. |
| `MTL_DEBUG_LAYER=1` | Metal API validation. |
| `FFXI_GI_ZONE_WAIT=1` | Metal: the game's thread waits for the bounce light's zone structure at a zone change, as before. By default it is built while frames go on, without bounce light until it is ready. |
| `FFXI_SCENE_PIPE_SYNC=1` | Metal: build the scene renderer's pipelines in place, the game waiting. By default they build in the background (the nearest ready one draws meanwhile), and the ones built before are built again at start-up. |
| `FFXI_IO_UNLOCK=0` | Keep the guest lock while a file is opened or a folder listed, as before. By default other guest threads run meanwhile, as they do during reads. Frame traces show the game thread's wait for the lock as `lock_ms`. |
| `FFXI_GT_HOLD_LOG=1` | When the game thread waits over 5 ms for the guest lock, log (`[gthold]`) the longest hold by another thread meanwhile: its thread, how long, and the shim and caller it took and let go of the lock in. |
| `FFXI_LOCK_YIELD=1` | A thread waiting for the guest lock spins through the scheduler before it sleeps, as before. By default it spins on the CPU. |
| `FFXI_LOCK_FIFO=1` | Hand the guest lock on in strict ticket order, as before. By default a free lock goes to a waiter that is running, the game thread first, and a thread kept waiting over 2 ms goes ahead. The Wii and the Switch always use ticket order. |
| `FFXI_THREAD_QOS=0` | (macOS) Leave guest threads at the class they start in. By default they are raised to user-initiated, so they run on fast cores and wake on time. |
| `FFXI_SKY_EASE=0` | With `sky_chase` 2, show the clock's or the game's sun and moon at once, as before. By default the shown light turns at most 30 degrees a second, fades out and in over a larger change, and the clock moves to match the game's light when they stay apart. Frame traces show the fade as `sun_fade`. |
