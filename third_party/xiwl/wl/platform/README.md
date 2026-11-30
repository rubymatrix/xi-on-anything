# wl/platform

The platform layer: what a program needs from the console (memory, threads, files, video, GX, audio,
input, the system's buttons, logging) behind one header, `platform.h`, and a few smaller ones, with a
backend for the Wii and one for the host. Every xiwl module that touches the console goes through it;
the Xbox runtime (`xbox/runtime`, `xbox/kernel`, `xbox/gpu`) is its largest user.

Target `wl_platform` (alias `xiwl::platform`), depends on `wl_base`.

| Platform | Backend | Links |
|---|---|---|
| `wii` | `wii/*.c` over libogc 3.1 | fat, wiikeyboard, wiiuse, bte, aesnd, asnd, ogc, m |
| `host`, `ppc-be` | `host/*.c` over POSIX | pthreads only (no SDL, no GL) |

**The Wii backend** calls libogc (its tuxedo kernel, libfat, libaesnd, libwiiuse) where a Nintendo title
calls the SDK. libogc is checked against the SDK, not trusted: where one of its calls does not do what the
SDK's does, the backend does what the SDK does ("libogc vs the SDK"). Each rule the code keeps cites where
it comes from (document, section, page): the RVL SDK 3.2's guides and function reference (GX.pdf, VI.pdf,
the OS guide, the Wii Programming Guidelines), the GameCube SDK, and IBM's Broadway user's manual. The
SDK's documents are Nintendo's: they are cited here, never quoted.

**The host backend** is for tests. It keeps the API's contracts, so that the portable logic (the rings,
the IO thread, the heaps, the present queue, the menus, the profiler's tools, the network over loopback)
runs under ctest on x86 and, in the `ppc-be` build, in the Wii's byte order and frame layout under
qemu-ppc, where `tools/qemu_icount.py` counts instructions. What it models: memory regions sized like the
console's arenas (20 MiB and 52 MiB; fixed MEM2 claims at their address), files under a directory per
device, GX as a record of what was asked (drawn in software when `wl/gxsoft` is set as its renderer), the
audio output as blocks a test asks for, input and the system's events set by the test, pthreads behind
the thread handles. What it does not model: the data cache and its coherence with the GPU and DMA (the
cache helpers only check alignment), interrupts and the retrace (the retrace hook is never called),
priority scheduling (priorities are checked and ignored; the host's scheduler is preemptive and
multicore), IOS, the processor's and the GPU's counters, the sampler, the GPU's timing and its hangs, the
memory interface's faults. A host test that passes says the logic is right; it is not evidence of what
the console does. The console is checked on the console: the console runner (`tests/console`,
`wl_console_tests`; `ctest -L dolphin` runs it in an emulator as a smoke run), the log lines each section
names, and card apps with the switches below.

**Switches.** A behaviour that alters timing, memory or what is drawn has an off switch: an empty file in
the program's folder, read at start (`wl_platform_os_options`, `wl_memfast_options`, `wl_sdk_ogc_options`,
the GX layer's `WlGxBisect` through `wl_gx_bisect_set`, the audio output's `wl_platform_audio_old`), and
`WL_XB_<NAME>` on the host. The sections below name each one; `xbox/README.md`'s "Off switches"
table lists them all, with what each turns off and since when.

## Module map

Each header, what it holds, and where this README describes it. A file of `wii/` or `host/` is a backend
of the header it names.

| File | What |
|---|---|
| `platform.h` | the platform API: system events and exit, time, memory regions (and fixed-address MEM2 claims, `wl_platform_mem_claim_fixed`) and the data cache, video, GX bootstrap and state shadow, threads, files (and the folder of an application, `wl_platform_fs_find_app_dir`), entropy (`wl_platform_random_bytes`), raw input, audio output, logging |
| `mem.h`, `mem.c` | budgeted memory system: one heap per tag over MEM1/MEM2, double-buffered frame arena, scene arena stack, leak reports |
| `mem_heap.h`, `mem_heap.c` | the tagged-heap core (first fit, coalescing, 32-byte headers, deterministic); blocks from the top end for short-lived ones (`wl_heap_alloc_top`: man mem/exp_heap, "Allocating Memory Blocks from the Top of the Heap Region") and a debug free-fill checked at the next allocation (`wl_heap_set_fill`: man mem/common_heap, MEM_HEAP_OPT_DEBUG_FILL) |
| `heap_overflow.h`, `heap_overflow.c` | the overflow heap's portable core: an allocator that is tried first, and a `wl_mem` heap that takes what it cannot hold (ownership by address, realloc between the two, any alignment); see "malloc that spills into MEM2" |
| `heap_sites.h`, `heap_sites.c` | who holds the heap: live blocks counted by the two return addresses that asked for them (the small ones by size), with the sites that held the most at the peak of the bytes live, for the wrapped `malloc`'s report and the host's (`wl_platform_heap_track_sites`); see "malloc that spills into MEM2" |
| `memfast.h`, `wii/memfast_wii.c` | memcpy, memmove, memset and memcmp for Broadway: a cache line a loop in 8 word loads and stores, dcbz on each whole destination line, misaligned sources at the aligned speed, up to 64 bytes without a loop; every Wii program's through `--wrap` (see "memcpy & co. on Broadway") |
| `mem_census.h`, `mem_census.c` | who holds the host's heap: the heap's own figures (`wl_platform_heap_info`: arena, in use, free inside, free above the top, on the Wii counting what is left above sbrk's top and MEM2's arena) and a registry of reporters that subsystems add (`wl_mem_census_add`), asked only when a census is taken (`wl_mem_census_log`); on the host `wl_platform_heap_cap(bytes)` refuses allocations beyond a cap so a run shows what would fail first on the Wii (`wl_platform_heap_exempt` leaves the host's own stand-ins out of the count; glibc only). xbox/runtime logs it (`WL_XB_HEAP_MB`) |
| `ring.h`, `ring.c` | lock-free single-producer/single-consumer ring (C11 atomics) |
| `present.h`, `present.c` | the display queue: which XFB is drawn, which wait for the GPU or their retrace, which is shown; a portable state machine that `wii/video_wii.c` drives from the retrace interrupt; see "Video" |
| `io.h`, `io.c` | the IO thread: a job ring in, a completion ring out |
| `fs.h`, `fs.c` | asynchronous file reads over the IO thread, read-speed measurement |
| `fs_posix.inc` | the file half of `platform.h` on unbuffered POSIX fds, shared by both backends; a backend's own read of a file (`fs_fast_read`: the Wii's straight from the SD card) comes first |
| `fat_map.h`, `fat_map.c` | a FAT16/32 volume's geometry (found as FatFs finds it: sector 0 or the MBR's first FAT partition) and a file's clusters as runs of sectors; `wl_fat_read` reads a mapped file in transfers of whole runs straight into the caller's buffer (a part sector through a bounce, an unaligned buffer by a shift). Reads through a function; tests: `test_platform_fat_map` (synthetic volumes made as they are read) |
| `fs_speed.c` | `wl_fs_speed_compare` (`fs.h`): the SD card's reads through libfat against reads straight from the card on one big file (sequential, 64 KB anywhere, 4 KB pages anywhere), logged |
| `file_replace.h`, `file_replace.c` | `wl_file_replace`: replace a file with a copy written beside it (`<file>.wtmp`, synced by the caller), so that a cut leaves the old file or the new one whole; where rename cannot replace a file (FAT) the old one goes aside as `<file>.wold` for the moment between the two renames (`wl_file_replace_aside`, which a host test calls directly). `wl_file_recover(root, depth, fn, user)`: the sweep for the next start, which puts a `.wold` back where its file is missing, drops it where it is not, and drops half-written `.wtmp` copies. POSIX paths, any directory (`sd:/...` under libfat too); tests: `test_platform_file_replace` |
| `dircache.h`, `dircache.c` | `WlDirCache`: directory listings read once, for resolving a name written in another case than the file system has it (`wl_dircache_spelling`: the entry written as it is, else the first that differs in the case only, else as written). Up to 64 folders of 512 entries; a folder not there stays not there, one too large is never kept (the caller looks into it); a file made or removed since the listing was read is answered as the case of a letter only. Thread-safe; the lister is replaceable. Tests: `test_platform_dircache` |
| `posix.h`, `posix.c` | `wl_posix_pread`, `wl_posix_pwrite` (a seek, the transfer and a seek back under one lock, so the descriptor's position is left alone), `WlPlacedReader` (`wl_posix_placed_open`, `_pread`, `_release`, `_close`: a descriptor read at offsets that remembers where it stands, so that a read that starts where the last ended is one `read` with no seek, where `wl_posix_pread` is three, each of which on FAT follows the file's chain of clusters) and `wl_posix_pause`: the POSIX calls devkitPPC's newlib declares and does not define; `wl_posix_sysconf`, sysconf's memory and processor answers for the console; `wl_posix_thread_set_priority` and `wl_posix_thread_set_relative_priority`, a pthread's priority (devkitPPC's `pthread_create` starts every thread at libogc's lowest, 127, and ignores attributes; the definitions are `wii/thread_wii.c`'s and `host/thread_host.c`'s). `wii/posix_wii.c` defines the C library's `pread`, `pwrite`, `pause` and `sysconf` over them, as weak symbols (a newlib that gains them wins), so a program calls them by their own names |
| `timebase.h` | the Wii's time base (60.75 MHz) and its conversions to microseconds and milliseconds with no 64-bit division (`wl_timebase_us`, `wl_timebase_ms`: long division in base 2^16 by a constant, exact for every count; `wl_udiv64_16` for another divisor under 65536), and `wl_timebase_read` (`mftbu`/`mftb` in place, without libogc's call); `wl_platform_time_us` and `wl_platform_time_ms` use them |
| `input_shape.h`, `input_shape.c` | the raw input in the ranges an application wants, with no libogc in it: sticks over their real travel (a GameCube stick's full deflection is 87, the C stick's 74), triggers 0..255 (the Classic Controller's are 5 bits, the GameCube's start at 30), and the Remote's pointer (position across the screen, a short loss held, a play radius against tremor, a dead zone box and a turn ramp) |
| `input_reports.h`, `input_reports.c` | a Wii Remote's reports of one frame folded into one reading, with no libogc in it: every button pressed in any report, the pointer's mean over the reports that had one, the acceleration's peak, the Nunchuk's readings (`wii/input_wii.c` feeds it from `WPAD_ReadPending`); and a GameCube pad's samples taken at every retrace folded into the poll's look (`WlPadTracker`) |
| `input_gesture.h`, `input_gesture.c` | a Nunchuk's forward thrust found in its accelerometer's readings by a change over a short window after a rest, not by a size; no libogc |
| `tev.h`, `tev.c` | TEV programs as data: stages (inputs a b c d, op, bias, scale, clamp, output register, order, swap tables, konst selections), the helpers a translator allocates with (konst slots, register pool, resource merging), a validator, a software evaluator, the fixed GX recipes as programs; see "TEV programs" |
| `backtrace.h`, `backtrace.c` | return-address backtraces for the 32-bit PowerPC frame layout: a portable walker over a read callback, `wl_platform_backtrace` for the running thread, `wl_platform_log_backtrace` for a "where from" log line; see "Finding faults" |
| `profile.h`, `profile.c` | the sampling profiler: a ring of samples (the interrupted pc, link register, thread and the return addresses up its stack), the text dumps, the jitter; `wii/profile_wii.c` is the sampler over libogc's decrementer tick tasks; `tools/wl_profile.py` symbolizes the dumps; see "Finding faults" |
| `overlay.h`, `overlay.c` | drawing for a frame overlay: rectangles, outlines, gauges and text in a built-in 5 by 7 font, as quads through `wl_gx_draw`; see "Frame overlay" |
| `home_menu.h`, `home_menu.c`, `home_menu_draw.c`, `home_internal.h` | the HOME button's menu and the Wii's notices (a Remote with nothing to move with, a weak battery) as a state machine with no console in it, configured by `WlHomeConfig` (texts, an optional reset item, the Classic Controller's buttons, times), and its drawing through the overlay; see "HOME menu and wrist strap reminder" |
| `strap_screen.h`, `strap_screen.c`, `strap_screen_draw.c` | the wrist strap reminder: a plain screen at the start, the controllers ignored for a second, A goes on; configured by `WlStrapConfig`; see the same section |
| `home_shell.h`, `home_shell.c` | both of those joined to the console and the frame overlay: the sound fade, the leave, the overlay hooked only while something shows, the reminder before the menu, flags for a rumble thread |
| `audio_gain.h`, `audio_gain.c` | the audio output's master gain (`wl_platform_audio_fade`): a linear ramp applied to each block after the program's fill function, and the mono downmix; see "Audio fade" and "Audio output" |
| `stop.h`, `stop.c`, `stop_backend.h` | the bring-up text console (libogc's, in one of the video's framebuffers) and the stop screen: a message on it and in the log, then a wait for HOME or START to leave; `wl_platform_missing_symbol` is what `tools/link_stubs.py` points its stubs at; `wii/stop_wii.c` and `host/stop_host.c` are the backends; see "Console and stop screen" |
| `profile_arm.h`, `profile_arm.c` | arming the profiler from a control file (`profile.txt` in the program's folder): the settings' parser, the watcher thread that waits for the program's own readiness hooks, samples for a time and writes `profile<N>.txt`; see "Arming it from a file" under the sampling profiler |
| `hwcount.h`, `hwcount.c`, `hwcount_app.c` | the console measuring itself: the Broadway's performance monitor (PMC1 to PMC4) and GX's counters read once a frame in rotating groups, medians a second, a verdict on what bounds the frame, marks and the FIFO's fill as a timeline; armed by `hwcount.txt`; `wii/hwcount_wii.c` is the Wii's machine; see "Hardware counters" |
| `net_stream.h`, `net_stream.c` | the remote log: every log line and the files a run writes sent over one TCP connection to `tools/wii_net_run.py`, off the program's threads and free when off; see "The remote log" |
| `net.h`, `net.c`, `net_internal.h` | IPv4 TCP and UDP sockets over IOS (libogc) or the host: addresses as host-order values, errors as results, poll for select, the network started in the background; `net.c` has the errno mapping and the address text; see "Network" |
| `gx_common.c` | GX helpers needing no hardware: texture sizes, sampler filter resolution, the ramp texture's image |
| `gx_shadow.h`, `gx_shadow.c` | the GX state `gx_direct.h`'s setters and `wl_tev_apply` last sent, so that a setter given the value GX holds already sends nothing (the TEV's with `WL_TEV_APPLY_CHANGES`); the host keeps the same books and counts the calls alike (`WlGxDirectStats.state_calls`, `state_sent`); forgotten by `wl_gx_invalidate_shadow`. Tests: `test_platform_gx_shadow` |
| `gx_ledger.h`, `gx_ledger.c`, `wii/gx_ledger_wii.c`, `host/gx_ledger_host.c`, `host/gx_ledger_wrap_host.c` | the GX state ledger, a verifier that a renderer's helper draws leave GX as its next primitive reads it: slots for every state a primitive can read (viewport, scissor, matrices, descriptor and formats, generators, channels, every TEV stage, swap tables, konst colours, TEV registers, maps), who wrote each last and what it held before a helper took it; at each primitive a slot it reads that a helper changed and nothing set again is a leak. Fed on the console by wrappers of libogc's GX calls (`--wrap`, here: a load and a branch a call while off), on the host by wrappers of the direct layer's setters and the TEV's apply and its stubs' state. Off by default (`wl_gx_ledger_enable`). Tests: `test_platform_gx_ledger` |
| `gx_direct.h` | GX driven directly, for a renderer beyond `wl_gx`'s recipes and its one vertex layout (an emulated GPU's: `xbox/gpu`'s NV2A backend): up to two colours and eight texture coordinates a vertex, drawn at once or a vertex at a time into the FIFO (or as the FIFO's own words, `wl_gx_direct_vertex_words`: the position's floats, each colour as 0xRRGGBBAA, the texture coordinates' floats, written as they are on the Wii; a batch of them in one call, `wl_gx_direct_vertices_words`), the transform unit's position matrix and 2x4 texture coordinate generators from a coordinate or the position (`wl_gx_direct_position_matrix`, `wl_gx_direct_texgen`; a matrix palette for skinning, `wl_gx_direct_position_matrices`' ten position matrices chosen per vertex by the index a `matrix_index` layout sends first, GX_VA_PNMTXIDX, one byte: `gx_pipe_words.h`'s `wl_gx_pipe_vertices_matrix`; a layout's `texcoords_generated` for coordinates made from the position, not sent), projective coordinates divided at each pixel (a layout's `texcoords_projected`: up to three (s, t, q) sent after the position as the normal, binormal and tangent, each through a 3x4 generator; of them, `texcoords_sphere`'s are a sphere map's direction of unit length, which the transform unit moves by (0, 0, 1), normalizes and halves about 1/2 with its second matrix), colour and alpha channels lit by the transform unit from the vertex's normal (a layout's `lit`, `wl_gx_direct_lighting`: the normal matrix, one light at infinity a channel, the signed dot product plus an ambient register, a lit channel's material the register's white or the vertex's colour (`lit_vertex`, GX_SRC_VTX), a channel adding the four extra lights and the other channels' lights too (`extra`, `shared`: up to eight), the host stub computing the same per vertex; sent first of the normal, binormal and tangent beside projected coordinates), any blend factors, its own projection, depth, alpha compare, cull, colour updates, textures on any map; it bypasses and invalidates `wl_gx`'s shadow. The first draw after `wl_gx_direct_begin` or `wl_gx_direct_flush_after` is preceded by eight vertices of zeros in its own format, the remedy for GX's transform unit hanging on a clipped primitive after an EFB copy, a token or a draw-done (libogc's `GX_Begin` sends nothing for `GX_MT_XF_FLUSH`). Attributes can be indexed (`WlGxDirectLayout.indexed`): the vertex sends a 16-bit index (`wl_gx_direct_vertex_index`, or a draw's in one call, `wl_gx_direct_vertices_index`) and GX reads the position, normal, colour or texture coordinate from an array set with `wl_gx_direct_array` (big-endian floats and colour bytes, 32-byte aligned, written back from the cache), which geometry converted once costs the processor two bytes an attribute a vertex; `wl_gx_direct_arrays_changed` says memory an array came from has changed. A renderer that sets its own vertex descriptors and formats (indexed arrays, matrix indices: a Direct3D device's) keeps the flush through `wl_gx_direct_vertex_format` (each direct attribute's size remembered) and `wl_gx_direct_flush_pending` / `wl_gx_direct_begin_format` (the strip sized by libogc's descriptor), and asks `wl_gx_direct_vertex_shape_ok` whether GX reads its vertices right (`gx_vertex.c` the sizes; `wii/gx_flush_wii.c`, libogc's GX alone, so a host harness over a stand-in links it). `wii/gx_direct_wii.c` (its stores into the write-gather pipe are the loops of `gx_pipe_words.h`: the pointer read once, a vertex of a known size without a loop counter, two indices as one 32-bit store; the words by reference two vertices an iteration with the pipe's address made in the loop's body, `wl_gx_pipe_refs2*`, unless `WlGxBisect.refs_old`; `test_platform_gx_pipe` checks every byte sent against the plain loops, `bench_gx_pipe` counts their instructions under `tools/qemu_icount.py`); `host/gx_direct_host.c` records what was asked (`host/gx_direct_host.h`) |
| `gx_target.h`, `gx_target.c`, `gx_target_internal.h` | render targets on GX's one EFB: who owns it, parking and putting back the back buffer, resolving a target into its memory, clear quads; the portable bookkeeping over a small backend (`gx_target_internal.h`: `wii/gx_target_wii.c`, `host/gx_target_host.c`); see "Render targets" |
| `gx_fifo_decode.h`, `gx_fifo_decode.c` | GX's FIFO decoded as the command processor reads it: BP, CP and XF loads, the indexed XF loads, display-list calls, the vertex cache's invalidation, primitives with their vertices (sized from the vertex descriptor and formats decoded before them), and the rules the bytes break; no libogc. The GPU hang report's window and the FIFO read back use it. Tests: `test_platform_gx_fifo_decode` |
| `gx_record.h`, `gx_record.c`, `wii/gx_record_wii.c`, `host/gx_record_host.c` | The GX recording: exactly what the program sent GX for one frame, its FIFO's bytes and every range of main memory those commands make GX read (indexed arrays from their smallest to their largest index, the TEV's textures, TLUT loads, display lists, indexed XF loads), the register file of GX's three units at the frame's start, and the console's picture of the frame, in one file for `xbox/tools/gxfifo_play` ("When the console draws otherwise: the GX recording" below). The register file and the parser (fed in pieces, BP's mask applied, the TEV's colour and konst registers apart) are free of libogc. Tests: `test_platform_gx_record` |
| `gx_statefull.h`, `gx_statefull.c` (the console's side in `wii/gx_record_wii.c`) | The diagnostic switch gxstatefull: at each frame's start every BP, CP and XF state register sent to GX again from the GX recording's shadow, none skipped (the order and the registers left out as `gx_replay.c`'s snapshot: no counter, token, copy, load or invalidate), a never-written register at its default where GX.pdf documents one (the indirect matrices, orders and scales, the coordinates' scales, the maps' TLUT words, the TEV's stages by GXSetTevOp, its colour registers, the fog's range table: Appendix B and the sections cited in the file), the rest left to the boot and listed at the first frame. The write-gather pipe flushed and its burst seen in the ring first. The builder is free of libogc; the host has no FIFO and sends nothing. Tests: `test_platform_gx_statefull` |
| `gx_replay.h`, `gx_replay.c` | A GX recording played again on a GX: the commands the console's player (`wl_gxplay.dol`) sends the real GX, made free of libogc so the host checks them byte for byte. Two passes over the records: the plan (every range the frame reads or writes, from each array's base, merged into extents laid end to end in one pool) and the play (the frame's register file sent as commands after the EFB is cleared, the TLUTs loaded, the memory records written into the pool after a drain, the commands with CP's array bases, BP's textures, copy destination, TLUT and preload sources moved; a display list sent in its place). A play stops after draw N, leaves draws out (`leave=`, `only=`), drains after every draw (`sync`: a draw's GPU time, a hang named by its draw) or invalidates the caches after every memory record (`inval`). Tests: `test_platform_gx_replay`, `test_gxfifo_player` ("When the console draws otherwise: playing a recording on the console" below) |
| `gx_rules.h`, `gx_rules.c` | GX's command stream checked against the hardware's rules: every command decoded (`gx_fifo_decode.h`), the BP, CP and XF registers tracked (BP masks applied), and each primitive's state checked against the SDK's rules (TEV, coordinate, channel and indirect counts; texture fields; TMEM regions against their banks, each other and the TLUTs loaded; TLUT alignment and stomping; the vertex descriptor against the formats and arrays; the matrix indices' two copies; EFB copies' rectangles, formats and strides; GXPixModeSync and an invalidation between a copy and a draw that reads it; the caches invalidated once a frame), each rule counted with its source and first cases; no libogc. Fed the console's FIFO with `fifoverify`. Tests: `test_platform_gx_rules` (a planted violation per rule), `bench_gx_rules` (the cost) |
| `gx_fifo_verify.h` | the FIFO read back (switch `fifoverify`): a sampled indexed primitive's bytes as its writer meant them, built apart from the pipe's loops, found in the bytes read back from the FIFO. Tests: `test_platform_gx_fifo_verify` |
| `tex_trace.h`, `tex_trace.c` | the texture event trace (switch `textrace`, `WL_XB_TEXTRACE` on the host): what happened to every texture a picture shows, in a long ring of lives (made, evicted, freed, stood in) and a short ring of uses (binds, TLUT loads, invalidations, EFB copies), dumped to `textrace-<N>.txt` (`<prefix>textrace-<N>.txt` after `wl_tex_trace_name`: the run's name) for `xbox/tools/tex_trace.py`; off, a hook is one load and a branch. Tests: `test_platform_tex_trace` |
| `video_mode.h`, `video_mode.c` | the video mode the console's settings ask for, a pure function of them (TV standard, progressive scan with a component cable, EuRGB60, 16:9, display position); see "Video". Tests: `test_platform_video_mode` |
| `shutdown.c`, `shutdown_internal.h` | leaving the program: the shutdown hooks (`wl_platform_shutdown_hook`), the wind-down every `wl_platform_exit` starts with (hooks newest first, the audio output and the motors stopped), and the system watcher, the thread that serves the reset and power buttons (`wl_platform_system_watch_start`); see "Leaving the program" |
| `gx_fifo.c` | `wl_gx_fifo_bytes`: the GX command FIFO's size, from the budget of `WL_TAG_GXFIFO` |
| `stack.c` | stack depth measurement: a fill pattern and the high-water mark (`wl_platform_stack_used`) |
| `sdk_ogc.h`, `sdk_ogc.c`, `wii/sdk_wii.h`, `wii/sdk_<area>.c` | the SDK-faithful replacements of the libogc calls that do not do what the SDK's do (GX display-copy scale, OS mutex owners and interrupt locks, VI framebuffers, the SD lock), each area with a switch; see "libogc vs the SDK" |
| `wii/` | libogc backends (`heap_wrap_wii.c` wraps newlib's malloc family for the overflow heap and includes no libogc header; `tev_wii.c` applies a TEV program to GX): 64-bit atomics (the libatomic calls compilers make; Broadway has no 8-byte atomic instructions), thread-local variables (`__emutls_get_address` for `-femulated-tls`), the crash report (and the backtrace it uses, `backtrace_wii.c`), the exit tracer (`trace_wii.c`), network (`net_wii.c`, libogc's `net_*`), audio (AESND/ASND), exit and system buttons, fs (libfat, IOS 58), gx (with an optional EFB alpha, `wl_gx_set_efb_alpha`; `gx_target_wii.c` is the render targets' copies and quads), input (WPAD/PAD/keyboard), log sinks, mem, entropy (`random_wii.c`: the time base, not cryptographic), threads (LWP), video |
| `host/` | stubs: backtrace (the real chain on ppc-be, none elsewhere), net (POSIX sockets), audio (test renders blocks), fs (devices map to directories), gx (records draws; `gx_target_host.c` records the render targets' operations, `gx_direct_host.c` the direct layer's, each texture map as GX holds it, and with `WL_XB_GXSTUB=count` (`wl_host_gx_direct_count_only`) the vertices counted, checked for size and stored as `wii/gx_direct_wii.c` stores them (`gx_pipe_words.h` into one word), not decoded, so a ppc-be count is the Wii's work; a renderer set with `wl_host_gx_set_renderer` (`host/gx_renderer_host.h`) is handed every primitive, EFB copy, quad, frame and peek with the state recorded, and on being set the EFB format `wl_gx_set_efb_alpha` last chose, as wl/gxsoft's software GX draws them; the render targets' quads leave the recorded state as the console's leave GX's), input (preloaded state), mem (malloc'd regions), system and log, tev (records the last applied program), entropy (getrandom, /dev/urandom), threads (pthreads) |
| `host/gx_fifo_check_host.h`, `host/gx_vcache_model_host.h` | the host's FIFO checker: the vertices the Wii's direct layer would store (`gx_pipe_words.h` run into a buffer), read back as GX's command processor reads them, by the vertex descriptor, the formats and the array registers alone; a primitive whose bytes are not its count of vertices is a desync, a vertex read differently from the host's own decoding a mismatch. Its model of GX's vertex cache (8 KB, 8-way, 32-byte lines, not coherent with the processor's writes: GX.pdf 4.1 p12 and 4.5.1 p25; man GXInvalidateVtxCache) counts the elements read through a stale line. Tests: `test_platform_gx_fifo_check` |

Host test control lives in `host/*_host.h`: `wl_host_audio_render`, `wl_host_fs_set_root`,
`wl_host_gx_state` / `wl_host_gx_record`, `wl_host_target_ops`, `wl_host_input_set`, `wl_host_rumble_allowed`, `wl_host_stop_set_hook`, `wl_host_system_raise`, `wl_host_exit_set_hook`, `wl_host_system_reset`, `wl_host_tev_last`.

## Start-up and leaving

```c
wl_platform_fs_ios_init(NULL);          // first: an IOS reload drops every IOS handle
wl_platform_system_init();              // reset/power buttons
wl_platform_fs_mount(WL_DEVICE_SD);
wl_platform_log_init("sd:/apps/myapp/logs");
wl_platform_crash_report_install();     // a CPU exception's registers and callers to OSREPORT
wl_platform_os_options("sd:/apps/myapp");   // the folder's switch files: the OS layer's,
wl_memfast_options("sd:/apps/myapp");       // memcpy & co.'s,
wl_mem_init(NULL);                      // or a WlMemConfig with application tags
wl_sdk_ogc_options("sd:/apps/myapp");       // libogc's calls or the SDK's (before video and GX start)
wl_platform_video_init();
wl_gx_init();
wl_fs_start();                          // IO thread
wl_platform_system_watch_start(16, NULL, NULL);   // the buttons work from here on, in any stall
// per frame: wl_platform_input_poll, wl_mem_frame_begin, wl_gx_begin_frame ... wl_gx_end_frame,
//            wl_platform_log_flush
// (without the watcher: wl_platform_system_events once a frame, then wl_platform_exit)
```

### Leaving the program

`wl_platform_exit(target)` winds the program down before it leaves, once, whichever thread asks
(a second caller waits for the first): the shutdown hooks registered with
`wl_platform_shutdown_hook(fn, user)` run, newest first, with the target (a place to let a save
finish, or to close files held open for writing); then the audio output is stopped
(`wl_platform_audio_stop`) and every Wii Remote's and GameCube controller's motor
(`wl_platform_input_stop_rumble`); then the log is flushed and closed, the SD card and USB drive are
unmounted (their caches written out) and the program leaves: `WL_EXIT_LOADER` for the Homebrew Channel,
`WL_EXIT_WII_MENU`, `WL_EXIT_POWER_OFF` (`STM_ShutdownToStandby`).

The reset and power buttons (and a Wii Remote's power button) only latch a bit, in an interrupt.
A program that polls `wl_platform_system_events` once a frame hears nothing while it loads.
`wl_platform_system_watch_start(period_ms, tick, user)` starts a thread (16 KiB from `WL_TAG_STACK`,
priority above the main thread's) that collects them every `period_ms`, and leaves: power, the
console's or a Remote's, with `WL_EXIT_POWER_OFF`, reset with `WL_EXIT_LOADER`. Its optional `tick`
runs on the same thread between looks, a place for work that has to go on while the program stalls
(the motors' on and off). While it runs the program must not call `wl_platform_system_events`: the
events go to whoever asks first. The stop screen's own wait for HOME or START stays, and its
motors are stopped.
Leaving on the reset and power buttons at once, with nothing else done first, is what the Wii Programming
Guidelines ask (10.1 and 10.2, p63); a program started by the Homebrew Channel leaves to it on reset
instead of resetting the console.

The hooks run while the program's other threads still run; a hook that must keep another thread
from starting new work (a write to a file) has to stop it itself, and should not wait long.

`wl_platform_system_simulate(events)` makes the watcher see a reset or power press that did not happen:
it logs "reset button (simulated): not leaving" (or "power button ...") at its next look and leaves
nothing. A script that tests how a program reacts to the buttons (its log, its hooks' timing) can press
them without ending the run; real presses are served as ever. `WL_ERR_STATE` while the watcher is not
running. The hooks are not run by a simulated press: `wl_platform_exit` is the test of those.

libogc's own ways out return where the SDK's do not (`STM_ShutdownToStandby` on a failure,
`SYS_ResetSystem(SYS_RETURNTOMENU)` when the menu cannot start: "libogc vs the SDK"). Checked by
`test_platform_shutdown` on the host (the hooks and their order, the audio output and the motors stopped
before the program goes, the watcher, a simulated press) and `test_platform_stop`; `wl_platform_trace_exits`
("Backtraces" below) logs every way out on the console.

## The OS layer on the console: threads, interrupts, caches, memory

The rules come from the Revolution SDK 3.2 (the OS guide RVL-06-0042-001-D and the OS function
reference, `man/en_US/os`) and the Broadway user's manual; libogc 3.1's kernel (tuxedo) is checked
against them, not trusted. The audit (each rule, our code, the verdict) is kept outside the
repository with the SDK's text; this section names the rule by its source and says how the code
meets it.

**Threads** (`wii/thread_wii.c`, LWP over tuxedo's `KThread`):
- Priority scheduling without time slices among equals (OS guide 9.2, p.44; tuxedo's
  `KThreadYield`): `wl_platform_thread_yield` lets only an equal-priority thread run, so a loop
  that yields while it waits for a lower-priority thread never ends; it must block.
- A thread below one that never blocks never runs (OS guide 9.2, p.44: the highest ready thread runs,
  preempting lower ones): the log's writer, at 8 under a game that keeps the processor (card 32: a dump
  of 154 KB 61 s, a job 128 s), is raised to 65 and paces itself instead, asleep 8 ms after each 2 ms of
  work ("The writer's processor time" below; off: `writercpuold`).
- Mutexes inherit priority (OS guide 9.4.5.2, p.53; tuxedo's `KMutexLock` raises the owner).
  Condition waits are relative and give the mutex to the next waiter (`KCondVarWaitTimeoutTicks`).
- Callbacks run in interrupt context: they may post a semaphore, never wait, lock or sleep (OS
  guide 9.7, p.57; OS man "Interrupts and Callback Functions"). The retrace hook only posts.
  libogc 3 runs interrupts on its own 16 KB stack, not the thread's (the SDK's warning about
  thread stacks, OS guide 9.2.1, p.45, does not apply); the Xbox runtime's DSI fast path does use
  the faulting thread's stack.
- Semaphores keep their `max` here: libogc 3.1's `LWP_SemPost` counts without a bound, so
  `wl_platform_sem_post` looks at the count with interrupts off and drops a post at `max`
  (`wl_platform_sem_dropped` counts them; switch `semnomax`). `suite_threads.c` checks it on the
  console runner.
- A thread's end is what the kernel says, not a delay (OS guide 9.3, printed p.54: a thread's
  termination is told, not assumed): tuxedo's `KThreadExit` turns interrupts off, marks the thread
  FINISHED and switches away for good, and its function's return runs into it on the thread's own
  stack. `wl_platform_thread_finished` reads that mark; from then the stack is the caller's and a
  join returns at once (and frees the control block, after which the handle names freed memory).
  The Xbox runtime gives a guest thread's host stack back only then (switch `reapgrace`: by a 2 s
  timer, as before).
- libogc 3.1 has 64 mutexes (recursive ones too), 64 condition variables and 64 semaphores for the
  whole program, its own drivers' among them (lwpcompat's slot tables, the lowest free slot first);
  the SDK's are the caller's memory. The creates count them, warn once a pool has `WL_POOL_WARN`
  (56) in use, fail with `WL_ERR_LIMIT` and an error naming the pool when it is full, and
  `wl_platform_os_pools` gives the use (counted by taking each free slot and giving it back, interrupts
  off) and peaks; the host holds its pools to the same 64. A module that makes them per object gives
  them back with the object (the Xbox runtime: a guest thread's condition, at its reap).
- The paired singles' quantization registers are not a thread's state here: libogc saves GQR0
  alone (its FPU exception path) and never GQR1-7 at a thread switch or a thread's creation, where
  the SDK's OSContext keeps all eight. So, as the SDK's fast casts set GQR2-5 once (GameCube OS
  guide 10.1, p.45-46), GQR6 is u8 and GQR7 s16 (Gekko user's manual 2.1.2.9, table 2-16) for the
  whole run: `wl_platform_wii_gqr_init`, a constructor in `wii/thread_wii.c` that the CMake target
  keeps with `-u`, sets them once before `main` (`platform.h`, `WL_GQR6_U8`), and nothing writes
  them again. Code that needs another quantization takes GQR1-5 and holds interrupts off from its
  set to its last load or store. Checked with `powerpc-eabi-objdump -d -M 750cl`: `mtgqr 6`/`7`
  only in libogc's early init, the constructor, and the switch `gqrsaveold`'s old path (`xbox/gpu`).
- Every thread starts with the same floating-point status and control register. The SDK's threads
  inherit the running one (OSInit's non-IEEE mode on); libogc 3.1's start from zero (tuxedo's
  `KThreadPrepare` zeroes the thread, its first FP instruction loads that context), and only the
  main thread keeps `PPCEarlyInit`'s NI 1: the main thread ran non-IEEE and every other thread IEEE.
  Non-IEEE mode flushes denormal operands and results to zero and turns an invalid float-to-integer
  conversion into 0x80000000 (Broadway manual 2.2.3 p80, tables 2-24 and 2-25 p82-84). One policy
  now (`hwcount.h`, `wl_fpscr_set_policy`): FPSCR 0 (IEEE, round to nearest, no exception enabled),
  written on the main thread by a constructor in `wii/thread_wii.c` before `main`; a new thread's
  zero is already that, so it starts without touching the FP unit. Switch `fpscrold` (libogc's mix);
  `fpni` writes NI 1 at the start of every thread `wl_platform_thread_create` makes from then on
  (through a trampoline whose entry and argument sit in the stack's top 32 bytes) and on the main
  thread. Threads made outside it (the log writer, the GX hang reporter, libogc's own) keep 0.
  Checked: the console runner reads the register on the main thread and in a new thread under both
  policies (`suite_threads.c`); hwcount's `cpu config` logs it per thread once armed.
- Interrupts off for at most 100 µs (OS guide 7, p.41): the platform's own critical sections are a
  few loads and stores (64-bit atomics, `wii/atomic_wii.c`; the TLS slots; the semaphore post).

**Caches** (`wii/mem_wii.c`, `wii/memfast_wii.c`): the program keeps L1 coherent with every other
master (OS guide 5.1, p.26; L2 is snooped). `wl_gpu_buffer_commit` is `DCFlushRange` (a flush and
libogc's `PPCSync`, the SDK's sequence: interrupts off, HID0[ABE], `sync`), `wl_gpu_buffer_invalidate`
`DCInvalidateRange`, both on whole 32-byte lines (asserted: the ranges are rounded, OS guide 5.3,
p.30). `wl_gpu_buffer_commit_nosync` is `DCFlushRangeNoSync` and owes one sync, which
`wl_gpu_buffer_sync` pays (`PPCSync`) and the direct layer calls before a primitive, a batch's indices
and a TLUT load (the SDK's rule for several ranges: OS man DCFlushRange, DCFlushRangeNoSync; OS guide 5.3,
p.38); `wl_gpu_buffer_commit_stats` counts the full syncs. `dcbz` (the line copies, `DCZeroRange`) only on cacheable memory: on a cache-inhibited or
write-through page it is an alignment exception (Broadway 3.4.2.2, p.138). The line copies' `dcbt`
never touches a line past the source (Broadway 3.4.2.1: a touch loads the line whenever it hits the
TLB or a BAT): a line a device is writing would sit stale in the cache (switch `oldtouch`). libogc's
`ICInvalidateRange` has no `sync; isync` after its `icbi`s (the SDK's has, and Broadway's
self-modifying-code sequence asks `dcbst; sync; icbi; isync`): code written at run time must add
them; the program writes none. The locked cache is not used.

**Memory** (`wii/mem_wii.c`, the numbers in `mem_bats.h`): the physical space is 256 MB: MEM1 is 24 MB
of 1T-SRAM at physical 0 (cached 0x80000000, uncached 0xC0000000), MEM2 64 MB of GDDR3 at physical
0x10000000 (0x90000000, 0xD0000000); nothing else in those views is memory (OS guide 3.1, p.18-19;
Hardware Transition Guide 3, p.5). The GX FIFO must be in MEM1 (Transition Guide 4.3, p.6); XFBs,
textures, display lists and DSP samples may be in either (Transition Guide 4.3, 5, 6.2, p.6-7), but MEM2
is slower (Wii Graphics Primer 6.1.3, p.89). Speculative bus accesses are off (HID0[SPD], Broadway manual
Table 2-4, p.61), as libogc sets them. MEM1's arena is libogc's crt0-to-24 MB,
MEM2's ends at 0x933E0000 below the IPC buffers and IOS's 12 MB (OS man OSGetMEM2ArenaHi: more than
12 MB of MEM2's upper half is the system's); the budgeted heaps claim their tops. Code runs from MEM1
only (the SDK forbids MEM2 by default, OS guide 3.5, p.26).
- *MEM2's top* is checked against the bounds IOS publishes in low memory (0x80003118-0x80003140, read
  uncached: MEM2's size, the program's MEM2, the IPC buffer, IOS's version; the community's map, not an
  SDK document; man OSGetMEM2ArenaHi says the drivers' area "may change in the future"): an arena past
  IOS's end is lowered to it, and the boot logs `MEM2: IOS 58 rev ...: ... the arena's hi 933e0000
  inside`.
- *The drivers' reserve* (168 KB, `WL_MEM2_DRIVER_RESERVE`): libogc's drivers carve their buffers from
  MEM2's arena hi when they start (lwbt's 45 + 30 buffers, 82 KB, at `WPAD_Init`; USB storage's 18 KB;
  the network's 64 KB), are refused once the arena is empty, and lwbt ignores the refusal: its buffers
  are then at physical 0, and IOS's Bluetooth DMA lands on MEM1's exception vectors (the SDK deducts the
  drivers' area before the program sees MEM2). wl_mem's default claim (`WL_MEM_CLAIM_ALL`) took the whole
  arena before the first input poll started WPAD, so every wl/ program on the defaults had its Remotes on
  no memory. The claim now stops under the reserve (or, for a limited claim, puts it under the claim) and
  holds it with the arena's hi at its bottom, out of malloc's reach; `wl_platform_input_init` hands it back
  just before `WPAD_Init` and logs the carve (`MEM2: Bluetooth (WPAD) carved 82 KB at ...`, an error when
  nothing was carved). Switch `noreserve2`: the whole arena claimed, as before. `test_platform_mem_bats`
  plays libogc's carve against both splits.
- *The cached views are exact* (switch `batwide`: libogc's): libogc maps 256 MB cached from 0x80000000 and
  from 0x90000000 (`tuxedo/early_init.S`), so a wild pointer into the hole after MEM1, the device registers
  at 0x8C000000/0x8D000000 (cached, unguarded: line fills and castouts on registers) or MEM2's missing
  half was silent or hung the bus. Only MEM1 and MEM2 are memory (OS guide 3.1, p.18-19) and the SDK sizes
  its BATs to them (OSMemory.c `Config24MB`): `wl_platform_mem_options` writes the same, DBAT/IBAT0 16 MB
  at 0x80000000, DBAT/IBAT2 8 MB at 0x81000000, DBAT4 64 MB at 0x90000000 and no IBAT4 (no code from MEM2),
  with translation off as the SDK's `RealMode` does, after checking the BATs it replaces are libogc's. Any
  other cached address now takes a precise DSI (ISI) with that address. The boot logs the words read back
  (`BATs: the cached views exact: DBAT0 800001ff/00000002 ...`). The uncached views (DBAT1, DBAT5) and the
  locked cache's DBAT3 stay.

**The memory interface's faults**: Hollywood's MI raises an interrupt for an access by any master
past MEM1's end (below 64 MB) or one a protected range forbids (OS guide 4.2, p.28-29; OS man
OSProtectRange, OSSetErrorHandler's OS_ERROR_PROTECTION). libogc only acknowledges it;
`wl_platform_mem_watch_arm` counts it (per range), keeps the first and last (address, cause, the
interrupted thread's pc and lr) and `wl_platform_mem_fault_report` logs them from a thread (the Xbox
runtime's 10 s status). With the guard, three of its four ranges are read-only for every master, each
whole KB inside, so a stray EFB copy, DMA or store into them is reported (switch `nomiguard`; MEM1
only: a stray write into MEM2 is seen only by the software checks): range 0 the program's code (crt0 to `.rodata`), range 1 the exception vectors
0x80000400-0x80001800 (written once by libogc's `PPCExcptInit`; the first KB holds the OS globals and
libogc's save area at 0x800000d0, and 0x80001800 up the loader's stub and the globals IOS rewrites), a
DMA to physical 0 of more than 1 KB landing there, range 2 `.rodata` (to a marker the link script places
after every `.rodata` input). libogc's `SYS_ProtectRange` writes range n at registers 4n and 4n+1, not
2n and 2n+1 as the SDK's `OSProtectRange`: only range 0 is right, so the watch writes the registers
itself. libogc's reset function opens every range at exit. `wl_platform_os_options(dir)` reads the
switches (`wl_platform_mem_options`: `noreserve2`, `batwide`, `nomiguard`) before `wl_mem_init`.

**Exceptions** (`wii/crash_wii.c`): the crash report chains in front of libogc's panic function,
runs on the exception stack and touches no floating-point register (the SDK's error handlers must
not: OS man OSSetErrorHandler).

**The processor.** Broadway is a PowerPC 750CL: one core at 729 MHz, big-endian, 32 KiB L1 instruction
and data caches, eight-way, and a 256 KiB L2 (BroadwayUserManual 1.2.1, p24). Byte buffers are never
cast to structs: external data is read with `wl_rd_be*` / `wl_rd_le*`. The 750 has no 8-byte atomic
instruction: `wii/atomic_wii.c` defines the libatomic calls a compiler makes for 64-bit atomics (a few
loads and stores with interrupts off), and counters on hot paths stay 32-bit. In `ring.c` devkitPPC
lowers a release store to `lwsync` and an acquire load to a load and `isync`; the 750 executes `lwsync`
as a full `sync`, so the ordering holds. `timebase.h` reads the time base (60.75 MHz) with `mftbu`/`mftb`
and converts it with no 64-bit division. Tests: `test_platform_ring`, `test_platform_timebase` (host and
ppc-be).

**Threads: the API.** `platform.h`'s threads are LWPs on the console and pthreads on the host. Their
priorities are libogc's numbers, higher first: `WL_THREAD_PRIO_IO` 32, `_MAIN` 64, `_NET` 80, `_AUDIO`
100. A ready thread of higher priority always runs (above), so a loop that spins starves the threads
below it: wait on a semaphore; the audio thread never takes a mutex. devkitPPC's `sched_yield` returns
ENOSYS without yielding, so `wii/thread_wii.c` defines `__wrap_sched_yield` (`LWP_YieldThread`) and
`wl_platform` links its users with `-Wl,--wrap=sched_yield` (a build without CMake passes the flag
itself); `wl_posix_thread_set_priority` gives a pthread a priority, which devkitPPC's `pthread_create`
does not. libogc's main thread has a 128 KiB stack with its audio DSP structures just below it, so a
deep call chain corrupts them before anything faults: `wl_platform_run_on_stack` runs a program's main
on a thread with a stack of the caller's size, filled so that `wl_platform_stack_used` reports how deep
it went.

For code that carries another system's synchronisation onto the console (the Xbox kernel in
`xbox/kernel` is one):

- **Deadlines**: `wl_platform_sem_wait_timeout` (0 tries, `WL_WAIT_FOREVER` blocks). libogc's
  semaphores have no timed wait, so the console tries, sleeps a millisecond and tries again.
- **Mutexes**: `wl_platform_mutex_create_recursive`, `wl_platform_mutex_try_lock`.
- **Condition variables** (`WlPlatformCond`): `wl_platform_cond_create`, `_wait`,
  `_wait_timeout` (false when the deadline passed), `_signal`, `_broadcast`, `_destroy`; LWP
  conditions on the console, pthreads on `CLOCK_MONOTONIC` on the host.
- **Threads**: `wl_platform_thread_detach` (the console joins a detached thread's control block
  once it has finished, at the next create or detach), `wl_platform_thread_exit`,
  `wl_platform_thread_self_id`, `wl_platform_thread_set_priority`. The host pool holds 64 threads.
- **Wall clock**: `wl_platform_wall_time_us`, microseconds since 1970, read once and advanced by
  the monotonic clock (the console's clock is local time).

Tests: `suite_threads.c` (`test_platform_thread` on the host and ppc-be, and the console runner, where the
semaphores' maximum is checked), `test_platform_posix`.

**The budgeted heaps** (`mem.h`, `wii/mem_wii.c`). MEM1 is 24 MiB of 1T-SRAM (the program, stacks,
XFBs, the GX FIFO, hot heaps); MEM2 is 64 MiB of GDDR3, of which about 52 MiB is the program's (the rest
is IOS's, above). `mem_wii.c` claims the top of MEM1's arena, leaving 4 MiB above the arena's low mark for
libogc's malloc, the XFBs (about 1.5 MiB for PAL) and the libraries' allocations, and the whole rest of
MEM2's arena, by moving libogc's arena bounds (`SYS_SetArena1Hi`, `SYS_SetArena2Lo`). Default budgets:

| Tag | Region | Default |
|---|---|---|
| `WL_TAG_STACK` | MEM1 | 0.5 MiB |
| `WL_TAG_GXFIFO` | MEM1 | 1 MiB (the FIFO is `WL_GX_FIFO_BYTES`; with a smaller budget, the largest block it holds, `wl_gx_fifo_bytes`: libogc's examples use 256 KiB, and the GP reads its FIFO from MEM1 on the console) |
| `WL_TAG_HOT` | MEM1 | 1 MiB |
| `WL_TAG_AUDIO` | MEM1 | 1 MiB |
| `WL_TAG_NET` | MEM1 | 0.5 MiB |
| `WL_TAG_ASSET` | MEM2 | 30 MiB |
| `WL_TAG_AUDIO_BANK` | MEM2 | 6 MiB |
| `WL_TAG_IO` | MEM2 | 2 MiB |
| frame arenas | MEM1 | 2 x 1 MiB |
| scene stack | MEM1 | 3 MiB |

Applications add tags from `WL_TAG_USER` (up to `WL_MEM_MAX_TAGS`), resize built-in ones, or
disable one with budget 0. The host stub sizes its regions like the console (20 MiB, 52 MiB).
Tests: `test_platform_mem`, `test_platform_mem_heap`, `test_platform_mem_fixed`, `test_platform_mem_limit`,
`test_platform_mem_census` (host and ppc-be); the console runner checks fixed claims on the Wii's arena.

**The free memory's shape** (`mem_census.h`, `WlHeapShape`). On the Wii `wl_platform_heap_info` walks
newlib's bins (`__malloc_av_`, under malloc's lock; every link checked against MEM1 and MEM2, at most
65536 chunks): the free chunks' count and bytes in four classes (under 1 KB, 16 KB, 64 KB, and more),
the largest, the top chunk, and from them `largest`, the largest piece an allocation can have. The
census logs it under the heap's line: `census: free: 3459 KB, largest 63 KB (98% fragmented); 812
blocks: 500 <1K 120 KB, ...; largest block 63 KB, top 10 KB`, the fragmentation being the share of the
free memory outside the largest piece. The host cannot walk glibc's heap (`shape.known` false).

## Memory beyond the heaps: malloc into MEM2, memcpy & co.

### malloc that spills into MEM2 (`heap_overflow.h`)

A program that fills MEM1 (a game linked at a fixed address, say) leaves newlib's heap a few
megabytes, while MEM2 sits behind the budgeted heaps. `heap_overflow` makes `malloc` and its
relatives try newlib's heap first and take what it cannot hold from a `wl_mem` tag in MEM2. Blocks
go back to the heap they came from (by address), and `realloc` moves between the two.

```cmake
wl_platform_heap_overflow(my_game)          # the --wrap flags (Wii only; a no-op elsewhere)
```
```c
// tags[MY_OVERFLOW] = { "overflow", WL_MEM2, 5u * 1024u * 1024u }, then after wl_mem_init:
wl_heap_overflow_enable(MY_OVERFLOW);       // before this call malloc is newlib's alone
...
wl_heap_overflow_log_usage();               // newlib's mallinfo, and the tag's use
```

A build without CMake passes `-Wl,--wrap=<name>` for each wrapped function and `-Wl,-u,__wrap_malloc`.

- **What is wrapped.** `malloc`, `calloc`, `realloc`, `free`, `memalign`, `aligned_alloc`,
  `malloc_usable_size` and newlib's `_malloc_r`, `_calloc_r`, `_realloc_r`, `_free_r`,
  `_memalign_r`, `_malloc_usable_size_r`. devkitPPC's newlib keeps the plain names in objects that
  call the reentrant ones, so what libc allocates itself (`fopen`, `strdup`) reaches the wrappers
  through `_malloc_r`. Its `malloc` calls `_memalign_r` with 64 for sizes above 63 bytes; a spilled
  block is 32-byte aligned (any larger power of two when asked for).
- **Newlib's own calls.** `calloc`, `realloc` and `memalign` call `_malloc_r` inside and cut up
  what it returns as if it were theirs. The primary's calls therefore run with `__malloc_lock` held
  and a flag raised, and a `_malloc_r` that finds it raised goes straight to newlib.
- **Overflow blocks** have a 32-byte header in front of the pointer (size, capacity, a check
  value, the offset to the `wl_mem` block). `free` of a pointer in the overflow heap that is not a
  live block (a double free, an interior pointer) is logged, counted (`bad_frees`) and ignored.
  Each block costs the header plus `wl_mem`'s own 32 bytes.
- **realloc.** `realloc(NULL, n)` is `malloc`; `realloc(p, 0)` frees. A newlib block that cannot
  grow moves to the overflow heap; an overflow block keeps its pointer while the size fits its
  capacity, and otherwise moves to newlib's heap if that has room again, else within the overflow
  heap. When both are full it returns NULL with the block untouched.
- **Failure.** A request both heaps refuse is counted and logged with why and who asked:
  `memalign(175168, aligned) failed: fragmented: 3401 KB free, largest 63 KB, from <site> <its
  caller> ...` (the wrapper's caller first, then the frame chain on up, for `addr2line` on the ELF).
  "fragmented" is as much free as was asked but no piece that large, "full" less free than that
  (newlib's bins walked: `mem_census.h`, `wl_heap_shape_newlib`). Set another report with
  `wl_overflow_set_fail_hook` (it gets the site). Sizes of 0 are never moved to the overflow heap.
- **Large blocks kept** (`WlOverflowKeep`, on in the wrap from the start). Card 30's newlib heap
  refused `malloc(65544)` 6248 times with 3401 KB free: dlmalloc 2.6 coalesces on free, but it
  splits a freed large chunk for the small requests that follow (its last remainder first), so a
  large short-lived buffer (a guest file's I/O buffer of up to 256 KB, a stream's 64 KB chunks, a
  capture's growth) seldom finds its piece again. A freed block of 64 KB or more is kept (up to 4,
  1088 KB in all, the larger kept when full) for the next request of 64 KB or more (the smallest
  that holds it, with its alignment); a request newlib refuses has every kept block given back
  first and is asked again, before the reclaimer and the overflow heap. Off: `wl_heap_overflow_keep_set(false)`
  (xboxrt: the title folder's `heapkeepold`). The census's `heap keep` row: held now, count, peak,
  served, flushes.
- **The usage report** (`wl_heap_overflow_usage`) gives newlib's used and free bytes (`mallinfo`),
  the tag's use, peak and budget, and the free bytes in all: what `GlobalMemoryStatus`-style
  queries should say.
- **Who holds it** (`heap_sites.h`). `wl_heap_overflow_track_sites(storage, bytes, sites,
  min_tracked)` turns on an accounting of the wrapped names' blocks in both heaps: each block of at
  least `min_tracked` bytes is recorded with the two return addresses above the wrapper (its
  caller and the caller's caller, from the EABI back chain), and each site keeps its live bytes and
  blocks, peak and allocations; smaller blocks are only counted, by size class (under 64, 256 and
  1024 bytes). `wl_heap_overflow_log_sites(n)` logs the totals and the `n` sites holding the most,
  for `addr2line`. The tables are the caller's (`wl_heap_sites_storage_bytes`); a block that finds
  them full is counted as untracked. Blocks made before the call are not counted. Each wrapped call
  then costs a `malloc_usable_size` and, for a tracked block, a hash table probe under
  `wl_platform_mem_lock`.
```c
static uint8_t sites[64 * 1024];
wl_heap_overflow_track_sites(sites, sizeof sites, 256, 1024);   // right after the enable
...
wl_heap_overflow_log_sites(12);   // "812 KiB in 12 blocks (peak 900 KiB, 40 made) from 80123456 80234567"
```
- **Tests.** `test_platform_heap_overflow` runs the core against a fake primary allocator,
  `test_platform_heap_wrap` compiles `heap_wrap_wii.c` against a fake newlib that calls its own
  wrapped names the way newlib's objects do and counts any block it was wrongly given (and, last,
  the accounting by site through every name), `test_platform_heap_sites` the accounting's tables
  against a plain model over a long random run; all run on
  the host, under sanitizers and on `ppc-be`. The console runner links with the wrappers and mallocs
  past MEM1 ("WLT SUITE heap_overflow" in its log).

### memcpy & co. on Broadway (`memfast.h`)

devkitPPC's newlib has the generic C string functions: memcpy moves 16 bytes a loop only when both
pointers are word aligned and a byte at a time otherwise, memcmp compares a byte at a time unless
both are, memset stores a word a loop. On the Wii, wl_platform's link interface passes
`--wrap=memcpy,memmove,memset,memcmp` (and `-u __wrap_memcpy`), so every call in a program that links
it (its own, the libraries', libogc's and newlib's) reaches `wii/memfast_wii.c`:
- a cache line a loop: 8 word loads, dcbz of the destination line, 8 word stores (the loop in
  assembly, 21 instructions a line with a dcbt two lines ahead); the head is a 32-byte store over
  the first bytes and the tail a 16-byte one over the last, so no byte loop is left at either end;
- a source that is not word aligned is read with misaligned word loads (the 750 does them in
  hardware), so it costs what an aligned copy does, not newlib's byte loop;
- dcbz only where the RAM is cached: MEM1 and MEM2 through the BATs (0x80000000.., 0x90000000..),
  and page-table EAs below 0x1C000000 (the Xbox runtime's guest RAM; its devices are above, and an
  emulated access cannot be a dcbz). A zero fill is dcbz alone, 3 instructions a line;
- overlapping ranges are copied as memmove copies them, by memcpy too;
- memcmp returns the difference of the first unequal bytes, as newlib does;
- no floating-point register (an interrupt handler may call them; libogc saves no FPRs there).

`WL_MEMFAST_WRAP` (CMake, ON for the Wii) turns the link off; `wl_memfast_set_enabled(false)`
sends the calls back to the C library's at run time, and `wl_memfast_options(dir)` does that for a
file `oldcopy` in a folder (the Xbox runtime reads the title's folder at boot; `WL_XB_OLDCOPY` on the
host, where a build with `-DWL_MEMFAST_WRAP=ON` uses them in place of glibc's). `WL_MEMFAST_HIST`
counts the calls by operation, length and alignment (`wl_memfast_hist_write`; a host run writes them
to `$WL_MEMFAST_HIST_OUT` at exit).
The line copies' touch ahead stays inside the source (the OS layer's "Caches"; switch `oldtouch`,
`WL_XB_OLDTOUCH`).

Instructions a call, ppc-be at the Wii's flags (`tests/platform/bench_memfast.c`, `tools/qemu_icount.py`,
about 23 of each figure the bench's own loop), newlib's objects from devkitPPC against these:

| operation | dst, src offset | 16 bytes | 64 | 256 | 4096 (a byte) |
|---|---|---|---|---|---|
| copy | 0,0 | 57 -> 37 | 90 -> 75 | 222 -> 222 | 0.70 -> 0.67 |
| copy | 0,1 | 100 -> 37 | 292 -> 75 | 1060 -> 222 | 4.01 -> 0.67 |
| copy | 3,1 | 100 -> 37 | 292 -> 75 | 1060 -> 238 | 4.01 -> 0.67 |
| fill | 0,0 | 52 -> 31 | 69 -> 46 | 135 -> 128 | 0.36 -> 0.35 |
| fill | 3,1 | 71 -> 31 | 104 -> 46 | 170 -> 135 | 0.36 -> 0.36 |
| zero | 0,0 | 54 -> 33 | 71 -> 48 | 137 -> 81 | 0.36 -> 0.09 |
| zero | 3,1 | 73 -> 33 | 106 -> 48 | 172 -> 88 | 0.36 -> 0.09 |
| compare | 0,0 | 62 -> 56 | 140 -> 108 | 452 -> 324 | 1.63 -> 1.13 |
| compare | 0,1 | 140 -> 56 | 452 -> 108 | 1700 -> 324 | 6.51 -> 1.13 |
| compare | 3,1 | 140 -> 56 | 452 -> 108 | 1700 -> 324 | 6.51 -> 1.13 |

The test (`test_platform_memfast`) compares all four with the C library at every length 0..300, every
destination offset in a line and source offset in a double word, overlaps of every distance up to 40,
and the whole buffer around the range; `test_platform_memfast_wrap` does it again through the wrapped
names with the switch on and off.

## Files

`platform.h`'s files are unbuffered POSIX descriptors on both backends (`fs_posix.inc`): on the console
under libfat (`sd:/`, `usb:/`), on the host under a directory per device (`wl_host_fs_set_root`). Besides
open, read, write and close:
- `wl_platform_fs_write_at` (a gap reads as zeros), `wl_platform_fs_read_some_at` (a short read at the
  end is not an error), `wl_platform_fs_truncate` (both ways), `wl_platform_fs_stat` / `_fstat`
  (`WlPlatformStat`: size, change time, directory, read-only), `wl_platform_fs_rmdir`, and directory
  listing (`wl_platform_fs_dir_open`, `_next`, `_rewind`, `_close`; a pool of `WL_FS_MAX_DIRS`). The file
  pool holds `WL_FS_MAX_FILES` = 256 handles (an Xbox title may keep every file of its disc open).
- `fs.h`: reads queued to the IO thread, and `wl_fs_speed_compare`; `file_replace.h`: a file replaced
  so that a cut leaves the old or the new one whole; `dircache.h`: a name resolved in another case;
  `posix.h`: `pread`, `pwrite` and placed reads (the module map has each).

**Virtual files and the written hook.** Two small things in the file API that the remote log and the run options (`xbox/runtime/runopts.h`) rest on.
A **virtual file** (`wl_platform_fs_virtual_set(path, data, size)`) exists only in memory under a path and
answers like a file on the card: `exists`, `stat`, `open` for reading, `read_at`, `read_some_at`, `size`. It
shadows a real file; writing to it is `WL_ERR_DENIED`. A program whose options are files in its folder (a
flag file, a settings text) can so be given them in its command line, and the code that reads them does not
change. Code that reads with stdio (the profiler's and the counters' settings loaders) asks
`wl_platform_fs_virtual_get` first. `wl_platform_fs_virtual_at` lists them (a program's set-up names its
switches: xbox/runtime/setup.h) and `wl_platform_fs_virtual_asked` counts the lookups of one (whether the code that
reads it asked: the NV2A replay tells the switches its drawing read). The **written hook** (`wl_platform_fs_set_written_hook`) is called with
the path of each file opened for writing and written to, once it is closed, and of each file
`wl_platform_fs_rename` moved into place; code that writes with stdio calls `wl_platform_fs_notify_written`
after `fclose`. It costs a pointer test per close when no hook is set. Tests: `test_platform_net_stream`.
Tests: `suite_fs.c` (`test_platform_fs` on the host and ppc-be, and the console runner),
`test_platform_fat_map`, `test_platform_file_replace`, `test_platform_dircache`, `test_platform_posix`.

**The SD card's and the file system's rules**, and how `fs_wii.c` and `fat_map.c` keep them (the SDK documents are cited by
number, section and page; RVL SDK 3.2 has no SD, USB or IPC library, so those rules come from the
hardware and from the libogc 3.1.0 and libdvm 2.1.0 sources we link):

- *A DMA buffer is 32-byte aligned and its length a multiple of 32* (Optical Disc Drive Library,
  RVL-06-0041-001-B, 4.3.1-4.3.2 p.11; the NANDRead reference): a transfer covers whole cache lines,
  so the invalidate after it loses nothing next to it. `wl_fat_read` sends whole sectors into the
  caller's buffer at its first 32-byte boundary and moves them down (a buffer aligned at the file
  offset's own alignment moves nothing), and a part sector through a 32-byte aligned bounce; libdvm's
  cache pages are aligned and it goes straight to a buffer only when it is.
- *L1 coherency around DMA is the program's* (Operating System, RVL-06-0042-001-D, 5.1 p.34 and 5.3
  p.36): libogc's IPC flushes every buffer it passes before the request and invalidates them all after
  the reply, so no buffer is touched by another thread while a transfer runs; ours are private bounces.
- *Only the BAT views are DMA addresses, and MEM2's top is IOS's* (Operating System 3.1 p.18: MEM1 cached at
  0x8..., MEM2 at 0x9..., uncached 0xC.../0xD...; the OSGetMEM2ArenaHi reference: more than 12 MB of MEM2's
  upper half is the system's work area). `wl_fs_dma_ok` takes MEM2 only up to libogc's IPC buffer's end
  (0x93400000 in rvl.ld; `fs_wii.c` reads `IPC_GetBufferHi` at the mount and logs the bound in the volume's
  line): a buffer above it would have IOS DMA over its own memory, and goes through the bounce instead. IPC passes a buffer's address with its top two bits cleared as the
  physical address, so a page-table address (an Xbox title's guest memory) would send the transfer
  somewhere else. The kernel never passes one (`xbox/kernel/README.md`, "The card under the kernel"),
  and `fs_wii.c` checks every SD transfer: a buffer outside MEM1's 24 MB or MEM2's 64 MB views goes
  through a 32 KB bounce of its own, logged once (`sd: a transfer into ..., which IOS cannot DMA to`).
  The caches are physically indexed and tagged (Broadway User's Manual, the L1 cache features), so a
  page read into a frame's BAT view is coherent with the guest's mapping of it.
- *A device only through its library* (Wii Programming Guidelines 1.14, 2.8 p.15). The reads straight
  from the card (below) go around libfat to libogc's SD driver, which is not reentrant: a transfer is
  three IOS calls (select the card, the command, deselect it) and its unaligned path shares one static
  buffer; libfat serialises its own calls with libdvm's cache lock. So libfat's disc of the SD card is
  made over `fs_wii.c`'s own `DISC_INTERFACE`, whose calls take one mutex around the driver, and the
  reads straight from the card take the same mutex: one transfer at a time, from every thread. Shared,
  a read straight from the card fails while the log sink writes the card from another thread (card 27
  logged `a read straight from the card failed`), and a libfat write failed that way is a block of the log, a save or a Z: cache slot not written. The
  driver's failed transfers are counted (`wl_platform_fs_sd_errors`) and logged at the next read
  straight from the card (`sd: the card's driver failed`), never from inside libfat, whose locks the
  log sink's own writes need. Off:
  `wl_platform_fs_sd_serial_set(false)` (the title folder's `sdlockold`): the driver shared as before.
- *A transient failure is tried again, and a file FatFs gave up on is reopened* (libogc 3.1.0 wiisd.c retries
  nothing; FatFs keeps a disk error on the open file until it is reopened, ff.c's f_read, f_write, f_lseek and
  f_sync; Wii Programming Guidelines 1.14, 8.6 p.53: nothing may depend on the device's timing). `fs_wii.c`
  tries a failed transfer twice more, 2 ms apart, under the driver's mutex (`wl_fs_retry`); a call of
  `fs_posix.inc` that still fails with an I/O error reopens the handle once (same path and mode, never created
  or truncated; the old one's close syncs what it held) and is made again. So one bad command no longer leaves
  a file kept open all session (an Xbox title's Z: cache slot) failing every later write. Logged: `sd: N
  transfers failed and were tried again`, `<file>: an I/O error: the file reopened`. Off:
  `wl_platform_fs_retry_set(false)` (the title folder's `sdretryold`). The tests' fault hook
  (`wl_platform_fs_fault_set`) fails a file's reads or writes on demand: `suite_fs.c`'s reopen checks.
- *libdvm's cache works in 32 KB pages, and reports no failed write-back* (libdvm 2.1.0 dvm_cache.c: a transfer
  that is not a whole aligned page loads the page first; fat_driver.c's CTRL_SYNC returns success whatever the
  flush did). A handle that writes reads straight from the card too (`wl_fs_read_path`): synced first when it
  wrote since its last sync (FatFs's file buffer and FAT window, then libdvm's flush), so its reads cost their own
  sectors (a 4 KB swap page-in: 8 sectors, not a 64-sector page; `test_platform_fat_map` models libdvm's cache).
  A sync during which the driver failed a transfer leaves that read to libdvm's cache. Off:
  `wl_platform_fs_writer_direct_set(false)` (the title folder's `sdwriterold`).
- *libfat writes one cluster a command* (FatFs ff.c f_write caps a transfer at the cluster; libdvm loads a 32 KB
  page for any part of one: storage-io R19, R21), so a large file is written at about 3.5 MB/s where the card
  reads 7-17 MB/s. A write of whole sectors, from a 32-byte aligned buffer, of at least `WL_FS_WRITE_MIN` (32 KB)
  and inside the file's size (`wl_fs_write_way`) goes straight to the card: along the file's runs
  (`wl_fs_write_runs`, commands of up to 2 MB) through libdvm's cache disc, so a page it holds over those sectors
  takes the bytes and libfat reads them right afterwards; the last sector through libfat (FatFs marks the file
  modified: its time is written at the next sync). Refused, and written through libfat (counted by reason): a
  write that grows the file (FatFs adds the clusters), a part sector, a file another handle writes, and a file
  whose sector FatFs's one-sector window may hold: devkitPro's FatFs is built `FF_FS_TINY` (libfat's devoptab
  has a 40-byte file object, no buffer of its own), so a part-sector access through libfat leaves the sector in
  the volume's window, and a write past it would leave the window stale; such a file is written through libfat
  until another file's part-sector access moves the window on. A failed write is written again through libfat,
  and libfat writes from then on (logged once). Logged: `sd: writes straight to the card: N (KB, ms, MB/s,
  commands); through libfat instead: ...` with the commands line. Off: `wl_platform_fs_straight_write_set(false)`
  (the title folder's `sdwriteold`). `suite_fs.c`'s `fs_write_in_place` and `fs_write_after_part` read writes
  back through both handles, part sectors and whole; `wl_fs_write_speed` (an Xbox title's `sdwrite:<MB>`) times
  32 KB, 128 KB, 512 KB and 2 MB writes both ways with the commands they made, and checks every pass's bytes.
- *A new file that grows is written ahead* (the straight writes apply only inside a file's size, so card 30
  wrote 1 GB of captures in 31384 commands of 9-64 sectors, 215 s). A handle opened `WL_FILE_WRITE_NEW` on
  `sd:/` that takes a write of at least 32 KB, or that has reached `WL_FS_GROW_AFTER` (256 KB), extends the
  file's length on the card ahead in steps of a half of it (4-32 MB, whole clusters, `wl_fs_grow_reserve`):
  an ftruncate, which libfat makes an f_lseek past the end that allocates the clusters and writes nothing
  (storage-io R25), then a sync before the file's map is made again. Its bytes gather in a 256 KB buffer
  (aligned to 32) and go straight to the card a buffer a command, at offsets that are multiples of the buffer
  (whole libdvm pages), through libdvm's cache disc (R24); an aligned caller's buffer of whole buffers goes
  without the copy. FatFs's window keeps the one data sector of the file it may hold: a file that begins to grow
  in the middle of a sector leaves that sector to libfat, and the last sector goes through libfat whole (R23).
  The close, a flush, a read, a write elsewhere or a truncate writes what the buffer holds and trims the file to
  its length (f_truncate frees the clusters past it); the handle's size is the real length throughout (another
  handle opened meanwhile, or a crash, sees the extended length). The map's check of a write-only handle
  (libfat cannot read it) writes a sector past its bytes through libfat, syncs and reads it straight from the
  card. Refused, written through libfat and counted: no memory for the buffer, `WL_FS_GROW_FILES` (2) files
  already growing, a card too full to extend (FatFs clips the f_lseek), and a straight write that failed (the
  buffer then written through libfat, the file trimmed). Logged: `sd: growing files written ahead: N (KB, ms,
  MB/s, commands, steps, KB trimmed, trimmed early); through libfat instead: ...` beside the commands line. Off:
  `wl_platform_fs_grow_ahead_set(false)` (the title folder's `sdgrowold`; `sdwriteold` too). A handle that gives
  its length first (`wl_platform_fs_expect`: a shot's BMP; `WL_FS_EXPECT_STREAM` for a stream) grows from its
  first write and is extended to that length in one step (its FAT written once, mapped and checked once, no
  trim when it ends there); only such handles grow with `wl_platform_fs_grow_all_set(false)` (`sdgrowexpected`).
  The two 256 KB buffers are taken from the heap at the first file that needs one and kept (card 31: four
  refused for no memory in a fragmented heap). The host writes the same bytes with pwrite and counts what a
  card with 32 KB clusters would see (the fake card, `wl_platform_fs_sd_counts`, `fs_fake_card.inc`: FatFs's
  one-sector window and its clusters added one at a time, a sync's directory entry and FSInfo, libdvm's cache
  of 4 pages of 64 sectors with its page loads and write-backs): `test_platform_fs_write`'s `fs_grow` suite
  writes new files five ways both ways and compares their bytes, counts 64 MB in 64 KB writes at 2085 write
  commands through libfat (2048 of 9-64 sectors) and 291 grown ahead (256 of 512 sectors, 7 steps), and
  `card_31s_files_by_way` counts card 31's files with the log's lines among them: a 900 KB shot 124 writes and
  113 reads through libfat, 62 and 47 grown, 30 and 11 grown with its length; a 500 KB texture-trace dump 69 and
  63 against 52 and 48 (alone: 21 and 21 against 22 and 22); a 64 MB stream 4470 and 2421 against 563 and 54.
  libfat's single-sector writes there are the 4 pages' evictions of FAT, directory and part-data sectors (those
  counts are of the 4 pages before 2026-11-01).
  `suite_fs.c`'s `fs_grow_ahead` compares both ways on the console; `wl_fs_write_speed` times a new file made
  both ways.
- *libfat's cache keeps 16 pages* (fs.h, `WL_FS_SD_PAGES`; libdvm's default, fatMountSimple's, is 4). FatFs reads
  every folder of a path from the volume's root at each open, stat, listing or change (ff.c follow_path), each
  folder's first cluster one 32 KB page on a card whose data is aligned to them: at 4 pages, LRU, a path through 5
  or more folders misses every folder every time (the first title's playlists, 9 deep: ~7000 page loads, ~20 s of
  the card in each run's first minute). The pages are one block of the heap, taken at the mount (512 KB, 384 KB
  more). Off: `wl_platform_fs_sd_pages_set(WL_FS_SD_PAGES_OLD)` before the mount (the Xbox runtime: the app's
  argument `switch=sdpagesold`). The fake card's pages follow it.
- *libdvm's cache: libdvm 2.1.0 loses track of a cached page after a miss* (devkitPro libdvm 2.1.0
  source/dvm_cache.c, `_dvmDiscCacheReadWrite`, the `dvm_cache.o` in libogc 3.1.0's `libfat.a`; libdvm's master
  is the same). A call is split into a piece a 64-sector page; the search for a page returns its entry, else the
  cached page nearest above it, and sets `search_base` past that one so the pages below it are not searched again.
  A piece that misses on a part page takes an entry for it but leaves `search_base`, so the next piece, on the
  cached page above, is taken as not cached: a part page of it is loaded from the card again into a second entry
  (that call and later ones read the card's older sectors; a write into the copy is undone when the first entry
  is written back), and a whole page from an aligned buffer goes to the card with a wrapped length, the rest of
  the call past every cached page. FatFs sends a cluster at most a call, so this needs a cluster that straddles
  two pages (a card whose data area is not on the pages); `fs_wii.c`'s own calls through the cache
  (`sd_cached_read`, `sd_dvm_write`: many pages a call) straddle on any card. It corrupted another program's swap
  file on the card (2026-11-22, Dolphin and the console). The fix is one line, the next page searched again after
  a miss (`search_base = cur_page_sector+1`): `wii/dvm_cache_wii.c` is libdvm's file with it (ZPL-2.1, its
  header kept and the change dated; the licence's text in `wii/LICENSE.libdvm`, `third_party/README.md`
  "Modified"), and every Wii program that links `wl_platform` has it (`-u dvmDiscCacheCreate`: libwl_platform.a,
  before libfat.a, defines it first, and libfat.a's `dvm_cache.o`, whose one global it is, is never pulled in;
  the link map shows it). A link that lists libfat before `wl_platform` takes libfat's object for `-u`, and then
  fails: `fs_wii.c` calls `wl_dvm_cache_wii_is`, which pulls `dvm_cache_wii.o` in too (two definitions of
  `dvmDiscCacheCreate`). The mount's line names the cache the disc has (`wl_dvm_cache_wii_is`: `the cache
  fixed`, `dvmcacheold: ...`, `uncached`), not the build's intent. Off: `wl_platform_fs_dvm_fix_set(false)` (the
  title folder's `dvmcacheold`: libdvm 2.1.0's logic, call by call), and the CMake option `WL_DVM_CACHE_LIBFAT`
  links libfat's own object. The fake card models libdvm's control flow and the switch, and
  `test_platform_dvm_cache` runs `tests/platform/dvm_cases.h`'s eight cases (the straddling read and write,
  whole pages past a cached page both ways, the swap file's and the platform test card's layouts, random swap
  traffic on both) against `dvm_cache_wii.c`: every case passes with the fix and fails without it, and the fake
  card's commands equal the cache's in both; the console runner's suite `dvm_cache` runs them on the Wii.
- *The card's calls raised* (fs.h): a write, flush or close of an `sd:/` file, and each transfer on the card,
  from a thread below the program's own (the log's writer at LWP 8, the I/O thread at 32) runs at 65, just above
  them, then at its own priority again. A thread blocked on IOS's answer otherwise waits for a gap in the
  program's threads after it, the card's mutex held: card 31's commands took 60-270 ms each in a busy minute
  whatever their size (1 sector 268 ms, 9-64 sectors 245 ms, reads of 9-64 242 ms) and 2.9 ms in its first;
  card 30 the same (84 ms a sector). Logged: `sd: raised above the program's threads (from a thread below
  them): N file calls, M transfers`. Off: `wl_platform_fs_boost_set(false)` (`sdboostold`).
- *What IOS writes has whole cache lines of its own* (libogc ipc.c: the reply handler invalidates every
  vector of an ioctl or ioctlv, inputs too, rounded out to lines; dcbi discards a modified line: storage-io R16).
  libogc's own callers comply (STM's and CONF's buffers are static, 32-byte aligned and sized; ES's and the
  formatted ioctlvs' scalars come from its IPC heap, whose blocks are 32-byte aligned with their slack inside the
  block; the Bluetooth stack's USB reads are whole lines and its writes end well inside their 660 or 1800-byte
  blocks; wiisd's buffers are whole lines), but net_accept, net_getsockname and net_recvfrom hand the caller's
  address to IOS as the output itself: `net_wii.c` gives it 32 bytes of its own, aligned by hand.
- *What the card did is in the card's log* (the volume and the commands). The mount comes before the log file
  opens, so `sd_report` logs the volume's line once more (FAT type, cluster size, data on libdvm's pages or not,
  the DMA bound) and a `sd: commands` line (commands by size, 1, 2-8, 9-64, 65-255 and 256+ sectors, reads and
  writes, the ms each class took, KB moved, retries) at most once a minute when it changed;
  `wl_platform_fs_sd_report` logs both at once (an Xbox title's boot calls it), `wl_platform_fs_sd_counts` reads
  the counts.
- *A blocking call never in a callback* (Operating System 9.7 p.65): every card transfer runs on a
  thread (the kernel's, the read-ahead's, the paging's slow path in normal context, the log's caller).
- *IOS is reloaded before any device is opened.* The Homebrew Channel starts apps under IOS 58 (USB
  2.0) and keeps AHB access when `meta.xml` asks; a reload restores AHB protection and closes every IOS
  handle, the SD and USB drivers' with them (libogc reopens only ES and STM), so
  `wl_platform_fs_ios_init` reloads only when needed, before WPAD, sockets and mounts, and refuses
  (`WL_ERR_STATE`) while SD or USB is mounted.
- *What the GPU reads is flushed, and GX's caches invalidated, after the CPU writes it* (Graphics
  Library, RVL-06-0037-001-D, 4.5 p.23 and E.3.1-E.3.2 p.184-185). Nothing read from the card is
  drawn from where it landed: the Xbox layer converts textures and vertex arrays from guest memory
  into caches that flush them (`xbox/gpu/README.md`).

SD is mounted as `fatMountSimple` mounts it (libdvm's cache of four 32 KB pages) over that interface,
USB with `fatMountSimple("usb", &__io_usbstorage)` (libogc bounces a USB buffer outside MEM2 or not
aligned itself); libfat is initialised nowhere else. Files use unbuffered fds because stdio's 1 KiB
buffer would split large reads into many transfers; read in multiples of 512 bytes. libfat (FatFs
under libdvm) reads at most one cluster a transfer, through its cache whenever a transfer is not
aligned to a page, and finds an offset's cluster by following the FAT from the file's start at each
jump back. So `fs_wii.c` keeps the SD's disc, reads the FAT volume once (logged: cluster size, and
whether the data starts on a cache page), and reads a file straight from the card
(`wl_platform_fs_fast_set`, on by default; `oldsd` off): its clusters mapped once from the FAT
(`fat_map.h`, its first cluster from libfat's open file, the bytes at its last cluster compared with
libfat's once), a run of contiguous sectors one transfer of up to 128 KB. A handle that writes the
file reads straight from the card too, synced first when it wrote since (above; `sdwriterold`: through
libfat's cache, a part sector it wrote flushed first); a file another handle has open for writing, and reads under 4 KB of files up to 1 MB, are
read through libfat; a failed read is read again through libfat (logged once). libfat flushes its
cache when a file is synced or closed, so a file written and closed is the same on the card.
`wl_platform_fs_reads` counts the reads both ways. FAT cannot rename over a file (the target is
removed first). Expect 7-9 MiB/s on the console from an SD card for reads of 64 KB and more, 2.5-3.5
MiB/s for small scattered ones (card 27), and 15-25 MiB/s from USB drives. To check: the console log's
`card reads` lines (MB/s) and the absence of `[FS]` warnings over a whole level; `sdspeed:<file>`
compares libfat's reads with the direct ones and must end with the bytes the same both ways; `sdwrite:<MB>`
times writes by command size both ways and must end with every pass read back right.

## Video

`video_mode.h` (`wl_video_choose`, a pure function, tested over every combination of the
settings) says what the console's settings ask for, and `wl_platform_video_init` applies it to
libogc's own mode object (`VIDEO_GetPreferredMode`, which applies SYSCONF the same way; init logs a
warning if the two differ) and logs the choice once (`[VIDEO] 480p NTSC 59.94 Hz, ...`):

| Setting | Mode |
| --- | --- |
| NTSC or MPAL console | 480i, 59.94 Hz |
| progressive scan on and a component cable | 480p instead (576p at 50 Hz) |
| PAL console with EuRGB60 on | EuRGB60: 480 lines at 59.94 Hz |
| PAL console, EuRGB60 off | 576i at 50 Hz |
| 16:9 | the line the interface scans is 704 pixels, not 640 |
| display position (`CONF_GetDisplayOffsetH`) | libogc adds it to the line's origin and keeps the result on the 720-pixel line (4:3: up to 40 either way; 16:9: 8) |

The picture is always 640x480: the EFB's 480 top rows, in every mode (libogc's PAL mode has a 480-row
EFB and a 576-row XFB, so the display copy scales 480 rows to 576; the EFB's rows below the picture,
to 528, are scratch and are never copied to the screen). A retrace is a field in interlaced modes.
XFBs are cleared to YUV black (0x10801080), not zero (which is green). The rules the video and the frame
buffer keep, each with its source, are in "The frame buffer's rules" below.

**16:9.** The interface stretches the line it scans over the whole screen, so on a 16:9 console
setting a 4:3 picture comes out stretched 33% sideways. `wl_platform_video_set_widescreen` (before
init) chooses: `WL_WIDESCREEN_PILLARBOX` (the default) keeps it 4:3, `WL_WIDESCREEN_STRETCH` fills the
screen. The interface can widen a framebuffer but not narrow one (it scales only up: VI.pdf 7.1.4, p36;
libogc's `__setScalingRegs` acts only when the picture is narrower than the line), so the pillarbox is made
in the framebuffer, and the interface widens the 640-wide framebuffer to 704 pixels, where 480 of its
columns are 3/4 of the screen. A program that can draw narrow says so (`wl_gx_draw_narrow(true)`, as
`xbox/gpu` does): it draws its picture into the EFB's last 480 columns (`picture_x` 160 of the 640), and the
display copy takes those columns alone (`GX_SetDispCopySrc` from column 160, 480 wide: even, GX.pdf 12.1.1
p129) into the XFB from column 80 (a destination 160 bytes in, 32-byte aligned, the stride still 640
pixels: GX man `GXSetDispCopyDst`); the XFB's bars are blackened by the processor, through the uncached
mirror, the first time each XFB is used narrow. Render targets are drawn at the EFB's origin, in the 160
columns left of the picture, and park nothing of a picture they do not reach. A program that does not
(or the switch `pillarbox`) gets the squeezed copy: `wl_gx_end_frame` copies the finished EFB into the render
targets' colour block, clears the EFB to black in the same copy and draws the block back as one linearly
filtered quad over columns 80 to 560 (`wl_gx_target_squeeze`): one 640x480 RGBA8 copy and one 480x480
quad a frame, the picture 25% less sharp sideways. `WlVideoInfo.pillarbox` and `picture_x`/`picture_width`
say it is done.

**The back buffer's depth kept.** `wl_gx_target_depth_save` copies the back buffer's depth (its picture's columns,
Z24X8) into the same colour block, idle while the back buffer owns the EFB, and `wl_gx_target_depth_restore` draws
it back with a quad that writes depth alone (its Z texture the last stage's, GX man `GXSetZTexture`; colour and alpha
updates off): for draws that write depths only to make later draws fail GX's depth test there (the Xbox GPU's
second stencil bit, `xbox/gpu/README.md`). A target taking the EFB puts it back first; the frame's end drops it.

**50 Hz.** A frame's stay on the screen is a ratio of retraces to a frame (`wl_present_set_ratio`):
`wl_platform_video_set_interval(2)` is 30 Hz on a 60 Hz display, and 25 Hz on a 50 Hz one. To keep a
rate in frames a second whatever the display, use `wl_platform_video_set_rate(30)`: at 60 Hz two
retraces a frame, at 50 Hz alternately two and one (5 retraces in 3 frames: 30.0 frames a second, with
the unevenness of 3:2 pulldown; `wl_video_rate_ratio`). A program that ticks by the clock keeps its
speed either way; with an interval of two it would show 25 frames a second.

**Presenting without waiting for the display.** The video interface takes a new framebuffer only
at a retrace: libogc writes its registers in the retrace interrupt, after the pre-retrace callback
and before the post-retrace one. So the flip is made there, and the CPU never waits for it:
`wl_platform_video_present` (and `wl_gx_end_frame`) queue the back buffer and return; at each
retrace the pre-retrace callback hands the video interface the oldest queued frame whose GPU work
is done (`wl_gx_end_frame` sends a draw-sync token behind its display copy, and the callback reads
the token register) and which has waited out the interval (`wl_platform_video_set_interval`: 2 is
30 Hz on a 60 Hz display, as a Direct3D presentation interval of two); the post-retrace callback
sees libogc's current framebuffer change and frees the one it replaced. Frames are shown in order,
none skipped. The CPU waits only in `wl_platform_video_back_buffer`, when every XFB is on the
screen or queued: with two XFBs that is a frame finished while the one before still waits for its
retrace (or is held by the interval: the cap on the frame rate, with the thread asleep, not
spinning); a third XFB (`wl_platform_video_set_buffers(3)`, ~600 KB more MEM1) lets the CPU run a
further frame ahead. A frame shown later than the interval asked is counted as late
(`wl_platform_video_dropped_count`, `WlVideoStats.late`).

`wl_platform_video_set_retrace_hook` hangs a function on the retrace interrupt; it may only wake a thread
(the OS layer's callbacks rule); the host never calls it. Tests: `test_platform_video_mode` (every
combination of the settings), `test_platform_present` (the queue: order, interval, the 50 Hz cadence,
late frames); on the console, the boot's `[VIDEO]` line and `WlVideoStats`. Switch: `pillarbox` (the
squeezed copy in place of the narrow draw, `WL_XB_PILLARBOX`).

## GX

`platform.h`'s GX part (`wl_gx_*`): the bootstrap, a state shadow, fixed recipes, frames, EFB copies and
render targets; `gx_direct.h` drives GX directly for a renderer beyond the recipes (the module map). Its
switches arrive as one `WlGxBisect` (`wl_gx_bisect_set`; the Xbox runtime's boot fills it from the title
folder's files).

Fixed function: up to 16 TEV stages, 8 textures and texture-coordinate generators per
pass, 8 hardware lights, 10 position/normal matrix slots (`wl_gx_load_matrix_slot` uses 1..9).
The front face is clockwise (opposite of OpenGL). Directional lights are point lights far away.
The FIFO's peak fill is sampled at each `wl_gx_end_frame` (`WlGxStats.fifo_peak`) and the log says each new peak by 64 KiB steps and at `wl_gx_shutdown`: how much of a smaller `WL_TAG_GXFIFO` budget a program uses. A FIFO overflow or bad state hangs real hardware: the debug validation in `gx_wii.c` catches
bad enums, unaligned buffers and draws with the wrong state. TMEM is about 1 MiB: prefer CMPR
and C4/C8 textures. `wl_gx_copy_efb_texture` is the render-to-texture path (its rules: "The frame
buffer's rules" below). `wl_gx_copy_efb_texture_again` is for a destination an earlier copy filled and
the CPU has not touched since, and leaves out the invalidation of its range (a full-screen copy every
frame is 1.2 MiB, 38400 lines). The render-target layer does the same for its own blocks (invalidated at
the first copy into them) and for a `WlGxTarget` whose `resident` is set.

**Overlapping frames.** By default `wl_gx_end_frame` waits for the GPU to finish the frame
(not for the display), so whatever the caller drew from may be changed as soon as it returns.
`wl_gx_set_frame_overlap(true)` drops that wait: the CPU builds the next frame while the GPU
finishes this one, and the next frame's commands queue behind the display copy (end_frame then
waits only for the frame before, so the GPU is at most one frame behind and the double-buffered
frame arena is not overwritten under it). The caller then
keeps memory the GPU reads by address (vertex arrays, textures, TLUTs, display lists) unchanged
until the frame that used it is retired (`wl_gx_frame_index` when it is drawn,
`wl_gx_frame_retired` / `wl_gx_frame_wait` before it is rewritten or freed).

### GX's command FIFO, its threads and its synchronization: the SDK's rules

The rules below are the Revolution SDK 3.2's (cited, not quoted: the documents are Nintendo's). **GX** is
`docs/en_US/Graphics_Programmer's_Guide/GX.pdf` (RVL-06-0037-001-D, printed page numbers), **man X** the
function reference `man/en_US/gx/<group>/X.html`, **SDK source** the Dolphin SDK's GX library as its
decompilation reads (`GXInit.c`, `GXFifo.c`, `GXMisc.c`, `GXGeometry.c`, `GXDisplayList.c`). libogc is
checked against them, not trusted: where it differs, `wii/gx_wii.c` does what the SDK does.

| Rule (where) | How `wl/platform` meets it | How to check |
| --- | --- | --- |
| The FIFO: base 32-byte aligned, size a multiple of 32 and at least 64 KB, in MEM1, out of the CPU cache before use (GX 13.2 p141, E.1 p181; man GXInitFifoBase) | `wl_gx_init`: `WL_TAG_GXFIFO` (MEM1, 32-byte aligned, 1 MiB - 32), zeroed and flushed before `GX_Init` | `[GX] up: FIFO N bytes at p` |
| Immediate mode: one FIFO on CPU and GP, high water = size - 16 KB, low water = size / 2 (GX 13.1 p139, 13.5 p144; man GXSetCPUFifo, GXSetGPFifo, GXInitFifoLimits) | `GX_Init`'s FIFO, never re-attached; libogc's marks are the SDK's | the hang dump's CP high/low (0x000fbfe0 / 0x0007ffe0) |
| One GX thread: the one GX suspends at the high-water mark; it is not changed while it is suspended (GX 13.5 p144; man GXSetCurrentGXThread, GXGetGPStatus, GXGetOverflowCount) | `wl_gx_claim_thread` at every entry of a writer, waiting for the low-water mark while the old one is paused (libogc's CP control 0x08 of 0x0C) | the status line "fifo: N writes off the GX thread ..." (`wl_gx_thread_stats`); card 27: 0, 0 |
| Only vertex calls between `GXBegin` and `GXEnd` (man GXBegin; the SDK source asserts it in `GXSetDrawSync`, `GXFlush`, `GXPixModeSync`) | a draw-sync token asked for inside a direct primitive (`wl_gx_wii_in_primitive`) is held and sent at its end (`wl_gx_wii_primitive_ended`) | `[E][GX] a draw-sync token asked for inside a primitive` never printed |
| Draw sync: a 16-bit token at the bottom of the pipe, no bubble; tokens may be missed by the callback, so they increase (GX 13.6.2 p145; man GXSetDrawSync, GXReadDrawSync, GXSetDrawSyncCallback) | every fence and frame end is a token (`send_token`), compared modulo 16 bits (`token_passed`); the draw-done interrupt is not used (`GX_DrawDone`'s one "finished" flag is shared by every caller) | `WlGxStats.gpu_timeouts` |
| Indexed and texture data stay until the GP has read them (GX 13.6 p145, 13.7.2 p148) | `wl_gx_fence` / `wl_gx_frame_retired` / `wl_gx_frame_wait`; a wait that times out (250 ms) returns false and leaves the fence not passed | `[E][GX] GPU did not reach token`; card 27: none |
| A wait for the GP that fails proves nothing was read: the SDK has no path that reuses memory on a timeout (GX 13.6.1 p145, 13.6 p145, 13.7.2 p148) | `wl_gx_sync`, `wl_gx_fence_wait`, `wl_gx_frame_wait` return false after 250 ms; `gx_target.c` keeps a park's blocks when the wait before giving them back fails (the park refused, the blocks given back at the next wait that passes; `wl_gx_target_set_fence_old` the old way, switch `fenceold`), as `xbox/gpu`'s draw path does for its arrays, ring, stand-ins and targets | `tests/platform/test_platform_target.c` (a stalled GPU: `wl_host_gx_set_stalled`); the console's `GX fence` status line (0 kept in a run whose waits passed) |
| `GXFlush` sends the write-gather pipe's last bytes: 32 bytes of NOPs (man GXFlush; GX 13.9 p148-149; the Broadway manual 9.4) | `GX_Flush` with each token, before the display copy, before a FIFO read-back | `--fifo-check` decodes the NOP padding |
| The GXInit state: every map a texture, every array a base, every vertex format the default list, the caches invalidated (man GXInit "GXInit State Settings"; SDK source `__GXInitGX`) | libogc's `GX_Init` leaves the maps, the arrays and seven vertex formats as the last program left them: `sdk_init_state` completes them after `GX_Init` (the switch `gxinitold`: not) | a stage sampling a map no texture was given draws the SDK's white, not leftovers |
| The vertex cache and the whole texture cache invalidated at each frame's start (GX E.3.2 p184; man GXInvalidateVtxCache, GXInvalidateTexAll) | `wl_gx_begin_frame` (the switch `gxframeinvold`: not); a frame that clears (`clear_efb`'s display copy, where a frame begins for the rules) sends them again after its copy: card 33's first frame broke `frame-vtx-inval` with them before it alone (`test_platform_gx_rules`' `frame_invalidations_after_the_clearing_copy`) | `WlGxStats.tex_invalidates` grows by one a frame at least; GXRULES: no `frame-vtx-inval` |
| The XF stall: a clipped primitive right after raster state may hang the GP; `GX_XF_FLUSH_SAFE` sends flush vertices first, NONE is the SDK's default (GX 13.6.1 p145; man GXSetMisc; the GC guide's HW2 errata 1.4) | libogc's `GX_Begin` never sends them; `gx_direct_wii.c` sends its own strip of eight zero vertices after each token and frame start (`gxxfsafe`: after any raster state too) | `wl_gx_direct_flushes` |
| Display lists: the buffer out of the CPU cache before the pipe writes it, 32 bytes of slack, padded with NOPs, not nested (man GXBeginDisplayList, GXCallDisplayList; GX 13.8 p148) | `wl_gx_dl_begin` invalidates the buffer; `wl_gx_dl_end` flushes the pipe and reads the overflow from the PI write pointer's bit 26, as the SDK's `GXEndDisplayList` (libogc's `GX_GetFifoWrap` reads bit 29 and never sees one) | `dl_end: display list overflowed its buffer` |
| Abort: resets the GP and drops its FIFO; textures stay, loads in progress may not; all state set again after it (GX 13.6.4 p147; man GXAbortFrame) | only on the hang report's way out (`gx_hang_wii.c`), the program leaving after it | the `[GXHANG]` lines |
| Triple buffering holds the display copy back from an XFB still shown (GX 13.7.2 p148; man GXEnableBreakPt) | no breakpoint: the CPU waits for a free XFB (`wl_platform_video_back_buffer`) and the retrace shows an XFB once its copy's token passed | `WlVideoStats` |

The rules met elsewhere (TMEM, TLUTs, EFB copies, the TEV) are in their own modules' notes. The local
audit (each rule with its source, the symptom on the console when broken, and this code's lines) is
a working note kept outside the repository (it quotes the SDK documents).

The GX thread's claim has a switch, `gxthreadold` (`WL_XB_GXTHREADOLD`: libogc's `GX_SetCurrentGXThread`
alone); the GXInit state's and the frame's invalidations have `gxinitold` and `gxframeinvold`, the XF
flush's safe mode `gxxfsafe` (in the table). `fifoverify` reads sampled primitives back from the FIFO and
compares them with what their writer meant (`gx_fifo_verify.h`); `xbox_nv2a_replay --fifo-check` does the
same on the host for every primitive (`host/gx_fifo_check_host.h`).

**What the GPU reaches in memory besides the vertex arrays** (`gx_reach.h`). With `fifoverify` every texture
load (its image and every mip level's tiles, the size GXGetTexBufferSize gives), TLUT load (the region's entries,
256 or 1K, 2 bytes each, whatever the palette's count: GX.pdf 8.6.3 p76) and EFB copy (the destination's whole
tiles, man GXCopyTex) is checked 32-byte aligned and whole lines (GX.pdf 8.3, man GXInitTlutObj, man GXCopyTex),
inside MEM1 or MEM2 below IOS's part (HTG 3 p.5; libogc's `MEM_VIRTUAL_TO_PHYSICAL` takes any pointer), and
inside the memory named for it (`wl_gx_reach_memory`: the textures' and the vertex arrays' arenas, the innermost
holding its base). The memory interface's watch covers MEM1 alone (OS 4.2 p.28), so an overrun in MEM2 (the
next texture, a render target, the guest's frames, the page table) is otherwise silent. Counted, the first four
logged; nothing changes what is drawn. **The GPU's writes against the processor's cache**: a copy into memory
not invalidated again (a resident target, `wl_gx_copy_efb_texture_again`, a squeeze into the park's block)
trusts that no line of it is in the cache; the switch `targetverify` (`wl_gx_target_verify`) samples such copies
on the console (cached against uncached after the GPU is done: OS 5.3 p.36, a modified line is written back when
cast out), and on the host the FIFO checker counts a processor's write over a copy's range before such a copy
(`target_overwritten`). The screenshot's widening (`wl_gx_shot_done`) invalidates the tiles the GPU wrote before
reading them (OS 5.3 p.36; the AI manual's "Modifying Data": invalidate before reading what a device wrote).

**Every FIFO command against GX's rules** (`gx_rules.h`, fed by `wii/gx_direct_wii.c`). With `fifoverify` the
console reads the FIFO's ring behind the PI's write pointer through the cached view (each span invalidated first:
the processor never stores into the ring) and decodes every command any writer sent, skipping vertex data by its
size, so only the commands' lines are read. The feed starts at a frame's start right after a token the GPU passed
(its BP 0x47 write found behind the write pointer) and starts there again after a command it cannot read (`out-of-step`:
the GPU misreads it too) or a primitive of a format not seen since; a primitive's end feeds once 64 KB are written, a
frame's start feeds the rest. 64 rules, each with its source (`wl_gx_rule_source`), counted once a draw (or a
command); the first three cases of each logged as they come (`[E][GXRULES] <rule>: draw N frame F (FIFO <address>):
BP|CP|XF|PRIM <register> = <value>; <source>`), and every 10 s `[I][GXRULES] 10 s: N commands, N primitives, N frames,
N KB fed; cost N us (N% of the time, N us a frame); in all N draws broke a rule, N out of step, N of a format not
seen, N starts (N missed)` with the counts by rule (`broken: none`, or `[E] broken (draws, or commands): <rule> N,
...`). What was not seen since the start is not known: a rule is checked only on registers written since. Only
counts. The channels (XF 0x100E-0x1011, for each channel below XF 0x1009's count): `chan-vtx-nocolor`, a channel's
material (or a lit one's ambient) the vertex's colour while XF's input count (0x1008, colours by count) has none for
it (man GXSetChanCtrl, GXSetVtxDesc; Dolphin substitutes a colour, the console reads what it reads); `lit-nrm-rows`, a
lit channel whose normal the descriptor reads by index from an array not its own (CP 0xB1 not the normal's element
bytes, or CP 0xA1 not 32-byte aligned). The second is not an SDK rule: xi-on-anything's GX-lit draws of d3d8's
per-frame rows (the normal at +20 of 32-byte rows) drew wrong colours on a Wii in nearly every frame and right in
Dolphin (console runs c31-c36), the static arrays' normal columns right on both; d3d8 now sends those draws' words at
each vertex (`dynlit`, xbox/d3d8/README.md). It is a note (`WL_GXR_NOTES`): counted, its cases kept and logged as
`[I][GXRULES] note lit-nrm-rows: ...`, but left out of `wl_gx_rules_broken`, `broken_draws` and the fault recorder,
and listed apart in the summary (`noted (not broken; N draws): lit-nrm-rows N`; `wl_gx_rules_noted`,
`wl_gx_rules_notes_text`, `noted_draws`), since the test title's skinned GX-lit draws read their normals from rows too and the
mechanism is not settled. The host's FIFO checker counts the same class
(`WlGxFifoCheck.lit_indexed_normals`, `lit_row_normals`, the first in `lit_row_first`). `tmem-alias` (hw8 tmem-audit): a draw reads an image whose main memory overlaps another image (another
address, or another format and size) read since the last whole texture cache invalidation; the cache's tags are
main-memory addresses (GX.pdf 8.6.2 p75), so the lines one left are served to the other (8.7 p83). Each summary
adds `[I][GXRULES]   TMEM: N draws read a map whose level 0 is larger than its region (legal, a cache), N images
read since the last invalidation, N not kept (table full)`: a region smaller than its texture is legal (GX.pdf
8.6.2 p75: a cache; libogc's own 32K regions do it) and only slower.

### Frames, EFB copies and render targets

**The frame buffer's rules** (`wii/gx_wii.c`'s frame and copies, `wii/gx_target_wii.c`, `wii/video_wii.c`).
Each rule below is the SDK's (RVL SDK 3.2: GX.pdf is the Graphics Library (GX) manual, VI.pdf the Video
Interface Library, ADV.pdf the Advanced Rendering manual, man the function reference; the GameCube FAQ;
the SDK's own `DEMOInit.c` and `frb-*` demos), checked against what libogc does in its place. The
corrections each have a switch of the title's folder (`xbox/README.md`, `WlGxBisect`).

| Rule (source) | How the code keeps it | Check |
| --- | --- | --- |
| The EFB is 640x528 (non-antialiased, 24-bit colour and 24-bit Z), stride 640 (GX.pdf 12.4, p137) | copies and scissors refused outside it; targets no larger than the back buffer | `copy_efb_texture`'s VCHECK, `wl_gx_target_resolvable` |
| The pixel format: RGB8_Z24, or RGBA6_Z24 for a destination alpha (`wl_gx_set_efb_alpha`); a change is not converted and stalls the pipe (GX.pdf 12.4 p137, man `GXSetPixelFmt`) | written only when it changes; the EFB cleared again at the next `wl_gx_begin_frame` (switch `efbfmtold`) | the first frame after `wl_nv2a_gx` init turns RGBA6 on |
| Copy rectangles even, destinations 32-byte aligned, a texture copy's stride whole tiles, an XFB's a multiple of 16 pixels (GX.pdf 8.9 p86, 12.1.1 p129; man `GXSetTexCopySrc`, `GXSetTexCopyDst`, `GXSetDispCopyDst`) | parks from an even column in 4x4 tiles, resolves of targets 4-aligned, the narrow display copy only when its column and width are multiples of 16 | `test_platform_target_gx` |
| A copy's clear clears only the buffers whose updates are on (GX.pdf 8.9 p87, 12.1.7 p131; FAQ graphics A008: a Z buffer left uncleared paints the scene over with the background) | the Z, colour and alpha updates are written to GX right before every clearing copy, as `DEMODoneRender` does (switch `copyclearold`) | a frame that ends in a pass without depth writes |
| A Z copy is Z24X8 from a non-antialiased EFB, never clearing on RGBA6 (GX.pdf 8.9 p87; man `GXCopyTex`, `GXSetTexCopyDst`) | parks' depth `GX_TF_Z24X8`, never with the clear flag | `test_platform_target_gx` |
| A copied texture is used only after `GXPixModeSync`, and the texture cache forgets what it held (GX.pdf 8.9 p87, appendix E.3 p182) | `GX_PixModeSync` after each copy, `GX_InvalidateTexAll` after each batch of copies | `test_platform_target_gx` |
| Texture copies unfiltered, the sample pattern pixel-centred; the display copy the mode's deflicker filter, none in progressive modes (GX.pdf 12.1.2 p129-130, 12.2.8 p136; man `GXCopyTex`; demo `frb-zcopy`) | the default filter (aa off, 1-line) around texture copies, the mode's put back before the display copy only | `copy_filter` in the test log |
| Intensity copies are luminance, 16 to 235 (man `GXSetTexCopyDst` note 1) | I4/I8 copy red, IA4/IA8 red and alpha (`GX_CTF_R*`, `GX_CTF_RA*`; switch `copyiaold`) | platform.h's contract |
| The display copy's Y scale counts lines from the source set before it (man `GXSetDispCopyYScale`); gamma 1.0 (GX.pdf 12.1.3 p130) | `setup_copy`: source, then scale, then destination | - |
| A Z texture is the last stage's, compared after texturing, nearest-filtered, unmipmapped (GX.pdf 8.10 p87-88; ADV.pdf 12) | the back buffer's restore: stage 1 reads map 1, `GX_SetZCompLoc(GX_FALSE)`, `GX_NEAR`, Z always passing and written | `test_platform_target_gx` |
| Dither applies to an RGBA6 EFB, and is to be off where a result is read back (man `GXSetDither`) | the targets' quads (restore, clears, squeeze) drawn undithered and GXInit's dither put back: a parked picture comes back exactly (switch `quadditherold`) | `quads_undithered_unless_the_switch` |
| The CPU reads the EFB only in step with the drawing (GX.pdf 15.2 p159) | `wl_gx_peek_rgba` and `wl_gx_peek_z` sync when commands are outstanding | - |
| XFBs 32-byte aligned with lines of 32-byte multiples, in MEM1 or MEM2 (VI.pdf 4.2.2 p16); GPU-written memory holds no dirty processor line (GX.pdf appendix E.3) | libogc's `SYS_AllocateFramebuffer`; each XFB's lines invalidated once, then written through the uncached mirror | - |
| After `VIConfigure`, `VIFlush` and two retraces before the mode is in use, interlaced, non-interlaced or progressive (man `VIConfigure`; VI.pdf 5.1 p22, 7.1.8 p40); the screen black until the first picture (VI.pdf 4.5 p20) | `wl_platform_video_init` waits two retraces in every mode (the SDK's demo waited twice only for non-interlaced ones); XFBs black before `VIDEO_SetBlack(false)` | the boot's first frames in 480p |
| A new framebuffer is taken at a retrace: swap and flush in the pre-retrace callback, little else there (VI.pdf 7.3 p42-44); never draw into the one scanned (VI.pdf 4.4 p20) | the present queue (`present.h`); libogc saves no floating-point registers in an interrupt, so the callbacks use none (the objects' disassembly has none) | `test_platform_present` |

What libogc does differently and why it does not matter here: its `GX_SetCopyClamp` sets the display
copy's clamp only (the SDK's sets the texture copy's too), and texture copies here use the 1-line filter,
which weighs the lines outside the rectangle at zero; its `GX_GetYScaleFactor` searches the scale from the
other side and strips the scale's odd factors where the SDK strips even ones, which gives the same scale for
the modes used (480 to 480, 480 to 576).

**Render targets** (`gx_target.h`). GX draws into one EFB, so a texture to render into takes it
from the back buffer and gives it back. `wl_gx_target_use(&target)` is called before each draw
(or clear) with the surface it goes to, NULL for the back buffer. A change of surface moves the
EFB: a back buffer with something drawn into it (`wl_gx_target_drawn`) is parked first, its
colour (RGBA8) and depth (Z24X8) copied into two blocks of the layer's own (from the allocator
`wl_gx_target_set_allocator` gives, `aligned_alloc` by default), unfiltered; a target is drawn within a
scissor of its size at the EFB's origin and is resolved when it leaves (its pixels copied into
`target.memory` in GX's RGBA8 or RGB565 tiles, which a texture object over that memory then reads,
and the target is returned to the caller to record); the back buffer is put back by a quad of the
whole of it that writes the parked colour and, through a Z texture (`GX_SetZTexture` replace, depth
test always passing), the parked depth. `wl_gx_target_clear` is a clear of a rectangle once the
frame has begun, also a quad. `wl_gx_begin_frame` gives the EFB to the back buffer, and
`wl_gx_end_frame` puts it back if a target holds it. While a target holds it,
`wl_gx_target_parked_colour` gives the back buffer's parked colour as an RGBA8 texture's image (the
part parked), for a caller that reads the picture it is drawing while it draws into a target;
`wl_gx_target_set_park_whole(true)` makes every park keep the whole back buffer for such a caller,
however small the target coming. `wl_gx_target_reload(w, h)` draws an RGBA8 target that has the EFB
back over `[0, w) x [0, h)` of it from its own memory (the restore's quad, colour alone), for a caller
whose targets keep what was drawn into them when it takes one again after others drew over it.
With lazy depth the depth's block is asked for at its first copy.
The target functions that draw use raw GX and
call `wl_gx_invalidate_shadow` after; what they leave set is listed with `wl_gx_target_clear`.
The part of the EFB that is the back buffer defaults to the video mode's width and EFB height and
is set with `wl_gx_target_set_back_buffer_size` (a game that draws a 640 by 480 picture in a taller
EFB parks and restores that). Tests: `test_platform_target` (the owner on the host stub),
`test_platform_target_gx` (`wii/gx_target_wii.c` against a recording stand-in for libogc's GX, the exact calls in
order) and the console suite's `gx_target_*` cases (read back from the EFB).

**The ramp.** `wl_gx_ramp_bind(map)` loads a 256 by 4 I8 texture whose value is its x coordinate
(nearest, clamped) into a texture map; a vertex whose texture coordinate is
`wl_gx_ramp_coordinate(v)` delivers the number `v` (0 to 1) to the TEV as the texture's colour and
alpha. It carries a value that GX has no vertex output for (a vertex shader's fog factor, a weight)
into the stages.

### When the console draws otherwise: the GX recording (`gx_record.h`)

A frame the console draws wrong is either our processor side making other GX commands on the Wii than on the host,
or GX drawing the same commands otherwise than wl/gxsoft does. The recording tells the two apart. Armed before
`wl_gx_init` (`wl_gx_record_arm`; a title's switch `gxfifo`, xbox/runtime/gxfifo.h), a shadow reads the FIFO's ring
behind the PI's write pointer from GX_Init's first command on (as the GX rules' feed reads it: each span's lines
invalidated first) and keeps the register file the bytes set: BP (the mask register 0xFE applied, the TEV's colour
registers and konst colours apart, as bit 23 of each write says), CP, XF's memory and registers. Vertex data is
skipped by its size. `wl_gx_record_request(path, info)` records the next frame begun, `wl_gx_begin_frame` to the
next one's: the register file and the TLUTs the shadow saw loaded ('S', 'T'), then the frame's bytes as they come
('C'), each range of memory a command reads written before them ('M': read through the uncached mirror right after
the draw that reads it, at each primitive's end, so a ring of vertices rewritten later in the frame is recorded as
that draw read it; a range written again only when its bytes changed; a range the frame's own EFB copies wrote left
to the player's copy), and the console's EFB at the frame's end ('B', 'P', 'Q': a shot of it in bands, the bands'
memory as GX's copies wrote it). The file goes to the card through the log's writer. The format is in
`gx_record.h`.

What it is evidence of: the commands are the bytes GX's command processor read (the ring itself), and the memory is
main memory as it was right after the draw (not the processor's cache: a line not written back is recorded as GX
read it). Not recorded: memory GX read before the frame into its caches (a texture cached in TMEM since an earlier
frame and not invalidated, the vertex cache), the EFB before the frame (the player starts it as the display copy's
clear leaves it, the far depth), TMEM's TLUTs as the loads wrote them (written at the start from their memory then),
and GX's power-on registers GX_Init never writes. A shadow that meets a byte GX knows no command for stops ("the
shadow lost the FIFO's commands at byte N") and records nothing more. A shot asked meanwhile (the play step `shot`)
takes the picture's request from it.

### When the console draws otherwise: playing a recording on the console (`gx_replay.h`)

The host's player says whether gxsoft draws a recording as the console did; the console's own player says whether
the console draws it again the same, and lets a fault frame be cut apart on the hardware itself. `wl_gxplay.dol`
(xbox/tests/gpu/gxplay_console.c, a Homebrew Channel app that returns by itself) plays each line of
`sd:/gxplay/plays.txt` (`<name> <recording> [stop=N] [leave=LIST | only=LIST] [sync] [inval]`) through the real GX: GX
is libogc's alone there (no `wl_gx_init`), the recording is read from the card twice (the plan, then the play: the
memory records straight into the pool), a drain is a draw-sync token polled for at most 3 s (a hang ends the play
with its draws named, `GX_AbortFrame`, and the next play begins), and after the play the EFB is read back whole (an
RGBA8 and a Z24X8 copy of 640 x 528) with the bands the frame's own picture copies wrote again, into
`sd:/gxplay/out/<name>.gxo` (format in `gx_replay.h`). Draws are numbered as `gxfifo_play --draws` numbers them.

On the host, `xbox/tools/gxfifo_play --stream-check` makes the same commands (`xbox/tools/gxfifo_stream.h`, the pool
at 0x10800000) and plays them through gxsoft against the recording's own play: "identical" says the moved commands
draw what the recording draws, as far as the host's GX goes. `--against <name>.gxo` compares a console play with the
host's play of the same options, and `xbox/tools/gxplay.py` makes a card's play list (`list`, a recording's stream
checked first) and its summary (`compare`). What a console play is evidence of: the same bytes GX read when the frame
was recorded, from a clean start (the vertex and texture caches invalidated, the EFB cleared, the registers the
recording knew); not reproduced are the caches' contents from before the frame and GX_Init's own values of
registers the recording never saw written.

### When the GPU stops

**The GPU hang report** (`wii/gx_hang_wii.c`). An alarm once a second (the decrementer's interrupt) reads
the command processor's FIFO read pointer; when it has not moved for 10 s while the FIFO holds commands or
a sent token is not reached, the alarm snapshots the CP's and PI's FIFO registers, up to 16 KB of the FIFO
behind the read pointer and the ring of the last GX events (frame, token, layout, array, texture, TLUT,
primitive, flush strip, EFB copy, target quad), and wakes a thread asleep until then. The thread logs them
under `[GXHANG]` with what the program said it was at (`wl_gx_hang_where`), decodes the 4 KB and 256 bytes
before the read pointer as the command processor reads them (`gx_fifo_decode.h`: the CP prefetches about
4 KB, so the command the GPU stopped in lies up to that far back; the rules the bytes break are marked),
syncs the log to the SD card, and leaves to the loader 20 s later. The events that send commands keep the
FIFO's write pointer as they began, so the report finds the event the GPU stopped after (with a full FIFO,
a megabyte behind the newest) and logs its layout, its maps' textures and the events around it. Nothing
polls: a hung GPU with the GX thread suspended at the high-water mark is seen only from an interrupt, and
until it fires the report costs one interrupt a second and a few stores an event. The GP's other registers
(the CP's and PE's counters, the PE's and PI's state) and the SDK's recovery steps (a second flush, the
PE's interrupts acknowledged, the CP's cleared, a token, `GX_AbortFrame`: GX 13.6.4 p147) are tried only
with the switch `gxhangtry`, which is off: reading them once froze a console before the report's first
line reached the card. Tests: `test_platform_gx_fifo_decode` (synthetic bytes); on the console, the
`[GXHANG]` lines.

**What the console's GPU cannot draw** (`wl_gx_check_draw`, `gx_direct.h`). GX takes some state the SDK
forbids without an error and then draws wrong or hangs: a draw with no colour channel and no texture
coordinate (with no channel, at least one coordinate must be generated: GX.pdf 7.1, p55; man
GXSetNumChans), a stage that reads a channel, a coordinate or a map that is not made, ordered or loaded,
no TEV stage or more than GX has. A primitive with neither channel nor coordinate, after others in flight,
hung the console's GPU for good; GX is never given it (a konst-only draw gets one channel from the
registers, `wl_gx_direct_layout_outputs`). `wl_gx_check_draw` finds such state in a draw: the host's
direct layer counts each finding (`xbox/tools/xbox_nv2a_replay.c` prints them), and a Wii build with
`-DWL_GX_CHECK=ON` logs the first draws found under `[GXCHECK]` (off, it costs nothing).

### TEV programs (`tev.h`)

A `WlTevProgram` describes the GX texture environment as plain data, so a translator (from the
Xbox's register combiners, say) or a hand-written effect can build it, check it and test it on the
host without GX, and apply it on the console with `wl_tev_apply`.

```c
WlTevProgram p;
wl_tev_program_init(&p);                       // swap tables as GX_Init leaves them
int k = wl_tev_konst_slot(&p, 0x80808080u);    // konst colours: 4 slots, equal colours share
WlTevStage *s = wl_tev_add_stage(&p);          // up to 16; a pass-through stage to start from
wl_tev_stage_order(s, 0, 0, WL_TEV_CH_COLOR0A0);                // texcoord 0, texmap 0, colour 0
s->kcsel = wl_tev_kcsel(k, WL_TEV_K_RGB);                       // what KONST reads in the colour half
wl_tev_stage_color(s, WL_TEV_CC_ZERO, WL_TEV_CC_TEXC, WL_TEV_CC_RASC, WL_TEV_CC_ZERO,
                   WL_TEV_ADD, WL_TEV_BIAS_ZERO, WL_TEV_SCALE_1, true, WL_TEV_PREV);   // tex * ras
wl_tev_stage_alpha(s, ...);
WlTevReport rep;
if (wl_tev_validate(&p, &rep)) wl_tev_apply(&p);   // apply validates again and refuses a bad program
```

- A stage computes `(d +- ((1-c)*a + c*b) + bias) * scale` for the colour and the alpha apart (or a
  compare, `d + (a > b ? c : 0)`); a stage reads all inputs before it writes its outputs. The inputs
  a, b and c are unsigned 8 bits (a register's low 8 bits); d and the registers hold signed 11-bit
  values, so an unclamped result feeds d and goes on (GX.pdf 9.5, p94). The scale applies to the whole
  sum, bias included (the same page; man GXSetTevColorOp, GXSetTevAlphaOp), so DIVIDE_2 with a bias is
  `(d +- lerp + bias) / 2`, which is how an exact signed dot product `(lerp - 1/2) / 2` takes one stage.
  A bias is for ADD and SUB only (the same man pages). Every enum equals libogc's value (asserted in
  `wii/tev_wii.c`), so a stage maps to the GX calls field for field.
- `wl_tev_validate` finds what the hardware would reject (stage count, inputs, ops, a bias with a
  compare, registers, texcoord without texmap, reading a texel or the rasterised colour
  with nothing bound, swap tables, konst selections, preloading PREV, a last stage that does not write
  PREV in both halves: GX.pdf 9.5, p95; man GXSetNumTevStages) and warns about what is probably a
  mistake (a register read that nothing wrote, a value written and never read, a K register selected
  that is neither set nor marked external). A half that only passes PREV through (what
  `wl_tev_add_stage` leaves) is skipped by those warnings.
- `wl_tev_eval` runs a program on one pixel (texels per texmap, the two rasteriser colours) in
  integers, with the 8.8 blend (`c + (c >> 7)` as the factor), 11-bit unclamped registers, swap tables
  and every konst selection; tests check numeric results with it. It follows the SDK's formula; its
  rounding has not been compared with a console's bit for bit. `wl_tev_eval_stages` is
  the same for a renderer (wl/gxsoft): each stage's own texel (GX gives every stage its own lookup,
  so one map read at two coordinates is two texels), no validation (checked once by the caller;
  codes taken within their fields, an unordered texel or colour read as 0).
- The helpers a translator needs: `wl_tev_konst_slot` / `wl_tev_konst_external`, `wl_tev_pool_*` (a
  register pool, REG0..REG2 before PREV), `wl_tev_needs_*` (the texture, colour channel and swap
  tables a set of inputs wants from a stage, and the colour half's and alpha half's konst
  selection (`wl_tev_needs_konst_color` / `_alpha`); two operations share a stage when their needs
  merge), `wl_tev_channels_used` / `wl_tev_texcoords_used` (counts, for `GX_SetNumChans` and
  `GX_SetNumTexGens`, which `wl_tev_apply` leaves to the caller) and `wl_tev_channels_mask` /
  `wl_tev_texcoords_mask` (the same as sets), `wl_tev_equal` / `wl_tev_hash`.
- `wl_tev_apply_ex` / `wl_tev_apply_unchecked_ex` take `WL_TEV_APPLY_SKIP_SWAPS`, which leaves the
  swap tables alone for a caller that set them once.
- `wl_tev_apply` bypasses the `wl_gx` state shadow: call `wl_gx_invalidate_shadow` after it (and
  after the draws that use the program), as for any direct GX use. `wl_gx_set_recipe` itself builds
  its recipe with `wl_tev_recipe` and `wl_tev_apply_unchecked`.
- Not modelled: indirect texturing (GX_ALPHA_BUMP channels are rejected), S10 register preloads,
  the alpha half's R8/GR16/BGR24 compares.

Tests: `test_platform_tev` (the builder, the validator's findings, the evaluator's numbers; host and
ppc-be), `test_platform_tev_gx` (`wii/tev_wii.c` against a recording stand-in for libogc's GX: what
`wl_tev_apply` writes, and the fixed recipes as programs leave GX as the hand-written recipe code did).

### Frame overlay (`overlay.h`)

`wl_gx_set_overlay(fn, user)` hangs a function on the end of every frame:
`wl_gx_end_frame` calls `fn(user, width, height)` after the program's last draw and before the display
copy, so what it draws lands over the finished picture. A menu, a notice or a gauge that belongs to the
platform rather than the program (the HOME button's menu, a battery warning) can be put there without
touching the program's renderer. Rules:

- The state is reset before the call (`wl_gx_reset_state`: the whole EFB, an orthographic projection
  over its pixels with y down, blending off) and after it, so the overlay inherits nothing and leaves
  nothing; a program that sets GX behind the shadow calls `wl_gx_invalidate_shadow` before
  `wl_gx_end_frame` as it must anyway.
- The back buffer has the EFB (a render target that held it has been resolved).
- An unset hook costs one pointer test a frame, and the program that wants the frame free when nothing
  is shown sets the hook only while something is (`wl_gx_set_overlay(NULL, NULL)` removes it). The
  hook is read on the thread that ends frames; set it from there.
- The overlay's draws are in the frame, so its quads cost the GPU what quads cost: a menu's text is
  some hundreds of them (a run of lit pixels in a glyph's row is one quad), sent in batches of 128.

`overlay.h` draws for it with no textures and no assets: `wl_overlay_begin` (blending, no depth, vertex
colours), `wl_overlay_rect`, `wl_overlay_frame`, `wl_overlay_gauge`, `wl_overlay_text` (with a
shadow; `\n` starts a line; a scale of 1 to 8 screen pixels to a glyph pixel), `wl_overlay_text_width`
and `_height`, and `wl_overlay_end`. The font is 5 by 7 pixels in a cell of 6 by 9: capitals, digits
and `. , : ; - + ! ? % / ( ) ' _ > < [ ] = *`; lower case is drawn as capitals and any other character
as a box. Hand-drawn for this library (the glyph shapes are the usual ones for a 5 by 7 matrix).
Tests: `test_platform_overlay` (the hook once a frame with the state reset around it, removable; the
quads of a rectangle, an outline, a gauge and a glyph; batches; the font's glyphs differ).

`wl_overlay_text_drawable(text)` says whether every character of a string has a glyph of its own (lower
case counts, a newline counts), for checking the words a program gives its menus.

## Audio output

The console's output (`wii/audio_wii.c`) is one stereo PCM16 stream voice of
libogc's AESND (ASND as the fallback), fed from a ring of blocks that a thread fills. The rules it
follows come from the RVL SDK 3.2 (the AI and AX function reference, "Revolution Audio Library"
RVL-06-0031-001-C, the OS page "Interrupts and Callback Functions", the Wii Programming Guidelines
RVL-06-0132-001-V) and from libaesnd's own code (its disassembly: libogc ships no source for it). We
do not use AX: AESND runs its own DSP microcode and its own AI DMA, so a rule either binds AESND
(checked in its code) or binds what we do around it.

- *The AI DMA* (AI reference: AIInitDMA, AIStartDMA, AISetDSPSampleRate, "Audio Interface" overview):
  addresses and lengths 32-byte aligned; the next buffer programmed before the running one ends, or
  the AI plays the same buffer again; no AIStartDMA while a transfer runs; the rate changed only while
  stopped, and never back from 48 kHz (also the Guidelines, 4.4, p. 24). AESND meets all four itself:
  two 384-byte buffers (2 ms at 48 kHz), 32-byte aligned; its AI interrupt programs the next one first
  thing; `AESND_Init` stops the DMA before it sets 48 kHz and starts it; `AESND_Pause` only sets a
  flag. What it cannot meet alone is the timing: the AI interrupt must run within 2 ms of the last, so
  nothing may keep interrupts off that long (the OS page: callbacks run with interrupts off and must
  not block audio interrupts). `audio_wii.c` therefore times AESND's AI interrupt on its way to
  AESND's callback (`dma_watch`: a time-base read every 2 ms): `WlPlatformAudioStats` reports the
  interrupts, the gaps of 3 ms or more, and the longest gap. A gap past 4 ms means a 2 ms buffer was
  played twice: something held interrupts off.
- *The cache* (AI overview, "Modifying Data"; AX, 2.3.1, p. 8): what the processor writes for the DSP
  is flushed (DCFlushRange) before the DSP reads it. Each block is flushed when it is finished
  (`finish_block`, `wl_gpu_buffer_commit`: aligned to 32 bytes, asserted). ASND's DSP reads the blocks
  by DMA and needs it; AESND copies a stream voice's buffer with the processor (`memcpy` into its own
  stream buffer, which it flushes) and does not.
- *Callbacks* (the OS page; AX reference, AXRegisterCallback; the GameCube Audio Programmer's Guide,
  VII 3.1-3.2, p. VII-5): a callback runs in the interrupt with interrupts off, must be short and must
  not sleep (no mutex, no semaphore wait, no GX); the work goes to a thread. The voice callback only
  moves pointers: it frees the block that just finished, hands the next ready block to the voice (or
  the silent block, counting an underrun) and posts the thread's semaphore. The audio thread (LWP 100,
  above main's 64) fills every free block. Voice changes outside a callback happen with interrupts
  off (AX, 3.3, p. 14): AESND's `AESND_SetVoice*` disable them themselves.
- *Stacks* (the OS page; AI reference, AIInit): an interrupt runs on the interrupted thread's stack,
  and libogc has no interrupt stack of its own, so every thread's stack needs room for AESND's
  interrupt (a 1152-byte copy and the voice callback) on top of its own deepest call.
- *Memory* (AX reference, AXRegisterExceedCallback): the DSP's data in MEM1. The blocks come from
  `WL_TAG_AUDIO` (MEM1); AESND's buffers are its own `.bss`.
- *Stopping* (AX reference, AXQuit): volumes faded down first, or the cut pops.
  `wl_platform_audio_stop` (every leave goes through it, `shutdown.c`) ramps the master gain to 0
  over 10 ms and waits until the ring's queued blocks, the ramp's and one silent block have been
  handed over (250 ms at most), then stops the voice, and puts the gain back for a later start.
- *The console's sound setting* (the Guidelines, 4.1 [Required] and 4.5, p. 24): applied at start.
  When the Wii is set to mono, each block is made mono after the fade (`wl_audio_downmix_mono`: the
  mean of left and right in both, which cannot clip), so a mono television loses nothing panned to
  one side. Stereo and surround play stereo.
- *AESND's stream voice* (libaesnd's code): it copies 1152 bytes at a time (2 ms at its 144 kHz
  maximum) and pads a shorter rest with silence, so the AESND block is 288 stereo frames (1152 bytes;
  6 ms at 48 kHz, 9 ms at 32 kHz) built from `fill` calls of at most `block_frames`, in a ring of 3
  (at 48 kHz the thread has 12 ms to refill). The voice must be looped, or the engine stops it at the
  end of its first buffer; the voice callback comes when a buffer has been copied out, and a buffer set
  inside it plays without a gap. ASND, the fallback, runs its voices once per 1024 output samples and
  takes one queued buffer per call (its buffers 32-byte aligned and padded, asndlib.h): 1024-frame
  blocks in a ring of 4. AUTO starts AESND and falls back to ASND when AESND consumed no block within
  600 ms. The fallback leaves AESND paused rather than quit (`AESND_Reset` spins without a bound on a
  DSP that does not answer, which is the case the fallback is for); it has not run on a console.

Each behaviour that came from these rules has an off switch, `wl_platform_audio_old(bits)` before the
start: `WL_AUDIO_OLD_STOP` (cut at once), `WL_AUDIO_OLD_MONO` (stereo on a mono setting),
`WL_AUDIO_OLD_DMA_WATCH` (no timing). A recompiled title takes them from files in its folder
(`audiostopold`, `audiomonoold`, `aidmawatchold`; `WL_XB_<NAME>=1` on the host) and logs the output's
counts every 10 s (`xbox/runtime`'s "output:" line). How to check: `test_platform_audio_fade` (the
downmix, its switch, the fade); on a console, the "output:" line (late AI interrupts 0, longest gap
near 2000 us), a mono setting heard on a mono set, and no pop on leaving.

**Audio fade.** `wl_platform_audio_fade(gain, ms)` sets the output's master gain: from where it is to
`gain` (0 to 1) linearly over `ms` milliseconds of output (0: at once), applied by the audio thread to
each hardware block after the program's `fill` (so a program's mixer is untouched: a pause menu fades
the sound out and back with one call each). While the gain is 1 and no ramp runs, a block costs a
test. Two calls between two blocks make one: the last wins, from where the ramp is. The request is
three atomics, so any thread may call it; `wl_platform_audio_gain()` returns the last target. Test:
`test_platform_audio_fade` (untouched at 1, at once for 0 ms, the ramp's shape and end, continuing from
the middle of a ramp, clamping, set before the output starts; the mono downmix and its switch). The
console's output also uses it to fade to silence before it stops (above).

**The sound setting.** `wl_platform_sound_mode` reports the console's mono, stereo or surround setting
(SYSCONF's `IPL.SND`, libogc's `CONF_GetSoundMode`; `WL_SOUND_MONO`, `WL_SOUND_STEREO`,
`WL_SOUND_SURROUND`; stereo when it cannot be read). The output applies mono itself (above); surround
plays as stereo (the console's Dolby Pro Logic is not encoded).

## Input

The raw button words equal libogc's `WPAD_*`/`PAD_*` values (asserted at build time).
A Remote reports about every 5 ms, six or seven times in a 30 Hz frame, and libogc queues the
reports (16 a Remote; `WPAD_DroppedEvents` counts a longer frame's losses). A poll reads all of
them (`WPAD_ReadPending` with a callback, which is what `WPAD_ScanPads` does with none) and folds
them into the one `WlRawRemote` (`input_reports.h`): `buttons` has every button pressed in any
report (a tap shorter than a frame is not lost; it is released in the next frame), the pointer is
the mean of the reports that had one (none if none did), `accel` is the last report's and
`accel_peak` the report of greatest magnitude (a swing, for gestures), `reports` counts them (0:
none came since the last poll, and the last state stands). A report with an error is skipped. The
folding is about 330 instructions a report (counted with `tools/qemu_icount.py` on `ppc-be`), so a
frame of one Remote's seven reports costs a few microseconds. IR is the bounded position when
libogc has a fix, else the unbounded one, so the pointer keeps tracking off-screen.
`wl_pointer_update_steady` adds a play radius that holds a hand's tremor out of the pointer: it
moves only to a reading farther than the radius from where it is held (or at the screen's edge),
and then to the reading itself, so a deliberate move has no lag. The accelerometer is
`WPAD_GForce` x 100. The remote battery byte is 0..200
on the wire, reported as 0..100. Data format and IR resolution are re-applied on every new
connection. A Remote that was connected and reads NOT_READY or TRANSFER (an extension plugged in) stays
connected with nothing pressed for up to 120 polls, then counts as gone. A GameCube controller that
answers `PAD_ERR_TRANSFER` or `PAD_ERR_NOT_READY` (libogc hands it back with nothing pressed) keeps
its last good state, so that a held trigger is not released for a frame, until twenty samples in a row
(a third of a second at 60 Hz) have failed; then it counts as gone, and returns with its next good read.
The GameCube ports are read at every video retrace (`wl_input_wii_retrace`, called from the retrace
interrupt by `video_wii.c`; `WlPadTracker` in `input_reports.h`), 60 or 50 times a second, and a poll
takes what came in since the last one: a button seen pressed in any sample is pressed for the poll, so a
tap shorter than a frame is not missed (it is released at the next poll), and the sticks and triggers
are the latest sample's. The poll reads the pads itself only when no retrace has sampled them since its
last (video not started). A second read inside one field would find no new data and answer
`PAD_ERR_TRANSFER`, so the poll never reads again after a retrace's read. `wl_platform_input_pad_stats`
counts the retrace samples, how many had fresh data, and the polls that read for themselves: on a
console the fresh share should be near all of them (about one in two would mean the pads' own polling
runs at 30 Hz). A Nunchuk's acceleration (`WPADData.exp.nunchuk.gforce`, x 100) of each report is kept
(`WlRawRemote.nunchuk_accel`, the last 16, oldest first, `nunchuk_reports` counting all), and
`input_gesture.h` finds a forward thrust in it: a rise of the forward axis by about 1 g within 130 ms,
from 150 ms of rest, with the other axes quiet (a change, not a size: the Nunchuk clips near 2 g), one
fire per thrust and a hold-off of 600 ms. Tested on synthetic traces (`test_platform_input_gesture`). Sticks are -127..127 over
the real travel of the stick (`input_shape.h`: libogc's `PAD_Clamp` takes a GameCube stick as full at
72, or 59 for the C stick, after a dead zone of 15 per axis, so a raw reading is full at 87 and 74; it
is not called, because the application's own dead zone would add to it); triggers are 0..255: the
Classic Controller's 5 bits scaled, the GameCube's 30..180 (`PAD_Clamp`'s) scaled. The Classic
Controller Pro has no analogue triggers: the digital `WL_CC_L` / `WL_CC_R` bits are the sure sign
that one is pressed (the analogue reading may stay 0), so an application ORs the two. GameCube ports are absent on the Wii Family Edition, Wii mini and vWii.
A port that reads no controller (`PAD_ERR_NO_CONTROLLER`) is reset at once (`PAD_Reset`, after the
retrace's read), as the SDK asks for every empty port (RVL man `pad/PADStatus.html`; Wii Programming
Guidelines 7.3.4, p50): a pad plugged in after boot, unplugged and replugged, origin-reset with X+Y+START
or a WaveBird switched off and on is found again within a few retraces (switch `ogcpad`, "libogc vs the
SDK"). Opposite +Control Pad directions held together read as one, Left and Up, on the Remote, the Classic
Controller and the GameCube pad, as the SDK's WPAD does for the first two (RVL man `wpad/WPADRead.html`;
guidelines 7.1.4, p38; `wl_input_dpad_exclusive`, switch `ogcdpad`). The IR camera stays on for every
Remote (`WPAD_FMT_BTNS_ACC_IR`); the guidelines ask a program without a pointer to turn it off (7.2.3, p44),
which needs a call the platform does not have yet.

**Rumble.** `wl_platform_rumble` and `wl_platform_pad_rumble` honour the console's setting for
Wii Remote vibration (SYSCONF's `BT.MOT`, libogc's `CONF_GetPadMotorMode`; `wl_platform_rumble_enabled`):
with it off they only stop the motor. Each call that changes nothing is dropped (every real call
is a report sent to a Remote), and a Remote that reconnects is taken to be still. A motor is
either on or off: for a strength in between, the caller switches it on and off by frame (a duty
cycle), and should keep the switching to some tens a second.
The Wii Programming Guidelines ask that a motor stop during a pause and after a reset (7.1.11, p40: the
exit path and the HOME menu's pause stop them) and switch no more than 100 times a second (7.1.12, p40).

Tests: `test_platform_input_shape` (the sticks' and triggers' ranges, the pointer), `test_platform_input_reports`
(a frame's reports folded, `WlPadTracker`), `test_platform_input_gesture`, `test_platform_input_wii`
(`wii/input_wii.c` against stand-ins for WPAD, PAD and the keyboard: a Remote with a Nunchuk or a Classic
Controller, a GameCube pad, a Remote that drops out for a moment), `test_platform_host`.

## HOME menu and wrist strap reminder (`home_menu.h`, `strap_screen.h`, `home_shell.h`)

What a Wii program that pauses for HOME needs, with nothing of any game in it. Three layers, each usable
without the next.

The SDK's HOME Menu library, which the Wii Programming Guidelines ask a title to use (11.1, p65), is not
available to a homebrew program; this one keeps the guidelines' triggers: HOME alone opens it, at once,
with no question first (11.2, p65), a Classic Controller's HOME too (11.6, p66). The strap reminder is the
guidelines' 7.1.3 (p37), the weak battery notice their 7.2.19 (p47).

**`home_menu.h`: the menu and the notices.** `WlHomeMenu` is a state machine with no console in it:
`wl_home_menu_step(menu, raw, extra_nav, home_extra, world, now_us, ops)` is given the controllers each time
the program reads them (`extra_nav` and `home_extra` are for a controller the console does not have, such as
a scripted one) and calls its `WlHomeOps` (pause, sound fade, reset, leave, a visible flag, a log line; each
may be NULL). HOME (a Remote's, or a Classic Controller's own) opens the menu, Resume / Reset / Return to the
loader (asked about first); HOME again or B closes it; the pause is made only if the program was not paused
already; the buttons held as it closes are kept from the program (`wl_home_menu_blocks_input`) until let go
or a time. The notices need no menu: a Remote with no Nunchuk or Classic Controller while a player is on it
in play, and a weak battery (looked at every two seconds, told once per fall, a 0 before the first status
report not counted). What a program may set is in `WlHomeConfig` (`wl_home_config_default()` fills it):

| Field | Meaning |
|---|---|
| `title`, `resume_label`, `loader_label`, `confirm_text`, `cancel_label`, `batteries_heading`, `remote_label`, `hint_menu`, `hint_confirm` | the words (NULL: the default) |
| `reset_label` | NULL: no reset item; else the item is there while `world.in_play`, and `ops.reset` is called after the menu has closed and resumed the program |
| `notice_battery`, `notice_no_extension` | the notices' templates (`{port}` is the Remote's number, `{percent}` the battery); NULL: that notice is never given |
| `classic_swap` | false: the Classic Controller's A accepts and B goes back, as the Wii's menus have them; true: swapped |
| `stick_threshold` | a stick counts as up or down beyond this (64) |
| `fade_ms`, `no_extension_us`, `notice_us`, `battery_check_us`, `swallow_us`, `battery_low`, `battery_good` | the times and levels (0: the default of each: 300 ms, 1.5 s, 7 s, 2 s, 1.5 s, 10 %, 15 %) |

`wl_home_navigation(raw, config)` is what the controllers give the menu, as bits of `WL_HOME_NAV_*` (the
Remote's D-pad, 1, 2, A and B; the Classic Controller's; the stick of a Nunchuk or Classic Controller; a
GameCube pad's). `home_menu_draw.c` draws the menu and the notices with `overlay.h`
(`wl_home_menu_draw`, `wl_home_menu_draw_notices`), between the caller's `wl_overlay_begin` and
`wl_overlay_end`. The text is in the overlay's font; `wl_overlay_text_drawable` checks it.

**`strap_screen.h`: the reminder.** `WlStrapScreen` shows a plain screen at the first look (when enabled):
a title, up to six lines (one of them kept for a Nunchuk, shown only while one is connected) and a prompt
that is dim until the controllers stop being ignored (a second) and lit after. A fresh press of A after
that goes on; an A held from before, or through the second, does not; the program is kept from the A until
it is let go (or 1.5 s). It is shown once. `WlStrapConfig` has the words, `classic_swap` and the two times.
`wl_strap_screen_draw` draws it.

**`home_shell.h`: both on the console.** `WlHomeShell` owns a menu and a reminder and does the console's
part: `wl_platform_audio_fade` for the sound, `wl_platform_exit(WL_EXIT_LOADER)` for the leave (or the
program's own hook), and the overlay (`wl_gx_set_overlay`) hooked only while the menu, a notice or the
reminder shows, so a closed menu costs the frame nothing. The program fills a `WlHomeShellOps`
(`set_paused`, `reset`, `leave_for_loader`, `log`, and two that read the program: `world`, asked for each
look at the menu and not while the reminder is up, and `strap_enabled`, asked once at the first poll, so
that the program's settings can be read late), calls `wl_home_shell_poll(shell, raw, now_us, extra_nav,
home_extra)` each time it reads the controllers, and shows its game no controller while
`wl_home_shell_blocks_input` is true and no rumble while `wl_home_shell_open` is (both safe from any
thread). The reminder takes the controllers first: HOME does nothing under it. The shell owns the
overlay hook and must not be moved once initialised.

Tests: `test_platform_home_menu` (opening and closing, the items, the confirmation, held buttons, each
controller's navigation, the notices' timing and debounce, the configuration, the words drawn),
`test_platform_strap_screen` (the first second, held A, each controller, the words, the configuration),
`test_platform_home_shell` (the overlay hooked and let go, the sound, the program's hooks, the reminder
before the menu), all on the host backend and the big-endian build.

## Logging, the console and the stop screen

**Logging** (`wii/log_wii.c`). A line goes to an in-memory ring (the crash screen, the overlay), to
`SYS_Report` (the EXI UART: OSREPORT, the console's debug output and what `tools/dolphin_run.py` collects
from an emulator; plain `printf` does not reach it), to the screen's console in debug builds, to the
remote log when it is open, and to `<dir>/log-NN.log` on the SD card once `wl_platform_log_init` was given
a directory after the card was mounted (a second call opens it if the first had none; NN is the first
free number of 00 to 99).

**The writer thread** (`log_writer.h`, `log_ring.h`). No thread that logs writes the card: the line is
copied into the file's ring (64 KB, about 25 s of a busy run's lines) and the logging thread goes on. A
line the ring has no room for is dropped and counted, never waited for. An LWP thread of the lowest
priority but one (8: below the I/O thread's 32 and the program's 64, above the idle thread and
`pthread_create`'s 0) empties the ring into the file, syncs it to the card (libfat keeps what is
written in its sector cache until the file is synced or closed) at most every 2 s
(`WL_LOG_SYNC_SECONDS`), and every 10 s (and at the end) logs `log: N lines, M dropped, F folded, written by the writer thread`
with its own times (the longest sync, the longest job). It sleeps on a condition while nothing is
logged: the first line into its empty ring, a ring of 16 KB or a job wakes it, so it costs nothing
until there is something to write. Why: a write to the card is IOS's (the processor idles meanwhile) and
takes tens to hundreds of milliseconds, and the thread that logs is usually the game's, holding the
guest lock, so card 28's console had the guest's interrupts held off for a second and more at each
picture and paid a sync every 2 s. The same thread writes the files other diagnostics hand it:
`wl_platform_log_job` runs a function there, in order (the play harness's `shot` BMP: the EFB's copy
stays on the game's thread, its rows and file are the writer's), and a `WlLogStream` takes a file
written in pieces (a GPU capture, a RAM dump): the bytes are copied on the caller (a guest page faults in
there, not in the card's driver) into 64 KB chunks handed over when full. The log is lossless (since
card 30, which dropped 17109 of ~45.8k lines behind 1 GB of press captures): the writer writes the lines
waiting before each job, so a line waits for one job's write, not a queue of them; a stream owns at most 4
chunks (256 KB) that it uses again, and its producer waits there for the writer (counted in its closing
line `... N chunks of 64 KB, W waits for one, T ms`) instead of taking the heap; a chunk the heap refuses is
asked for once, not every 2 ms (card 30's 6248 `malloc(65544) failed` lines); a run of identical lines keeps
its first 3 and then `the line above N more times`, and the wrap layer (`wii/heap_wrap_wii.c`) writes a kind
of heap failure 3 times, then at 4, 8, 16, ... with its count. A long job may call `wl_platform_log_yield`
between its writes to let the lines out. The writer's loop, ring and queue are an engine in `log_writer.c`
(`WlLogWriter`) that `wii/log_wii.c` drives with its LWP locks and thread, so the host tests it on a slow
fake card. Off: the title folder's `logwriterold` (`wl_platform_log_lossless_set(false)`): as on card 30
(jobs back to back first, a new chunk per piece up to 2 MB waiting, every repeat written). A card that
stalls is waited out in memory (card 31 dropped 686 lines, the script's `finished` among them, while the
card sat 58 s in one dump and 56 s in one sync): `wl_platform_log_ring_set(WL_LOG_RING_BYTES)` moves the
ring into 256 KB of the heap's at the start (the census row `log ring`; asked again at half the size down to
128 KB), ~2800 lines of 92 bytes (cards 32-39 used at most 44 KB of the 1 MB, `WL_LOG_RING_BYTES_OLD`, they had), and from then on a line that finds it full makes the oldest give way,
never itself, so a run's last lines are always there for the exit's flush (which waits for the job in
progress); the file marks the gap (`N lines lost here: the file's ring of K KB was full`), and the count
ends `its lines waited at most W ms` (the longest backlog). Off: the title folder's `logringold`. Locks: `g_mutex` for the rings and the job queue (copies
only), `g_io` (recursive) for the file and a running job, always taken before `g_mutex`; both are LWP
mutexes, which raise the writer to a waiting thread's priority (the OS guide, 9.4.5.2). Off: the title
folder's `syncwriteold` (`wl_platform_log_writer_set(false)`): the logging thread writes the ring out and
syncs it at 4 KB or 2 s, and a job runs on the thread that hands it, as before 2026-10-27. The host has
no writer (a job runs on the caller).

**The writer's processor time** (`log_writer.h`). On card 32 a textrace dump of 154 KB took 61 s after 28 s in
the queue, one sync 52 s and one job 128 s, while the card's own commands took 5.4 ms: at priority 8 under a busy
game the writer's own work (the dump's formatting, libfat's and newlib's copies) waited for gaps in the game's,
and a woken writer waited for one to even start. The writer now stays raised to 65 (the card's calls' priority;
asleep, it costs nothing) and paces itself while it works: after each 2 ms charged it sleeps 8 ms
(`WL_LOG_PACE_RUN_US`, `WL_LOG_PACE_SLEEP_MS`), so the game keeps at least 80% of the processor. Its time is
measured either way: between two pace points (`wl_platform_log_pace_point` after each piece of work, `_io` after
a call to the card) a gap under 1 ms is its own, a gap that ended a call to the card is the card's up to the
card's last answer (`wl_platform_log_pace_card`, stamped by fs_wii.c's raised transfer) and away after it when
long, and any other long gap is away (preempted). A dump's line, a stream's, and every 10 s `log writer: ...`
say its own, the card's and away times, its sleeps, and what the raised writer took at most from the game.
`tests/platform/test_platform_log_writer.c` runs it against a busy "game" on the writer's processor (the writer
at nice 19): 20 ms of formatting took 1236 ms (own 18, card 118, away 1099) at its own priority and 382 ms raised
(own 22, card 118, 30 sleeps 242 ms), charging the game 81 ms. Off: the title folder's `writercpuold`
(`wl_platform_log_pace_set(false)`).

`wl_platform_log_flush` (the stop screens, the profiler, `wl_platform_log_backtrace`, a guest crash,
`wl_platform_exit`) still writes everything on the calling thread before it returns: it waits for the
writer's write in progress, runs the queued jobs and syncs the file. A CPU exception's report goes to
OSREPORT and the screen and does not write the file: it runs in the crashed thread, which may hold
libfat's lock, and waiting for that would hang the report. So a crash or a power-off loses the last 2 s
of the file's lines, no more. Tests: `test_platform_host` (the ring of lines), `test_platform_log_ring`
(the file's ring: lines whole and in order, drops counted; a stream's bytes in order), `test_platform_log_writer`
(48 MB streamed through a slow fake card while 6000 lines are logged: `0 dropped`, every line in order, the
stream at its 4 chunks; the old way dropped 5288 of them), `test_platform_heap_wrap` (a repeated failure counted).

### Console and stop screen (`stop.h`)

A program in bring-up, before its renderer draws, still needs to say what it does and why it
stopped.

- `wl_platform_console_start()` starts libogc's text console in the video's back buffer
  (`wl_platform_video_init` first, if need be), so `printf` shows on the screen. It takes one of the
  video's framebuffers rather than allocating a third (600 KB of MEM1's heap at 640x480); the
  program's frames cover the text once they start. Idempotent; on the host it does nothing and
  stdout is the terminal.
- `wl_platform_console_report(tag, fmt, ...)` writes a line to stdout and to the log.
- `wl_platform_stop_screen(fmt, ...)` does not return. It reports the message and logs it as an
  error, flushes the log, puts the console's framebuffer back on the screen after the last frame
  presented (`wl_platform_video_wait_shown`, then `VIDEO_SetNextFramebuffer`: the retrace
  interrupt would otherwise show the last frame over the text), and waits for HOME on a Remote or
  START on a GameCube controller, or a reset or power event, to leave for the loader. The first stop
  wins; one reached while stopping only waits. On the host it prints to stderr and exits with
  status 1, or calls the hook of `wl_host_stop_set_hook` (a test leaves it with `longjmp`).
- `wl_platform_missing_symbol(name)` is the stop for a function the program does not provide:
  `tools/link_stubs.py` defines every unresolved symbol as a function that calls it.

Tests: `test_platform_stop` (the message and its log line, the missing-symbol wording, a long message cut,
the first stop winning; host); the Wii's wait for HOME is checked on the console.

## Finding faults: backtraces, the sampling profiler, the hardware counters

Each of these costs nothing until it is asked for, so a run on the console can carry them all.

### Backtraces (`backtrace.h`)

```c
uint32_t callers[8];
uint32_t n = wl_platform_backtrace(callers, 8, 0);   // callers[0]: where this call was made from
wl_platform_log_backtrace("net", "no memory for a packet", 0);   // "[E][net] ... from 80012345 8003a0f0 ..."
```

The addresses are the 32-bit return addresses up the frame chain, for `addr2line -e program.elf`
(or the linker map). Each PowerPC EABI/SysV frame holds its caller's frame at offset 0, and the
return address into a function is kept in the frame above the one that returns to it, so the walk
needs no unwind tables and no allocation, and works from a log path, an exception handler or a
failed `malloc`. On the Wii only MEM1 and MEM2 are read, so a stack overrun that damaged the chain
ends the walk instead of raising a second fault. The walk ends at the thread's first frame, at a
back chain that does not rise, at a misaligned or unreadable frame, and at a return address of 0.
`wl_platform_backtrace_from(sp, lr, ...)` does it for a context given by its registers (the crash
report uses it: the interrupted code's link register comes first). The portable walker
`wl_backtrace_walk` reads through a callback, which is how the tests run it on any host against a
synthetic stack. On the host stub of an x86 machine, whose frames are not PowerPC's, the functions
return 0; on the `ppc-be` test build they walk the real chain.

Optimised code may inline or tail-call, so the addresses name call sites that still exist; the
functions that were inlined away are not listed.

The optional exit wrappers make a program log every way
out of itself: `exit`, `_exit`, `abort` and `SYS_ResetSystem` write `exit(0) from 80012345 ...`
(tag `exit`) and flush the log, then go on. It is a link-time `--wrap` of those four symbols to
`wii/trace_wii.c`; a build without CMake passes `--wrap=exit --wrap=_exit --wrap=abort
--wrap=SYS_ResetSystem` itself.

The crash report (`wl_platform_crash_report_install`, `wii/crash_wii.c`: the OS layer's "Exceptions")
logs the interrupted code's registers and its callers the same way. Tests: `test_platform_backtrace`
(the walker over synthetic stacks on any host, the real chain on ppc-be).

### Sampling profiler (`profile.h`)

Where does a frame's time go, function by function? A periodic interrupt records where the
program was, into a ring, and `tools/wl_profile.py` turns the samples into tables.

```c
static uint32_t storage[1000 * 20 * 14];            // (4 + depth) words a sample
WlProfileRing ring;
wl_profile_ring_init(&ring, storage, sizeof storage / 4, 10, WL_PROFILE_STOP_WHEN_FULL);
wl_profile_start(&ring, 1000);                      // 1000 samples a second
...                                                 // the frames to profile
wl_profile_stop();
WlProfileDumpInfo info = {.hz = 1000, .note = "a10, 20 s of play"};
wl_profile_dump_file(&ring, &info, "sd:/profile.txt");   // and/or wl_profile_dump_log(&ring, &info)
```

```sh
tools/wl_profile.py program.elf profile.txt                 # or a log: the lines can sit among others
tools/wl_profile.py program.elf profile.txt --top 40 --callers update --tree 2 --timeline --hot 20
```

- **The interrupt.** libogc2's decrementer interrupt saves the interrupted thread's registers into
  that thread's `KThread::ctx` and then runs the tick tasks (`tuxedo/tick.h`) with interrupts off,
  on the exception stack. `wii/profile_wii.c` is a periodic tick task: it reads pc, lr and r1 from
  `KThreadGetSelf()->ctx`, and records them with the time base's low word and the thread. Nothing
  is allocated or locked, and no system call is made. The rate is 1 to 10000 a second; the period
  varies by up to a sixteenth either way (`wl_profile_jitter`), so a sampler at 1 kHz does not lock
  to a 30 Hz frame.
- **A late interrupt samples once.** The decrementer is taken only with interrupts on (Broadway
  manual 4.5.9, p.175; p.482: right after the `mtmsr` that sets EE), and libogc's tick tasks then run
  every period they missed back to back (`tuxedo/tick.c`, `KTickTaskRun`), where the SDK's periodic
  alarm skips them (OS guide 6.2, p.47-48 printed; OSAlarm.c). A call whose next period is already
  due takes no sample (`wl_profile_missed`) and counts in the ring's `late` (the dump header's
  `late=`): an interrupts-off stretch shows as one sample at the instruction after it, and `late`
  says how many periods it hid. The title folder's `profileburst` (`wl_profile_set_burst`) samples
  every call, as before.
- **A sample** is `4 + depth` words (depth 0 to 16): time, thread, pc, lr, then the return addresses
  up the stack (`wl_platform_backtrace_from`, which reads only MEM1 and MEM2, so a damaged stack
  ends the walk). Ten callers make 56 bytes; a second of play at 1 kHz is 56 KB. The ring is the
  caller's storage. `WL_PROFILE_STOP_WHEN_FULL` keeps the first samples and counts the rest
  (`dropped`); `WL_PROFILE_OVERWRITE` keeps the latest.
- **Cost.** Per sample the interrupt runs about 400 instructions for ten callers (the exception
  entry and exit, the tick task list, the stack walk, the 56 bytes written, the next period): about a
  microsecond, so 0.1% of the processor at 1 kHz and 1% at 10 kHz. That is counted from the code,
  not measured on a console; the on-console test measures the same work with and without 10000
  samples a second and logs it (`INFO profile cost`). The ring's lines of the data cache are the
  other cost: a sample writes one or two.
- **The dump** is text: `WLPROF 1 hz=... tbhz=... depth=... samples=... total=... dropped=...
  thread=... note=...` and a `WLPS tick thread pc lr callers...` line per sample (hexadecimal; the
  callers up to the last non-zero), each under 200 characters. `wl_profile_dump_log` writes them with
  `SYS_Report` (OSREPORT, the debug output; not the log ring or the SD log file), `wl_profile_dump_file`
  to a file (`fopen`, so `sd:/...` on the console). A sample is about 95 characters at depth 6 and
  130 at depth 10; 10000 samples through the UART is over a megabyte.
- **The tool** reads the ELF's symbol table (pyelftools) and the dump (any file with those lines in
  it; a log with several profiles gives several reports). It prints the sampling summary, each
  thread's share, and the top functions by their own samples and by samples anywhere on the stack;
  `--callers FUNC` gives who calls a function and where its time goes, `--tree [MIN%]` the call tree
  from the outermost recorded frame down, `--hot [N]` the hottest instructions with source lines
  (addr2line), `--timeline [S]` the busiest functions in each step of S seconds, `--thread N` one
  thread (1 is the busiest), `--collapsed FILE` folded stacks for `flamegraph.pl`. A sample's stack
  is its pc, the link register when that lies outside the function pc is in (a function that has
  not called anything yet keeps its caller there; one that has keeps its own return address in the
  stack), then the return addresses; they are looked up one instruction before. Frames the compiler
  inlined are not there, and the walk is `depth` deep, so the tree starts at the outermost frame
  recorded, which for deep code is not the thread's first function.
- **What the samples are.** The sample is taken when the interrupt is taken, so:
  - Code that runs with interrupts off (libogc's critical sections, the IOS calls) is not
    interrupted; its time is credited to the instruction after the interrupts come on again.
  - A profile taken in an emulator is not the console's: the emulator delivers the decrementer at the
    end of a translated block (a sample's pc is a block's end, so a function's total is right and its
    hottest instruction is not) and counts about one cycle an instruction with no cache or memory
    latency, so it shows the instructions executed, not where the console waits. On a console, cache
    misses and the GX FIFO and bus waits show up as the time spent on the instruction that waits.
  - A sample says nothing of time spent in other threads' interrupts (audio, IOS) except that the
    interrupted code was late.
- **Arming it from a file (`profile_arm.h`).** A program that an emulator or the Homebrew Channel
  starts cannot be run under a profiler by hand, so it reads `profile.txt` from its folder when it
  starts and, if there is one, launches a watcher thread (`wl_profile_arm_config_load`, then
  `wl_profile_arm_launch`); without the file nothing is allocated or started. The file is lines
  of `name value` (`#` starts a comment, a value is followed by the end of the line, a blank or
  `#`; `name=value` is the same): `seconds 20` (how long to sample), `after 10`, `skip 1`, `repeat 1`
  (profiles one after another), `hz 500` (1 to 10000), `depth 12` (0 to 16), `log 1` (also write
  the samples to the log) and `note words` (the dump header's note). Unknown names and non-numbers
  go to a callback with their line number and leave the settings as they were; the values are then
  clamped. The program supplies three hooks that read its own state from the watcher's thread and
  must not block: `ready` (profile now? it also writes words for the header, such as the level),
  `stop` (end this profile early?), `advanced` (the stretch just profiled is over, so wait for the
  next one: without it a tour would profile one level `repeat` times). `after` and `skip` are the
  hooks' to read from the settings (the watcher does not know their unit). Each run allocates
  its ring (`seconds * hz` and a tenth over, at most `max_ring_bytes`, 4 MiB by default, with a
  warning when it clips), samples until `seconds` have passed by the clock or `stop` says so,
  writes `<folder>/profile<N>.txt` (`wl_profile_arm_dump_path`, N from 1; `<folder>/<prefix>profile<N>.txt`
  with the config's `prefix`, `wl_profile_arm_dump_path_named`: a program run several times on one card, each
  run named, keeps every run's dumps) and the log lines, and
  frees the ring. The log carries `[profile] sampling ...`, `<path>: WL_OK` and `[profile] done`
  (a script can wait for the last in an emulator's output). The decisions are
  `wl_profile_arm_step`, a function of the state, the hooks and a time, which returns what to
  do (nothing, start, stop, finish); `wl_profile_arm_run` carries them out on the calling thread
  against `WlProfileArmOps` (the clock, the sleep, the sampler; each defaults to the platform's),
  so tests run whole tours on a fake clock and a fake sampler.
- **Tests.** `tests/platform/test_platform_profile.c` (host and big-endian: the ring, both modes,
  the jitter, the dump format and file, a sample taken from the real stack on the big-endian
  build), `tests/platform/test_platform_profile_arm.c` (the control file's parser, the step function against a
  fake program, the watcher over a fake clock and sampler, and on a thread; also big-endian),
  `tests/tools/test_wl_profile.py` (parser, symbols, stacks, tables, the command line over
  an ELF made with the host compiler), and `check_profile` in the console runner (a busy loop and
  a second thread under the real decrementer: the samples land in the loop, name its caller and the
  thread, are about 1 ms apart and not evenly, and stop when stopped).

### Hardware counters (`hwcount.h`)

Where the sampling profiler says which functions take the time, this says which hardware resource
the time is spent waiting for: is a frame bound by the processor (and by its memory, its branches or
its instruction count) or by the GPU (and by transform, fill, textures or vertex fetch)?

It is off unless `hwcount.txt` is in the program's folder (`wl_hwcount_arm(folder)`; without the
file nothing is started and every call below tests one flag). Lines of `name value`: `seconds 1` (a
log block every so many seconds), `cpu 1`, `gp 1`, `vcache 1`, `timeline 1` (marks and the FIFO
sampler), `fifo_hz 480`, `selftest 1`, `threshold 0` (MMCR0's THRESHOLD for a group that takes it
from here), `first 60` (frames to let go by), `raw 0` (also log each group's raw counters and the
block's sums, `sum cpu <group> <windows>: ...`), `cpu_groups 127` (the mask of the CPU groups that
rotate; 8191 all thirteen) and `l2enhance 0`.
`wl_gx_begin_frame` and `wl_gx_end_frame` call the engine, and xiwl's own waits for the GPU
(`wait_token`, so `wl_gx_sync`) and for a free display buffer are bracketed, so a program that
uses `wl_gx_*` has nothing to add. A program that waits elsewhere (its own `GX_DrawDone`, a frame
limiter) brackets that wait with `wl_hwcount_wait_begin(WL_HWWAIT_GPU)` or `WL_HWWAIT_DISPLAY` and
`wl_hwcount_wait_end`. Marks: `wl_hwcount_mark(id)` (0 to 15; `wl_hwcount_mark_name` names one).

- **The processor.** The Broadway's performance monitor, rule by rule with its citations (IBM's
  Broadway user's manual, chapter 11): [docs/broadway-counters.md](../../docs/broadway-counters.md).
  The registers are written frozen (MMCR0 DIS), zeroed, selected and started, counting in every
  state with no interrupt. One group a frame in rotation: the default seven (`ipc`, `dcache`, `l2`,
  `branch`, `mix`, `icache`, `tlb`, cycles on PMC1) and six opt-in ones (`lat0`, `lat16`, `lat63`:
  the L1 data misses' latency by the threshold event; `l2hit`; `bpred`: the branch streams against
  PMC4's reserved mispredict encoding; `disp`: dispatched instructions and branches), chosen by
  `cpu_groups`. `_pki` figures are per 1000 completed instructions, `_pkc` per 1000 cycles, `%` a
  share of the cycles (or, for `fp` and `int`, of the instructions). Counted over the frame's whole
  period by every thread and interrupt, minus the bracketed waits, as differences modulo 2^32.
  An emulator may not model them: the engine checks the cycles against the time base (12 a tick, within
  30%) and that the instructions count, keeps no processor metric until a window has counted them,
  and marks the counters invalid, with one log line, after three windows of wrong cycles or two of
  zero instructions. When armed it logs the processor's configuration (`cpu config:`: HID0, HID2,
  HID4, L2CR, FPSCR, the GQRs) and, with `l2enhance 1`, first turns on the L2's 64-byte fetch mode
  and miss-under-miss (`wl_platform_cpu_tune`'s own sequence, docs/broadway-counters.md; off by default
  here, on at the runtime's boot).
- **The GPU.** One pair of GX's metrics a frame (perf0 and perf1 by libogc's `GX_PERF0_*` and
  `GX_PERF1_*` numbers, which are the Dolphin SDK's) in seven groups: the XF/RAS
  group (`GX_InitXfRasMetric`'s: RAS busy, GP clocks, XF waiting for input, XF waiting to hand on),
  transform clocks with vertices, lighting clocks with texels, triangles with texture-memory stalls,
  quads with texture-cache misses, XF waiting for input with texture-unit idle, the bottom of the XF
  pipe with vertex-cache stalls; and the vertex cache's own check/miss/stall counters every frame.
  The units are told their events by `wii/hwcount_wii.c` itself, with the SDK's register values
  (`wl_hwcount_gp_regs`: XF 0x1006, BP 0x23, 0x24 and 0x67, CP 0x20 and CP register 3, every unit
  written for every group), not by `GX_SetGPMetric`: libogc's gives the XF's metrics 0 to 9 and
  the texture unit's 0 to 8 their neighbour's value (its `XF_WAIT_IN` selects the wait-out event,
  its `TEXELS` the texture unit's idle clocks, its `TX_MEMSTALL` the cache misses), switches off
  only the unit of the metric it set last (so `GX_InitXfRasMetric`'s rasterizer and XF events stayed
  on in the groups after it), and its `GX_SetVCacheMetric` is empty (the vertex cache's counters
  never counted).
  Fractions are shares of the GP's clocks: the XF/RAS group measures them (its clocks counter), the
  pairs use the window's time at that measured rate (243 MHz nominal: the Hollywood bus is four times
  the time base). libogc's `GX_ReadGPMetric` never stores through its second pointer (its first
  instruction after the loads overwrites r4: confirmed by disassembling `libogc.a`), so the counters
  are read from the command processor's registers, the addresses its own readers use:
  0xCC000040/44/48/4C (32 bits in two 16-bit halves, read again if the high half moved), the vertex
  cache at 0xCC000050/54/58 and the FIFO's read/write distance at 0xCC000030. perf0 is on counter 0
  (0xCC000040) and perf1 on counter 3 (0xCC00004C; the memory-request metrics on counter 2), the
  texels counted in fours, as the SDK's `GXReadGPMetric` reads them; the self-test can move them.
  What the GP figures mean: `xf wait-in` the XF had no vertex to transform (the command stream is
  behind: the processor, or vertex fetch), `wait-out` it had vertices that setup and the rasterizer
  could not take (the pixel side is behind), `ras busy` the rasterizer busy, `xfrm`, `lit`, `bot`
  the XF's transform, lighting and output stages busy, `tc miss/ktexel` texture-cache misses per
  1000 texels fetched, `tx stall` the texture unit waiting on memory; all `%` are shares of the
  GP's clocks in the window.
- **Self-test.** `wl_hwcount_selftest_begin()` selects the vertex metric on both counters (the
  XF's vertices on counters 0 and 1, the vertex cache's on 3); the program draws N vertices, syncs,
  and calls `wl_hwcount_selftest_end(N)`: the lowest slot that reads N is perf0's, the higher of 2
  and 3 that does perf1's, and if none does the GPU counters are marked invalid ("gp: no counters").
  Without that call the engine decides from the windows: a GPU group set that reads all zero over two
  rotations is invalid. An emulator that gives zeros is found the same way, and the log says so rather
  than printing nonsense.
- **Timeline.** A mark sends a draw-sync token (the same sequence `wl_gx_sync` uses) and stamps the
  time the processor gave it; the token interrupt (`GX_SetDrawSyncCallback`) stamps the time the GPU
  passed it, and the block shows each mark's mean offset into the frame for both: the gap is how far
  the GPU lags there. A mark flushes the write-gather pipe, so it perturbs the frame a little. The
  FIFO's fill (the GP's read/write distance) is sampled by a tick task at `fifo_hz` and at each mark.
- **The log.** A block a second: the frame's mean and worst time and the processor's waits for the
  GPU and the display (`block`), two `cpu:` lines (the first: IPC, `L1D miss/ki` and its `load`
  miss cycles, `L1I miss/ki` and its `fetch` miss cycles, the L2's data misses and instruction
  `I-miss/kc`), two `gp:` lines, `fifo:`, `marks`, and a
  `verdict:`. Medians of the samples of each metric since the last block (about five samples of each
  group a second at 30 frames); a metric not measured shows `-`.
- **The verdict** (`wl_hwcount_verdict`, a pure function of a `WlHwcountView`: the medians, the
  frame's mean time, the waits and the FIFO's share). The frame *fits* when it is within 5% of the
  target and the processor waits for the display at least 10% of it. Else the GP is *starved* (the
  processor is the bound) when most of the witnesses agree: XF waiting for input at least 60% of the
  clocks, the FIFO at most 10% full on average, the processor waiting for the GPU less than 10% of
  the frame. The processor's cause is then named. Three cycle shares compete, each over its
  threshold, and the one furthest over wins: memory (L1 data load miss cycles, 30%), instruction
  fetch (L1 instruction fetch miss cycles, 20%), branches (the branch unit held by two unresolved
  branches plus waiting for LR or CR, 15%). With none over: instruction fetch for an IPC under 0.6
  with at least 20 L1 instruction misses per 1000 instructions, branches for 15 mispredicts per
  1000 instructions, pipeline stalls for an IPC under 0.6, else compute. Otherwise the GPU is the bound and the part that most exceeds its
  threshold is named: transform (XFRM + lighting clocks 30%), fill/TEV (RAS busy 50% or XF waiting to
  hand on 30%), texture (texture-memory stalls 15%, or 100 texture-cache misses per 1000 texels with
  RAS at least 30% busy), vertex fetch (vertex-cache stalls 15%); *mixed* when none is over. These
  thresholds (`WlHwcountThresholds`) are starting values read off the counters' definitions, not
  tuned on a console: the first runs on one are what set them.
- **Cost.** A window costs a handful of SPR reads and writes and register reads at the frame's start,
  and the FIFO sampler's tick, a few instructions each, at `fifo_hz`. The PMC reads are about ten
  cycles each.
- **Tests.** `tests/platform/test_platform_hwcount.c` drives the engine with a fake machine (the
  register encodings, the modulo arithmetic, medians, the file, the verdict on each kind of frame,
  rotation, waits, marks and tokens, the self-tests, the log). The machine's Wii half
  (`wii/hwcount_wii.c`) is compiled by the Wii build; what it reads is the console's to confirm.

## Network: sockets and the remote log

### Sockets (`net.h`)

```c
wl_net_start();                          // after wl_platform_fs_ios_init; returns at once (DHCP takes seconds)
if (wl_net_wait(15000) != WL_OK) { /* no network: WL_ERR_NET_DOWN from every call, or play offline */ }

WlSocket s;
wl_net_socket(WL_NET_UDP, &s);
WlNetAddr me = {wl_net_local_address(), 5000}, peer = {WL_NET_ADDR(192, 168, 0, 7), 5000};
wl_net_bind(s, &me);
wl_net_set_nonblocking(s, true);
wl_net_sendto(s, data, size, &peer);
WlNetAddr from;
int32_t n = wl_net_recvfrom(s, buffer, sizeof buffer, &from);   // n >= 0 bytes, WL_ERR_AGAIN if none yet
```

One header for the console's and the host's network, so the code above runs in a host test over
loopback (`tests/platform/test_platform_net.c`, also on the big-endian build) and on the Wii:

- **Starting.** libogc's `net_init` blocks until DHCP answers; `wl_net_start` calls `net_init_async`
  and `wl_net_state` / `wl_net_wait` report `WL_NET_STARTING`, `WL_NET_UP` or `WL_NET_FAILED`. Every
  socket call returns `WL_ERR_NET_DOWN` until it is up. The network needs IOS's network module, so
  start it after `wl_platform_fs_ios_init` (a reload of IOS drops every IOS handle, sockets too).
- **Addresses.** `WlNetAddr` is the IPv4 address (`WL_NET_ADDR(a, b, c, d)`) and the port in host
  byte order; the lwIP `sockaddr_in` (with its length byte) and the host's are made inside.
  `wl_net_parse_address` takes dotted decimal only.
- **Errors.** libogc's calls return a negative errno in newlib's numbering (its `soc_common.o`
  converts IOS's codes with a table); the host's errno numbers differ for a few. Both become the
  same results: `WL_ERR_AGAIN` for would-block (and a signal), `WL_ERR_NET_INPROGRESS` for a
  non-blocking connect that has started, `WL_ERR_NET_REFUSED`, `_RESET`, `_TIMEDOUT`, `_NOTCONN`,
  `_ADDRINUSE`, `_UNREACH` and so on (`net.h`), `WL_ERR_ARG`, `WL_ERR_NOMEM` (no socket left: IOS has
  about 24), and `WL_ERR_FAILED` for the rest. `wl_net_last_errno` has the raw number for a log
  line. A program that needs another system's numbers (Winsock's `WSAECONNREFUSED` is 10061, not
  10000 + errno) maps from the results.
- **Select.** `wl_net_poll` over up to 64 sockets, on `net_poll` (libogc's `net_select` has a
  16-socket fd_set). `WL_NET_POLL_ERROR` and `_HUP` are reported whether asked for or not; a
  non-blocking connect that finishes shows as writable, and `wl_net_connect_result` says how. On the
  console IOS says how a connect ended only by connecting again (libogc's idiom: `EALREADY` or
  `EINPROGRESS` while it goes on, `EISCONN` when it is done, the error when it failed), and `SO_ERROR`
  is not relied on: so the backend keeps the address of a pending connect
  and `wl_net_connect_result` connects again (its `out` can be `WL_ERR_NET_INPROGRESS`: ask again).
  `net_stream` does not rest on the poll either: it also connects again every 200 ms, and tries to
  accept whether or not the poll said so.
- **What IOS lacks.** `getpeername` (keep the address `wl_net_accept` and `wl_net_connect` gave),
  `FIONREAD` (libogc's `net_ioctl` handles `FIONBIO` only: `wl_net_bytes_available` returns
  `WL_ERR_UNSUPPORTED` on the console) and `SO_TYPE` (`wl_net_socket_proto` answers from a table this layer keeps);
  a socket returned by `wl_net_accept` is blocking.
- **Checked.** The host backend is tested on loopback: UDP with senders, truncation and broadcast,
  TCP connect/accept/stream/shutdown, a non-blocking connect and a refusal, poll with timeouts,
  the errno mapping and the address text. The Wii backend is compiled (with `-Werror`) and the
  console runner checks it on a console when the network comes up (UDP and TCP to the console's own
  address). The connect-again path has not been checked on a console.

### The remote log (`net_stream.h`)

A run on a console with no cable to a computer is started, watched and collected over Wi-Fi:
`tools/wii_net_run.py` sends the DOL with wiiload, takes the log and the files the run writes, and
sends `QUIT` when the run must end, so that the Homebrew Channel is there for the next one.

```c
wl_net_stream_open("192.168.1.20:7777", "a30 bench");  // or "listen:7777": the PC connects to the Wii
wl_net_stream_watch_files("sd:/xi/logs", "play");    // what the run writes there is sent when closed
...
wl_net_stream_close(3000);                              // END, after at most 3 s of flushing (also a shutdown hook)
```

- **Free when off.** The log sinks (`wii/log_wii.c`, the host's) test one atomic flag per line
  (`wl_net_stream_tee`, `net_internal.h`). Open, a line is a copy into a 32 KB ring under a short lock.
- **It never stalls the program.** One thread (priority of the system watcher, 24 KB stack) does all the
  network work: brings the network up (`wl_net_start`), connects with retries a second apart (or listens),
  and empties the ring. A ring that is full drops the new line and counts it; the next line that fits is
  preceded by `[W][wlnet] N lines dropped` (or, if the log goes quiet first, the note is queued when the thread frees room). A peer that takes nothing for `WL_NET_STREAM_STALL_MS` (3 s)
  is let go: the lines in flight are counted as lost, the thread connects again and says so. The lines
  logged before the first connection wait in the ring.
- **Which end connects.** `host:port` (the program connects to a listener) or `listen:port` (it accepts the
  PC). The second is for a PC behind a NAT, WSL2's for one; see `tools/wii_net_run.py`.
- **The protocol.** Text lines, then raw bytes where a line says so: `HELLO WLNET1 <run>`, the log lines as the
  sink formats them, `FILE <name> <size>` and that many bytes, and `END` last. A line of the log that would
  start like a control line gets a space before it. From the PC: `QUIT`, which makes the program leave
  (`wl_platform_exit(WL_EXIT_LOADER)`, so the shutdown hooks and the card's flush run). The thread hears it
  whatever the title is doing, which is how a hung run is ended.
- **The files.** `wl_net_stream_watch_files(root, dirs)` sends a file once it is closed (the written hook
  below), when it is directly in `root` or in a subfolder named in `dirs`, no larger than 16 MB. The thread
  reads it from the card when its turn comes; a file written again before then is sent once. The profiler's
  dumps (`profileN.txt`, written with stdio) tell the hook themselves.
- **The stop screen** (`wii/stop_wii.c`) leaves for the loader by itself 10 s after it appears while the
  remote log is open, so an unattended run that crashes does not keep the Homebrew Channel away.
- **Tests.** `test_platform_net_stream` over loopback (host, Release and big-endian): lines and files
  arrive in the protocol's form, the escape, a full ring drops and says so, QUIT, the listen mode, and the
  two file features below.

## libogc vs the SDK

The Wii build calls libogc 3.1.0 (the tuxedo kernel under libogc's names) where a Nintendo title calls the SDK.
Every call our libraries make into libogc, libfat, libasnd, libaesnd and libwiiuse (234 symbols, found by joining
the Wii build's undefined symbols with the libraries' definitions, plus the header inlines) was compared with the
SDK function it stands for: the Dolphin SDK's source for GX, OS, VI, AI and PAD (the same hardware) and the RVL SDK
3.2 reference (`man/en_US/<library>/`) for what is Wii-only. Most calls write the same registers in the same order;
the ones that do not, and what we do about each, are below. The full table, call by call, is kept with the SDK
notes outside the repository (it paraphrases the SDK).

**Replaced** (`sdk_ogc.h`; `sdk_ogc.c` the portable arithmetic and the switches, `wii/sdk_<area>.c` the calls). Each
area's replacement is on by default; an empty file in the title folder gives libogc's calls back (`WL_XB_<NAME>` on
the host, where only the arithmetic exists). `wl_sdk_ogc_options(dir)` reads them; `xbox/runtime`'s boot calls it
before GX starts, and the log says which areas kept libogc.

| switch | area | libogc's deviation | the SDK's way (citation) | what the console shows if it matters |
|---|---|---|---|---|
| `ogcgx` | GX display copy | `GX_GetYScaleFactor` computes from EFB/XFB (inverted), returns the last scale tried, and `__GX_GetNumXfbLines` reduces the step while it is odd | `GXGetYScaleFactor`, `__GXGetNumXfbLines`, `GXSetDispCopyYScale` (Dolphin SDK `gx/GXFrameBuf.c`; RVL man `gx/Framebuffer/GXGetYScaleFactor.html`) | a PAL 528-line EFB copied to a 574-line XFB: 575 lines, one past the buffer. Our modes (480 on 480, 480 on 576) get the same step either way (`test_platform_sdk_ogc`) |
| `ogcos` | OS mutexes, semaphores, interrupt locks | an unlock or a condition wait by a thread that does not hold the mutex loops for ever with interrupts off (tuxedo's `KMutexUnlock`, `KCondVarWait`), and a contended lock in an interrupt handler returns without the mutex; `LWP_SemPost` counts past the semaphore's max; `IRQ_Disable` clears MSR[FP] as well as MSR[EE] | `OSUnlockMutex` and `OSWaitCond` do nothing for a caller that is not the owner (Dolphin SDK `os/OSMutex.c`; RVL man `os/Mutex/`); `OSDisableInterrupts` clears EE alone (`os/OSInterrupt.c`) | a freeze with nothing on screen, in the log or in the audio; a burst of retrace services after a load; an FP-unavailable exception after each critical section. `wii/sdk_os.c` follows each mutex's owner (an unlock by another thread is skipped and counted, a lock in an interrupt only tries), keeps each semaphore's max, and `wl_sdk_os_irq_off` clears EE alone: for `wii/thread_wii.c`'s mutexes and semaphores and the locks of `wii/atomic_wii.c` and `xbox/runtime/mem_wii.c` |
| `ogcvi` | VI framebuffers | `SYS_AllocateFramebuffer` is a bare `memalign`; the XFB is then written through the uncached address with its old lines still in the data cache | memory another unit reads is dropped from the cache before it is handed over (`DCInvalidateRange`: Dolphin SDK `os/OSCache.c`; RVL man `os/Cache/`) | a 32-byte block of old heap bytes on the picture whenever the cache writes a dirty line back. `wl_sdk_vi_alloc_framebuffer` invalidates the XFB's lines |
| `ogcsd` | SD card | `__io_wiisd` selects the card, sends the command and deselects it as separate IOS calls, with no lock (`libogc/wiisd.c`); libdvm locks its cache, but our reads straight from the card go round it | the SDK's storage libraries queue every request and run one at a time (RVL man `nand/`, `dvd/`) | a read straight from the card fails (it falls back to libfat, logged once) or a libfat write fails (a disk error in the title) when two threads use the card. `wl_sdk_sd_disc` is `__io_wiisd` with every call under one lock, given to libdvm and used for the direct reads |
| `ogcpad` | GameCube ports | `PAD_Read` reports an empty port as `PAD_ERR_NO_CONTROLLER` and stops sampling it until `PAD_Reset`, which only `PAD_ScanPads` calls; our reads go to `PAD_Read`. Its no-response test is also the SDK's inverted (`libogc/pad.c` against the Dolphin SDK `pad/Pad.c`): a wired pad that stops answering gives one zeroed good sample before it is dropped, a WaveBird waiting for its controller is dropped | the program resets every port that reads no controller (RVL man `pad/PADStatus.html`, `pad/PADReset.html`; Wii Programming Guidelines 7.3.4, p50, required; the SDK's `DEMOPadRead` after each read) | a pad absent at boot, unplugged and replugged, origin-reset (X+Y+START) or a WaveBird switched off never works again until a restart. `wii/input_wii.c` resets the empty ports after each retrace's read; a port being probed reads NOT_READY, so one reset is in flight at a time; the log names a port that lost its pad and one found again |
| `ogcdpad` | +Control Pad | wiiuse passes Left+Right and Up+Down on as they come | the SDK's WPAD reads Left+Right as Left and Up+Down as Up for the Remote and the Classic Controller (RVL man `wpad/WPADRead.html`); the guidelines ask it of every +Control Pad, the GameCube pad's included, and of reads OR-ed together (7.1.4, p38, required) | a program that takes both (a menu cursor, a weapon switch) moves both ways in one frame. `wii/input_wii.c` applies `wl_input_dpad_exclusive` (`input_shape.h`) to each poll's words, after a frame's reports are folded; the log counts it at 1, 2, 4, ... |

**Not replaced, and why** (each checked against how our code calls it):
- `GX_SetCurrentGXThread` has no check that the GX thread is paused at the FIFO's high-water mark (the SDK asserts:
  RVL man `gx/GfxFIFO/GXSetCurrentGXThread.html`); `wl_gx_claim_thread` (`wii/gx_wii.c`) makes it.
- `GX_Begin` never sends the transform unit's flush that `GX_SetMisc(GX_MT_XF_FLUSH)` asks for; `wii/gx_flush_wii.c`
  sends it (`gxxfsafe` for the SDK's safe mode).
- `GX_SetGPMetric` selects the neighbouring events and `GX_ReadGPMetric` loses the second counter;
  `wii/hwcount_wii.c` writes the registers itself.
- `GX_SetChanCtrl` with any channel but `GX_COLOR0A0` also overwrites ALPHA1's control (the SDK: only
  `GX_COLOR1A1`; Dolphin SDK `gx/GXLight.c`, `GXSetChanCtrl`). The NV2A path sets ALPHA1 last, so it holds.
- `GX_Init`'s FIFO and state: the CP FIFO registers in low/high pairs, no CP control reset after `GX_SetGPFifo`, no
  sync on `GX_SetCPUFifo`'s linked path, a CP interrupt handler that acknowledges both FIFO interrupts before it
  reads the status, texture maps 0-7 left unloaded and a different default TMEM region callback (Dolphin SDK
  `gx/GXInit.c`, `gx/GXFifo.c`). Our counters on the console (no write off the GX thread, no high-water pause)
  say the FIFO paths are not taken; the state after init is the GX-init owner's (`wii/gx_wii.c`).
- `GX_AbortFrame`'s clean-up empties the FIFO at the write pointer and rewrites three of its registers (the SDK
  re-attaches a copy at the base): hang recovery and exit only.
- Texture objects: `GX_InitTexObj` leaves a mipmapped texture's max LOD 0, `GX_InitTexObjLOD` clamps the bias only
  at exactly 4.0, `GX_InitTlutRegion` truncates sizes of 4K and more, `GX_InitTexCacheRegion` makes NONE 32K: none
  is reached with our arguments (`wl_gx_tex_init_ex` always sets the LOD; biases are 0; TLUT regions 256 and 1K).
- libogc's other kernel differences (tuxedo): objects come from 64-slot pools shared with libogc and a reused mutex
  slot is not reset; a thread that exits keeps the mutexes it holds (the SDK's `OSExitThread` releases them); periodic
  tick tasks run every missed period back to back in one interrupt (the SDK's alarms skip them, `os/OSAlarm.c`);
  `SYS_Report` allocates, also from the crash handler; threads of one priority run in creation order, not the order
  they became ready (`os/OSThread.c`). They are the threads owner's to rebuild.
- `STM_ShutdownToStandby` turns the video off before it checks the power controller and returns on a failure, and
  `SYS_ResetSystem(SYS_RETURNTOMENU)` returns when the menu cannot be launched; the SDK stops the processor or falls
  back to a hot reset (RVL man `os/OSShutdownSystem`, `os/OSReturnToMenu`). The exit path then waits on a retrace
  that never comes.
- VI: libogc's video encoder writes register 0x65 as 3 where every RVL SDK path writes 1, and PAL 50 Hz uses
  libogc's own timings (288 lines a field, other blanking): the analog picture's, not the timing's.
- AESND (libaesnd) has no SDK counterpart: its DSP program mixes the 2 ms block the AI plays next and needs the
  processor's interrupts within that window; the SDK's AX works a 3 ms frame ahead (RVL man `ax/`). A stop can be
  lost to its interrupt's write-back, and its DSP program never hands the DSP to ASND's (the fallback is silent).
- GameCube pads: libogc never needs `PAD_Reset` for a port that stopped answering (the SDK does: RVL man
  `pad/PADReset`), and `PAD_Read` inverts one test, so a dropped pad gives one empty sample and stays dead.
- Retrace callbacks run without a fresh FP context (the SDK gives them one); ours use no FP instruction, and
  tuxedo saves the owner's FP registers on a nested use anyway.
- `DCFlushRange` and `DCInvalidateRange` touch one line for a zero size at an unaligned address (the SDK returns);
  ours are 32-byte aligned and non-empty.

**How to check:** `test_platform_sdk_ogc` (host and ppc-be) checks the arithmetic against the SDK's numbers and a
transcription of libogc's. On the console the log's `sdk_ogc` line names the areas that kept libogc,
`wl_sdk_os_stats` counts the unlocks by a non-owner, the locks in interrupts and the posts past a max (a first
non-owner unlock is logged), and an app with one switch file is the A/B of that area.
