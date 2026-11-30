// SPDX-License-Identifier: MIT
// The console's GX recording (gx_record.h): the FIFO's ring read behind the PI's write pointer, as the GX rules' feed
// reads it (gx_direct_wii.c: each span's lines invalidated first, the processor never storing into the ring, the
// gather pipe writing memory), from GX_Init's first command (wl_gx_wii_record_start) to the end of the run; memory
// read through the uncached mirror (what the GPU reads: main memory, not a line the processor has not written back).
// The ring is read at each frame's start (wl_gx_wii_record_frame) and at a primitive's end once GXREC_PUMP_BYTES
// are written, or at every primitive's end while a frame is recorded (wl_gx_wii_record_pump), so the ring, 1 MiB,
// never laps the reading. The switch gxstatefull (gx_statefull.h) arms the same shadow and sends its register file
// back to GX at each frame's start (wl_gx_wii_statefull_frame).
#include <malloc.h>
#include <stdio.h>
#include <string.h>

#include <gccore.h>
#include <ogc/lwp_watchdog.h>

#include "wl/platform/gx_record.h"
#include "wl/platform/gx_statefull.h"
#include "wl/platform/log_writer.h"
#include "wl/platform/platform.h"
#include "wl/platform/wii/gx_wii_internal.h"

#define TAG "GXREC"
#define PI_REG(off) (*(volatile uint32_t *)(0xCC003000u + (off)))
#define PI_BASE 0x0Cu
#define PI_END 0x10u
#define PI_WRITE 0x14u
#define GXREC_PUMP_BYTES 0x10000u // written since the last read: read at a primitive's end (the shadow)
#define BAND_ROWS 16u
#define PICTURE_FRAMES 30u // frames the picture is waited for after the recorded one

typedef enum { REC_IDLE, REC_ASKED, REC_RUNNING, REC_PICTURE } RecState;

static struct {
    bool armed, started, failed;
    bool shared, copied;     // the picture through the shot's request (gxfifoshared); the recorder's own copy made
    uint32_t copy_x, copy_w; // that copy's EFB column and width (wl_gx_wii_copy_picture)
    uint32_t base, end, pos; // the ring (physical); the next byte to read
    WlGxRecorder *rec;
    volatile RecState state;
    char path[160], info[512];
    WlLogStream *stream;
    void *band[64];
    uint32_t bands, frame, waited, written, pumps;
    uint64_t t0;
    // the bands' lender (wl_gx_record_lender): the bands lent, frames waited for it
    WlGxRecordLendFn lend;
    void *lend_user;
    bool lent;
    uint32_t lend_waits, lent_n, heap_n;
} r;

void wl_gx_record_lender(WlGxRecordLendFn lend, void *user) {
    r.lend = lend;
    r.lend_user = user;
}

bool wl_gx_wii_record_on;

void wl_gx_record_arm(void) {
    r.armed = true;
}

bool wl_gx_record_armed(void) {
    return r.armed && r.started;
}

bool wl_gx_record_busy(void) {
    return r.state != REC_IDLE;
}

uint32_t wl_gx_record_written(void) {
    return r.written;
}

void wl_gx_record_picture_shared(bool on) {
    r.shared = on;
}

static bool mem_read(void *user, uint32_t address, void *dst, uint32_t bytes) {
    (void)user;
    // (MEM1 24 MiB at 0, MEM2 64 MiB at 0x10000000: through the uncached mirror 0xC0000000 + physical)
    if (!((address < 0x01800000u && bytes <= 0x01800000u - address) ||
          (address >= 0x10000000u && address < 0x14000000u && bytes <= 0x14000000u - address))) {
        return false;
    }
    memcpy(dst, (const void *)(uintptr_t)(0xC0000000u | address), bytes);
    return true;
}

static WlResult stream_write(void *user, const void *data, uint32_t bytes) {
    return wl_platform_log_stream_write(user, data, bytes);
}

void wl_gx_wii_record_start(void *fifo, uint32_t bytes) {
    if (!r.armed || r.started) {
        return;
    }
    r.rec = memalign(32, sizeof *r.rec);
    if (r.rec == NULL) {
        WL_LOG_E(TAG, "no memory for the recorder's shadow (%u bytes): not armed", (unsigned)sizeof *r.rec);
        r.armed = false;
        return;
    }
    wl_gx_recorder_init(r.rec, mem_read, NULL);
    r.base = PI_REG(PI_BASE) & 0x03FFFFE0u;
    r.end = (PI_REG(PI_END) & 0x03FFFFE0u) + 32u;
    // (GX_Init's commands from the ring's first byte: libogc's GX_InitFifoBase puts the write pointer there)
    r.pos = r.base;
    if (r.base != ((uint32_t)(uintptr_t)fifo & 0x03FFFFE0u) || r.end - r.base != bytes || r.end > 0x01800000u) {
        WL_LOG_E(TAG, "the FIFO's ring 0x%08x-0x%08x is not the one made (%p, %u bytes) or not in MEM1: not armed",
                 (unsigned)r.base, (unsigned)r.end, fifo, (unsigned)bytes);
        r.armed = false;
        return;
    }
    r.started = true;
    wl_gx_wii_record_on = true;
    WL_LOG_I(TAG, "shadow on: every FIFO command from GX_Init on decoded (gx_record.h), ring 0x%08x-0x%08x",
             (unsigned)r.base, (unsigned)r.end);
}

// the ring's bytes [from, to) fed
static void span(uint32_t from, uint32_t to) {
    uint8_t *p = (uint8_t *)(uintptr_t)(0x80000000u | from);

    if (to <= from) {
        return;
    }
    DCInvalidateRange(p, to - from);
    (void)wl_gx_recorder_feed(r.rec, p, to - from);
}

static void pump(uint32_t least) {
    uint32_t wp = PI_REG(PI_WRITE) & 0x03FFFFE0u, ahead;

    if (!r.started || r.failed || wp < r.base || wp > r.end) {
        return; // (a display list being built moves the CPU's FIFO elsewhere: read once it is back)
    }
    ahead = wp >= r.pos ? wp - r.pos : (r.end - r.pos) + (wp - r.base);
    if (ahead < least || ahead == 0u) {
        return;
    }
    r.pumps++;
    if (wp >= r.pos) {
        span(r.pos, wp);
    } else {
        span(r.pos, r.end);
        span(r.base, wp);
    }
    r.pos = wp == r.end ? r.base : wp;
    if (wl_gx_recorder_lost(r.rec) && !r.failed) {
        r.failed = true;
        WL_LOG_E(TAG, "the shadow lost the FIFO's commands at byte %u (%u commands GX does not know, %u primitives "
                      "of a size not known): no recording from here on",
                 (unsigned)r.rec->parser.bytes, (unsigned)r.rec->parser.bad, (unsigned)r.rec->parser.unknown_size);
    }
}

void wl_gx_wii_record_pump(void) {
    if (r.started) {
        pump(r.state == REC_RUNNING ? 1u : GXREC_PUMP_BYTES);
    }
}

WlResult wl_gx_record_request(const char *path, const char *info) {
    if (!r.armed || !r.started) {
        return WL_ERR_STATE;
    }
    if (r.failed) {
        return WL_ERR_FAILED;
    }
    if (r.state != REC_IDLE || path == NULL) {
        return WL_ERR_AGAIN;
    }
    snprintf(r.path, sizeof r.path, "%s", path);
    snprintf(r.info, sizeof r.info, "%s", info != NULL ? info : "");
    __sync_synchronize();
    r.state = REC_ASKED;
    return WL_OK;
}

static void bands_free(void) {
    if (r.lent) {
        r.lent = false;
        (void)r.lend(r.lend_user, false, r.band, r.bands, 0u);
    } else {
        for (uint32_t i = 0; i < r.bands; i++) {
            free(r.band[i]);
        }
    }
    for (uint32_t i = 0; i < r.bands; i++) {
        r.band[i] = NULL;
    }
    r.bands = 0;
}

// the picture's bands: the lender's (WL_ERR_AGAIN: busy, asked again next frame), else the heap's
static WlResult bands_take(uint32_t count, uint32_t band_bytes) {
    uint32_t i;

    if (r.lend != NULL) {
        WlResult res = r.lend(r.lend_user, true, r.band, count, band_bytes);
        if (res == WL_OK) {
            r.lent = true;
            r.bands = count;
            r.lent_n++;
            return WL_OK;
        }
        if (res == WL_ERR_AGAIN && r.lend_waits < WL_GX_RECORD_LEND_WAIT) {
            r.lend_waits++;
            return WL_ERR_AGAIN;
        }
        WL_LOG_I(TAG, "%s: the bands' lender %s (%u frames waited): the heap asked", r.path,
                 res == WL_ERR_AGAIN ? "stayed busy" : "refused", (unsigned)r.lend_waits);
    }
    for (i = 0; i < count; i++) {
        if ((r.band[i] = memalign(32, band_bytes)) == NULL) {
            break;
        }
    }
    r.bands = i;
    if (i < count) {
        return WL_ERR_NOMEM;
    }
    r.heap_n++;
    return WL_OK;
}

static void finish(const char *why) {
    if (r.stream != NULL) {
        wl_platform_log_stream_close(r.stream);
        r.stream = NULL;
    }
    bands_free();
    r.state = REC_IDLE;
    WL_LOG_I(TAG, "%s: %s", r.path, why);
}

static void begin(void) {
    WlVideoInfo vi;
    WlGxRecordSink sink;
    char info[768];
    uint32_t i, rows_all, band_bytes, head[2 + 64];
    WlResult res;

    wl_platform_video_info(&vi);
    rows_all = vi.efb_height;
    uint32_t count = (rows_all + BAND_ROWS - 1u) / BAND_ROWS;
    count = count < 64u ? count : 64u;
    band_bytes = (uint32_t)wl_gx_tex_bytes(WL_GX_TEX_RGBA8, vi.fb_width, BAND_ROWS);
    res = bands_take(count, band_bytes);
    if (res == WL_ERR_AGAIN) {
        return; // (REC_ASKED still: the next frame asks again)
    }
    r.lend_waits = 0;
    if (res != WL_OK) {
        finish("no memory for the picture's bands: nothing recorded");
        return;
    }
    r.frame = wl_gx_frame_index();
    r.stream = wl_platform_log_stream_open(r.path);
    if (r.stream == NULL) {
        finish("cannot make the file: nothing recorded");
        return;
    }
    snprintf(info, sizeof info,
             "frame %u\nfb_width %u\nefb_height %u\npillarbox %u\npicture_x %u\npicture_width %u\nband_rows %u\n"
             "build " __DATE__ " " __TIME__ "\n%s",
             (unsigned)r.frame, (unsigned)vi.fb_width, (unsigned)vi.efb_height, vi.pillarbox ? 1u : 0u,
             (unsigned)vi.picture_x, (unsigned)vi.picture_width, BAND_ROWS, r.info);
    sink.user = r.stream;
    sink.write = stream_write;
    res = wl_gx_recorder_begin(r.rec, &sink, info);
    if (res != WL_OK) {
        finish(wl_result_name(res));
        return;
    }
    head[0] = r.bands;
    head[1] = BAND_ROWS;
    for (i = 0; i < r.bands; i++) {
        head[2 + i] = (uint32_t)(uintptr_t)r.band[i] & 0x3FFFFFFFu; // (little-endian on the file: swapped below)
        head[2 + i] = __builtin_bswap32(head[2 + i]);
    }
    head[0] = __builtin_bswap32(head[0]);
    head[1] = __builtin_bswap32(head[1]);
    (void)wl_gx_recorder_put(r.rec, 'B', head, (2u + r.bands) * 4u, NULL, 0);
    // (the bands filled first, and their lines written back before the copy drops them: a line GX never writes keeps
    // the fill, and a writer other than the copy shows past its tiles: wl_gx_picture_band_check)
    {
        uint32_t fill;
        memcpy(&fill, WL_GX_PICTURE_FILL, 4);
        for (i = 0; i < r.bands; i++) {
            uint32_t *w = r.band[i];
            for (uint32_t k = 0; k < band_bytes / 4u; k++) {
                w[k] = fill;
            }
            DCFlushRange(r.band[i], band_bytes);
        }
    }
    r.copied = false;
    r.copy_x = r.copy_w = 0;
    if (r.shared) {
        // (the switch gxfifoshared: the shot's request, as before; a set's or a press's shot asked meanwhile takes
        // the slot, and its wl_gx_shot_done widens these bands in place: card 38's menu.gxf)
        wl_gx_shot_request_bands(r.band, r.bands, BAND_ROWS, r.frame);
    }
    r.t0 = gettime();
    r.state = REC_RUNNING;
    WL_LOG_I(TAG, "recording GX frame %u into %s (%u KB of registers and TLUTs first; the picture's %u bands %s, "
                  "%u lent and %u from the heap in all)",
             (unsigned)r.frame, r.path, (unsigned)(sizeof r.rec->regs / 1024u), (unsigned)r.bands,
             r.lent ? "lent" : "the heap's", (unsigned)r.lent_n, (unsigned)r.heap_n);
}

void wl_gx_wii_record_copy(void) {
    // (the recorded frame's end, before its display copy: the same EFB a shot copies, into the recorder's bands)
    if (r.state != REC_RUNNING || r.shared || r.copied || wl_gx_frame_index() != r.frame) {
        return;
    }
    wl_gx_wii_copy_picture(r.band, r.bands, BAND_ROWS, &r.copy_x, &r.copy_w);
    r.copied = true;
}

// The bytes the recorded frame's commands copied to `address` (the recorder's copy list), 0 when none
static uint32_t copied_to(uint32_t address) {
    for (uint32_t i = r.rec->copies; i-- > 0;) {
        if (r.rec->copy[i].start == address) {
            return r.rec->copy[i].end - r.rec->copy[i].start;
        }
    }
    return 0;
}

static void picture(void) {
    WlVideoInfo vi;
    uint32_t i, head[7], band_bytes, flags = 0, width = 0, x = r.copy_x;
    char why[200];

    wl_platform_video_info(&vi);
    band_bytes = (uint32_t)wl_gx_tex_bytes(WL_GX_TEX_RGBA8, vi.fb_width, BAND_ROWS);
    // (the bands as the GPU wrote them, once its frame retired: their lines dropped first, OS 5.3 p.36)
    for (i = 0; i < r.bands; i++) {
        wl_gpu_buffer_invalidate(r.band[i], band_bytes);
    }
    // (what the bands hold judged: each one's copy in the frame's commands, its width the same for all, GX's bytes
    // in all the copy's lines and nobody's past them; the shared slot's picture of this frame)
    for (i = 0; i < r.bands; i++) {
        uint32_t rows = vi.efb_height - i * BAND_ROWS < BAND_ROWS ? vi.efb_height - i * BAND_ROWS : BAND_ROWS;
        uint32_t bytes = copied_to((uint32_t)(uintptr_t)r.band[i] & 0x3FFFFFFFu);
        uint32_t w = bytes / (((rows + 3u) / 4u) * 64u) * 4u; // (RGBA8: 64 bytes a tile of 4 x 4)

        if (bytes == 0u && r.rec->copies < WL_GX_RECORD_COPIES) {
            flags |= WL_GX_PICTURE_NOT_COPIED; // (a full list may have dropped it: told only when it has room)
        }
        w = w != 0u ? w : r.copy_w;
        if (width != 0u && w != width) {
            flags |= WL_GX_PICTURE_WIDTHS;
        }
        width = width != 0u ? width : w;
        flags |= wl_gx_picture_band_check(r.band[i], band_bytes, rows, w, vi.fb_width, vi.picture_x, true);
    }
    if (!r.shared && !r.copied) {
        flags |= WL_GX_PICTURE_NOT_COPIED;
    }
    if (r.shared && wl_gx_shot_frame() != r.frame) {
        flags |= WL_GX_PICTURE_OTHER_FRAME;
    }
    if (r.shared) {
        x = width < vi.fb_width ? vi.fb_width - width : 0u; // (narrow: the EFB's last columns, gx_wii.c's pic_x)
    }
    head[0] = __builtin_bswap32(vi.fb_width);
    head[1] = __builtin_bswap32(r.bands * BAND_ROWS);
    head[2] = __builtin_bswap32(r.frame);
    head[3] = __builtin_bswap32(flags);
    head[4] = __builtin_bswap32(x);
    head[5] = __builtin_bswap32(width);
    head[6] = __builtin_bswap32(vi.picture_x);
    // ('P' the header, then a 'Q' record a band)
    (void)wl_gx_recorder_put(r.rec, 'P', head, sizeof head, NULL, 0);
    for (i = 0; i < r.bands; i++) {
        (void)wl_gx_recorder_put(r.rec, 'Q', r.band[i], band_bytes, NULL, 0);
    }
    wl_gx_picture_flags_text(flags, why, sizeof why);
    if ((flags & WL_GX_PICTURE_SUSPECT) != 0u) {
        WL_LOG_W(TAG, "frame %u's picture SUSPECT (%s): copied %u wide from column %u, %u bands", (unsigned)r.frame,
                 why, (unsigned)width, (unsigned)x, (unsigned)r.bands);
    } else {
        WL_LOG_I(TAG, "frame %u's picture: copied %u wide from column %u, %u bands, every line GX's (%s)",
                 (unsigned)r.frame, (unsigned)width, (unsigned)x, (unsigned)r.bands,
                 flags != 0u ? why : "as copied");
    }
}

void wl_gx_wii_record_frame(void) {
    if (!r.started) {
        return;
    }
    pump(1u);
    switch (r.state) {
    case REC_ASKED:
        if (r.failed) {
            finish("the shadow lost the FIFO's commands: nothing recorded");
            break;
        }
        begin();
        break;
    case REC_RUNNING: {
        const WlGxRecordStats *s = &r.rec->stats;
        WlResult res = wl_gx_recorder_end(r.rec);

        WL_LOG_I(TAG, "frame %u recorded in %u ms: %u KB of commands, %u memory ranges (%u KB; %u written again, "
                      "%u unchanged), %u ranges the frame's copies wrote, %u unreadable, %u too large, %u TLUTs (%u as "
                      "loaded), %u display lists (%u not read), %u indexed XF loads not read; %s",
                 (unsigned)r.frame, (unsigned)ticks_to_millisecs(diff_ticks(r.t0, gettime())),
                 (unsigned)(s->command_bytes >> 10), (unsigned)s->memory_records, (unsigned)(s->memory_bytes >> 10),
                 (unsigned)s->memory_again, (unsigned)s->memory_same, (unsigned)s->copy_skipped,
                 (unsigned)s->unreadable, (unsigned)s->too_large, (unsigned)s->tluts, (unsigned)s->tluts_kept,
                 (unsigned)r.rec->parser.lists,
                 (unsigned)r.rec->parser.lists_unread, (unsigned)r.rec->parser.xf_indexed_unread,
                 wl_result_name(res));
        if (res != WL_OK) {
            finish("the file could not be written whole");
            break;
        }
        r.waited = 0;
        r.state = REC_PICTURE;
    }
    // fall through
    case REC_PICTURE:
        if (wl_gx_frame_retired(r.frame)) {
            picture();
            r.written++;
            finish("written (xbox/tools/gxfifo_play)");
        } else if (++r.waited > PICTURE_FRAMES) {
            finish("the frame never retired: written without the console's picture");
        }
        break;
    default: break;
    }
}

// ---- the switch gxstatefull (gx_statefull.h) -----------------------------------------------------------------------

bool wl_gx_wii_statefull_on;

static struct {
    bool listed, stopped;
    uint32_t frames, drain_late; // frames sent; flushes whose burst the PI's write pointer did not show in time
    WlGxStatefullStats last;
} sf;

#define SF_DRAIN_US 1000u // a flush's burst waited for at most this long

// The write-gather pipe flushed and its burst seen in the ring: GX_Flush stores 32 bytes of NOPs behind the k < 32
// bytes the pipe held, so one more 32-byte burst (the commands' tail and NOPs) goes out and k NOPs stay; the PI's
// write pointer is waited for until it has moved 32 bytes past where it was and then held still for SF_STILL_US
// (bursts sent before the flush may still be landing when it is first read). Without the wait a register written in
// that tail would be sent again at its older value after its newer one.
#define SF_STILL_US 4u
static void sf_drain(void) {
    uint32_t wp0 = PI_REG(PI_WRITE) & 0x03FFFFE0u, wp, ahead, last = 0xFFFFFFFFu;
    uint64_t t0 = gettime(), still = 0;

    GX_Flush();
    for (;;) {
        wp = PI_REG(PI_WRITE) & 0x03FFFFE0u;
        ahead = wp >= wp0 ? wp - wp0 : (r.end - wp0) + (wp - r.base);
        if (wp != last) {
            last = wp;
            still = gettime();
        } else if (ahead >= 32u && ticks_to_microsecs(diff_ticks(still, gettime())) >= SF_STILL_US) {
            return;
        }
        if (ticks_to_microsecs(diff_ticks(t0, gettime())) > SF_DRAIN_US) {
            if (sf.drain_late++ == 0u) {
                WL_LOG_W(TAG, "gxstatefull: frame %u: the flush's burst not in the ring after %u us (write pointer "
                              "0x%08x, was 0x%08x): sent from the shadow as read",
                         (unsigned)sf.frames, SF_DRAIN_US, (unsigned)wp, (unsigned)wp0);
            }
            return;
        }
    }
}

// (xi W5-1's dry check) the register file as the commands sent so far set it: the flush's burst waited for, the ring read
const WlGxRegs *wl_gx_wii_record_regs(void) {
    if (!r.started || r.failed) {
        return NULL;
    }
    sf_drain();
    pump(1u);
    return r.failed ? NULL : &r.rec->regs;
}

void wl_gx_statefull_set(bool on) {
    if (on) {
        wl_gx_record_arm(); // (the shadow from GX_Init's first command: wl_gx_wii_record_start)
    }
    wl_gx_wii_statefull_on = on;
}

bool wl_gx_statefull_on(void) {
    return wl_gx_wii_statefull_on;
}

uint32_t wl_gx_statefull_frames(void) {
    return sf.frames;
}

// a command's bytes into the write-gather pipe, one store each (GX_LOAD_BP_REG's and kin's bytes, in order)
static void sf_bytes(void *user, const uint8_t *b, uint32_t n) {
    (void)user;
    for (uint32_t i = 0; i < n; i++) {
        wgPipe->U8 = b[i];
    }
}

// the never-written list, in lines a log line holds (cut at a space)
static void sf_list(void) {
    static char text[2048];
    size_t len = wl_gx_statefull_unwritten_text(&r.rec->regs, text, sizeof text), at = 0, part = 0;

    WL_LOG_W(TAG, "gxstatefull: the state registers no command has written since GX_Init (left to the boot; "
                  "\"(default)\": sent at GX.pdf's default each frame)%s:",
             len >= sizeof text ? " (cut)" : "");
    len = len < sizeof text ? len : sizeof text - 1u;
    while (at < len) {
        size_t n = len - at;

        if (n > 400u) {
            n = 400u;
            while (n > 0u && text[at + n] != ' ') {
                n--;
            }
            n = n == 0u ? 400u : n;
        }
        WL_LOG_W(TAG, "gxstatefull: unwritten %u: %.*s", (unsigned)++part, (int)n, text + at);
        at += n;
    }
}

void wl_gx_wii_statefull_frame(void) {
    static const WlGxStatefullSink sink = {NULL, sf_bytes};

    if (!r.started || r.failed) {
        if (!sf.stopped) {
            sf.stopped = true;
            WL_LOG_E(TAG, "gxstatefull: %s: nothing sent from frame %u on",
                     !r.started ? "the shadow never started (no memory, or another FIFO)" : "the shadow lost the FIFO",
                     (unsigned)sf.frames);
        }
        return;
    }
    sf_drain(); // (the write-gather pipe's last bytes into the ring, so the shadow has every command sent before)
    pump(1u);
    if (r.failed) {
        return; // (logged by the next frame's call)
    }
    if (!sf.listed) {
        sf.listed = true;
        sf_list();
    }
    wl_gx_statefull_build(&r.rec->regs, &sink, &sf.last);
    sf.frames++;
    if (sf.frames == 1u || sf.frames % WL_GX_STATEFULL_REPORT == 0u) {
        WL_LOG_I(TAG, "gxstatefull: frame %u: %u bytes sent: %u BP, %u CP, %u XF words from the shadow, %u BP at the "
                      "default; never written and left: %u BP, %u CP, %u XF; %u flushes not seen in time",
                 (unsigned)sf.frames, (unsigned)sf.last.bytes, (unsigned)sf.last.bp, (unsigned)sf.last.cp,
                 (unsigned)sf.last.xf, (unsigned)sf.last.bp_default, (unsigned)sf.last.bp_left,
                 (unsigned)sf.last.cp_left, (unsigned)sf.last.xf_left, (unsigned)sf.drain_late);
    }
}
