// SPDX-License-Identifier: MIT
// The GPU hang report (platform.h, wl_gx_hang_where). A periodic alarm (the decrementer's
// interrupt, once a second) reads the command processor's FIFO read pointer: when it has not
// moved for HANG_SECONDS while the GPU has work (commands in the FIFO, or a draw-sync token not
// reached), the alarm takes a snapshot of the command processor's and the processor interface's
// FIFO registers, the bytes at the read pointer and the ring of the last GX events, and wakes the
// report thread, which sleeps on its queue until then. The thread logs the snapshot, syncs the log
// to the SD card, and leaves to the loader LEAVE_SECONDS later. Until it fires it costs one
// interrupt a second and a few stores an event: no thread polls.
//
// The events that put commands in the FIFO (primitives, quads, copies, flushes, tokens, frames' ends)
// keep the FIFO's write pointer as they began, so the report finds the event the GPU stopped after:
// with a full FIFO the commands it stopped in are a megabyte behind the newest, which the ring's
// last events do not reach. It logs the events around it and the layout and textures it drew with.
//
// The interrupt is the only place that sees a hang whose GX thread is suspended for good (libogc
// suspends it at the FIFO's high-water mark, and a hung GPU never lowers it): nothing else runs
// then to notice.
//
// Which unit is stuck: the CP's read pointer is its FETCH pointer, and the CP prefetches about 4 KB,
// so the command the GPU stopped in lies up to 4 KB before it. The snapshot keeps every GP register
// the processor can read (the CP's, the PE's, the PI's) and up to 16 KB of the FIFO behind the read
// pointer (the writer stops 16 KB behind it, at libogc's high-water mark, so those bytes are still
// the ones the GPU read), and the report decodes the 4 KB and 256 bytes before the read pointer as
// GX reads them (gx_fifo_decode.h: from the last event before them whose write pointer is known,
// the primitives' vertex sizes from their events), marking the command at read - 4096 and the
// rules the bytes break. It reads the registers again to tell the units whose counters still move,
// then tries what the SDK does to a hung GPU, one step at a time (a second flush, the PE's
// interrupts acknowledged, the CP's cleared, a token, GX_AbortFrame), and says after which the GPU
// read on, if any. The other registers and the steps only with the switch gxhangtry (WlGxBisect.hang_try):
// card 23's console froze in a hang before the report's first line reached the card.
#include <gccore.h>
#include <ogc/gx.h>
#include <ogc/lwp.h>
#include <ogc/lwp_watchdog.h>
#include <ogc/system.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "wl/base/base.h"
#include "wl/platform/gx_direct.h"
#include "wl/platform/gx_fifo_decode.h"
#include "wl/platform/platform.h"
#include "wl/platform/wii/gx_wii_internal.h"

#define TAG "GXHANG"
#define HANG_SECONDS 10u
#define LEAVE_SECONDS 20u
// (the ring reaches back a full FIFO: a megabyte of commands, at worst about 64 bytes an event
// (a texture's or an array's registers); a30's bench averaged 650, the game's frames less)
#define RING 16384u
#define LAST 16u
#define AROUND_BEFORE 24u
#define AROUND_AFTER 6u
#define PEEK_BYTES 64u
#define WHERE_SLOTS 4u
#define STACK_BYTES 16384u
// the FIFO kept behind the read pointer (libogc's high-water mark leaves the writer 16 KB behind it),
// the window decoded (the CP's ~4 KB prefetch and 256 bytes more), and after the read pointer
#define COPY_BEFORE 16320u
#define WINDOW_BEFORE 4352u
#define PREFETCH 4096u
#define COPY_AFTER 64u
#define DECODE_LINES 160u
#define DECODE_SHOWN 32u
#define LINE_CHARS 100u
#define WINDOW_EVENTS 384u
#define EXPERIMENT_MS 250u

// the command processor's registers (16 bits each; a 32-bit value low half first) and the
// processor interface's FIFO registers
#define CP_REG(off) (*(volatile uint16_t *)(0xCC000000u + (off)))
#define CP_REG32(off) ((uint32_t)CP_REG((off) + 2u) << 16 | CP_REG(off))
#define PI_REG(off) (*(volatile uint32_t *)(0xCC003000u + (off)))
#define CP_STATUS 0x00u
#define CP_CONTROL 0x02u
#define CP_BASE 0x20u
#define CP_END 0x24u
#define CP_HIGH 0x28u
#define CP_LOW 0x2Cu
#define CP_DISTANCE 0x30u
#define CP_WRITE 0x34u
#define CP_READ 0x38u
#define CP_BREAK 0x3Cu
#define PI_BASE 0x0Cu
#define PI_END 0x10u
#define PI_WRITE 0x14u
#define PI_CAUSE 0x00u
#define PI_MASK 0x04u
// the pixel engine's registers (16 bits each)
#define PE_REG(off) (*(volatile uint16_t *)(0xCC001000u + (off)))
#define PE_ISR 0x0Au
#define CP_CLEAR 0x04u

// Every GP register the processor reads (PI_FIFO_RESET, 0xCC003018, is written only): the CP's
// status, control, clear, memory request selection (0x06), token, bounding box, FIFO; its counters
// (0x40-0x4E the four GP metric slots, 0x50-0x5A the vertex cache's checks, misses and stalls,
// 0x60/0x64 clocks a vertex in and out); the PE's Z, alpha, destination alpha, alpha mode and read,
// interrupt status (bit 0 token interrupt on, 1 finish on, 2 token pending, 3 finish pending), token,
// bounding box and counters (0x18-0x2E: Z compares in and out, early and late, blend input, copy
// clocks); the PI's interrupt cause and mask and FIFO.
typedef struct {
    uint16_t cp_status, cp_control, cp_clear, cp_req, cp_token, cp_bbox[4];
    uint32_t cp_count[7], cp_vtx_in;
    uint16_t cp_vtx_out;
    uint32_t cp_read, cp_distance;
    uint16_t pe_z, pe_alpha, pe_dst_alpha, pe_alpha_mode, pe_alpha_read, pe_isr, pe_token, pe_bbox[4];
    uint32_t pe_count[6];
    uint32_t pi_cause, pi_mask, pi_write;
    uint16_t gx_token; // (GX_GetDrawSync: the PE's token as libogc reads it)
} Regs;

// one 32-bit counter of two halves, read again if the high half moved
static uint32_t half_pair(volatile uint16_t *lo) {
    uint16_t hi = lo[1], low = lo[0], hi2 = lo[1];

    return hi == hi2 ? (uint32_t)hi << 16 | low : (uint32_t)hi2 << 16 | lo[0];
}

static void regs_read(Regs *r) {
    uint32_t i;

    r->cp_status = CP_REG(CP_STATUS);
    r->cp_control = CP_REG(CP_CONTROL);
    r->cp_clear = CP_REG(CP_CLEAR);
    r->cp_req = CP_REG(0x06u);
    r->cp_token = CP_REG(0x0Eu);
    for (i = 0; i < 4u; i++) {
        r->cp_bbox[i] = CP_REG(0x10u + 2u * i);
        r->pe_bbox[i] = PE_REG(0x10u + 2u * i);
    }
    for (i = 0; i < 7u; i++) {
        r->cp_count[i] = half_pair(&CP_REG(0x40u + 4u * i));
    }
    r->cp_vtx_in = half_pair(&CP_REG(0x60u));
    r->cp_vtx_out = CP_REG(0x64u);
    r->cp_read = CP_REG32(CP_READ);
    r->cp_distance = CP_REG32(CP_DISTANCE);
    r->pe_z = PE_REG(0x00u);
    r->pe_alpha = PE_REG(0x02u);
    r->pe_dst_alpha = PE_REG(0x04u);
    r->pe_alpha_mode = PE_REG(0x06u);
    r->pe_alpha_read = PE_REG(0x08u);
    r->pe_isr = PE_REG(PE_ISR);
    r->pe_token = PE_REG(0x0Eu);
    for (i = 0; i < 6u; i++) {
        r->pe_count[i] = half_pair(&PE_REG(0x18u + 4u * i));
    }
    r->pi_cause = PI_REG(PI_CAUSE);
    r->pi_mask = PI_REG(PI_MASK);
    r->pi_write = PI_REG(PI_WRITE);
    r->gx_token = GX_GetDrawSync();
}

typedef struct {
    uint32_t a, b;
    // the kind (the top byte) and the PI's FIFO write pointer as the event began (its address, which
    // the gather pipe moves by 32 bytes, in 32-byte units; 0: an event that sends no commands): 12
    // bytes an event, the ring 192 KB
    uint32_t kind_write;
} Event;
#define EVENT_KIND(e) ((uint8_t)((e)->kind_write >> 24))
#define EVENT_WRITE(e) (((e)->kind_write & 0x00FFFFFFu) << 5)

typedef struct {
    uint32_t pos, a, b;
    uint8_t kind;
} WinEvent;

static struct {
    bool up;
    syswd_t alarm;
    lwpq_t queue;
    lwp_t thread;
    // the alarm's watch: the read pointer last seen, and for how many seconds it has not moved
    // while the GPU had work
    uint32_t last_read, stuck;
    volatile bool fired;
    // the events, the newest at head - 1
    Event ring[RING];
    uint32_t head;
    // what the program says it is at
    const char *where_name[WHERE_SLOTS];
    uint32_t where_value[WHERE_SLOTS];
    // the snapshot the alarm takes
    struct {
        uint16_t status, control, sync;
        uint32_t base, end, high, low, distance, write, read, brk;
        uint32_t pi_base, pi_end, pi_write;
        uint32_t token, frames;
        bool in_frame;
        uint8_t before[PEEK_BYTES], at[PEEK_BYTES];
        bool peeked;
        uint32_t where_value[WHERE_SLOTS];
        Regs regs;
        bool regs_read; // (the switch gxhangtry: regs read, and the recovery steps tried)
        uint64_t when;
        // the FIFO from read - fifo_before to read + COPY_AFTER (fifo_bytes in all; the ring's wrap undone)
        uint8_t fifo[COPY_BEFORE + COPY_AFTER] __attribute__((aligned(4)));
        uint32_t fifo_before, fifo_bytes;
    } snap;
    // the report's: the window's lines, the stamped events in it (oldest first: the copy's offset at
    // which each began, its kind, its first number)
    char line[DECODE_LINES][LINE_CHARS];
    WinEvent win_event[WINDOW_EVENTS];
    uint32_t win_events;
    uint8_t stack[STACK_BYTES] __attribute__((aligned(32)));
} h;

void wl_gx_wii_hang_event(char kind, uint32_t a, uint32_t b) {
    Event *e;

    if (h.fired) {
        return; // (the ring is the report's now)
    }
    e = &h.ring[h.head % RING];

    e->a = a;
    e->b = b;
    e->kind_write = (uint32_t)(uint8_t)kind << 24 |
                    (kind == 'P' || kind == 'D' || kind == 'Q' || kind == 'C' || kind == 'X' || kind == 'S' ||
                             kind == 'E'
                         ? (PI_REG(PI_WRITE) & 0x03FFFFFFu) >> 5
                         : 0u);
    h.head++;
}

void wl_gx_hang_where(unsigned slot, const char *name, uint32_t value) {
    if (slot < WHERE_SLOTS) {
        h.where_name[slot] = name;
        h.where_value[slot] = value;
    }
}

// uncached bytes of the FIFO at a physical address (none outside MEM1 and MEM2)
static bool peek(uint32_t phys, uint8_t *out) {
    uint32_t i;

    if (!(phys + PEEK_BYTES <= 0x01800000u || (phys >= 0x10000000u && phys + PEEK_BYTES <= 0x14000000u))) {
        return false;
    }
    for (i = 0; i < PEEK_BYTES; i++) {
        out[i] = *(volatile uint8_t *)(0xC0000000u | (phys + i));
    }
    return true;
}

// the FIFO's ring as the CP reads it: base to end and the 32 bytes at end (fifo-readback's reading)
static void ring_of(uint32_t *base, uint32_t *size) {
    *base = h.snap.base & 0x03FFFFE0u;
    *size = (h.snap.end & 0x03FFFFE0u) + 32u - *base;
}

// the bytes behind the read pointer the writer has not reached again (the ring less the backlog), up
// to COPY_BEFORE, and COPY_AFTER at it, read uncached a word at a time (the gather pipe wrote them:
// no line of them is in the cache)
static void copy_fifo(void) {
    uint32_t base, size, behind, i, from;

    h.snap.fifo_bytes = 0;
    ring_of(&base, &size);
    if (size < 2u * COPY_BEFORE || size > 0x01000000u || h.snap.read < base || h.snap.read >= base + size ||
        (h.snap.read & 3u) != 0) {
        return;
    }
    behind = size > h.snap.distance + 64u ? size - h.snap.distance - 64u : 0u;
    behind = (behind < COPY_BEFORE ? behind : COPY_BEFORE) & ~3u;
    from = h.snap.read - base + size - behind;
    for (i = 0; i < behind + COPY_AFTER; i += 4u) {
        uint32_t phys = base + (from + i) % size, w;

        if (!(phys + 4u <= 0x01800000u || (phys >= 0x10000000u && phys + 4u <= 0x14000000u))) {
            return;
        }
        w = *(volatile uint32_t *)(0xC0000000u | phys);
        h.snap.fifo[i] = (uint8_t)(w >> 24);
        h.snap.fifo[i + 1u] = (uint8_t)(w >> 16);
        h.snap.fifo[i + 2u] = (uint8_t)(w >> 8);
        h.snap.fifo[i + 3u] = (uint8_t)w;
    }
    h.snap.fifo_before = behind;
    h.snap.fifo_bytes = behind + COPY_AFTER;
}

static void snapshot(void) {
    uint32_t start;

    h.snap.status = CP_REG(CP_STATUS);
    h.snap.control = CP_REG(CP_CONTROL);
    h.snap.sync = GX_GetDrawSync();
    h.snap.base = CP_REG32(CP_BASE);
    h.snap.end = CP_REG32(CP_END);
    h.snap.high = CP_REG32(CP_HIGH);
    h.snap.low = CP_REG32(CP_LOW);
    h.snap.distance = CP_REG32(CP_DISTANCE);
    h.snap.write = CP_REG32(CP_WRITE);
    h.snap.read = CP_REG32(CP_READ);
    h.snap.brk = CP_REG32(CP_BREAK);
    h.snap.pi_base = PI_REG(PI_BASE);
    h.snap.pi_end = PI_REG(PI_END);
    h.snap.pi_write = PI_REG(PI_WRITE);
    wl_gx_wii_hang_state(&h.snap.token, &h.snap.frames, &h.snap.in_frame);
    // (the bytes before the read pointer are the commands the GPU took last, those at it the next)
    start = h.snap.read >= h.snap.base + PEEK_BYTES ? h.snap.read - PEEK_BYTES : h.snap.base;
    h.snap.peeked = peek(start, h.snap.before) && peek(h.snap.read & ~31u, h.snap.at);
    memcpy(h.snap.where_value, h.where_value, sizeof h.where_value);
    // (the GP's other registers only with the switch gxhangtry: card 23's console froze before the report's first
    // line reached the card, in these reads or after them, where card 21's without them logged every hang)
    h.snap.regs_read = wl_gx_bisect()->hang_try;
    if (h.snap.regs_read) {
        regs_read(&h.snap.regs);
    }
    h.snap.when = gettime();
    copy_fifo();
}

static void tick(syswd_t alarm, void *user) {
    uint32_t read, token, frames;
    bool in_frame, work;

    (void)alarm;
    (void)user;
    if (h.fired) {
        return;
    }
    read = CP_REG32(CP_READ);
    wl_gx_wii_hang_state(&token, &frames, &in_frame);
    work = CP_REG32(CP_DISTANCE) != 0u || (token != 0u && (uint16_t)(GX_GetDrawSync() - (uint16_t)token) >= 0x8000u);
    h.stuck = read == h.last_read && work ? h.stuck + 1u : 0u;
    h.last_read = read;
    if (h.stuck >= HANG_SECONDS) {
        h.fired = true;
        snapshot();
        LWP_ThreadSignal(h.queue);
    }
}

static const char *event_name(uint8_t kind) {
    switch (kind) {
    case 'F': return "frame begun (frame)";
    case 'E': return "frame ended (frame, token)";
    case 'S': return "token sent (token)";
    case 'L': return "vertex layout (indexed | colours << 16 | lit << 20 | projected << 24, texcoords | generated << 8 | s << 16)";
    case 'A': return "array (address, attribute << 8 | stride)";
    case 'T': return "texture (address, map << 28 | format << 22 | width << 11 | height)";
    case 'U': return "TLUT loaded (address, slot << 16 | entries)";
    case 'P': return "primitive (vertex bytes << 24 | primitive << 16 | vertices, draws so far)";
    case 'X': return "transform unit flush strip";
    case 'D': return "display list called (address, bytes: gx_direct.h dlist)";
    case 'C': return "EFB copy (address, width << 16 | height)";
    case 'Q': return "quad of the targets (kind, width << 16 | height)";
    default: return "?";
    }
}

static void hex_line(const char *what, uint32_t phys, const uint8_t *bytes) {
    char text[PEEK_BYTES * 3 / 2 + 8];
    uint32_t i, n = 0;

    for (i = 0; i < PEEK_BYTES / 2u; i++) {
        n += (uint32_t)snprintf(text + n, sizeof text - n, "%02x%s", bytes[i], (i & 3u) == 3u ? " " : "");
    }
    WL_LOG_E(TAG, "%s %08x: %s", what, (unsigned)phys, text);
    n = 0;
    for (i = PEEK_BYTES / 2u; i < PEEK_BYTES; i++) {
        n += (uint32_t)snprintf(text + n, sizeof text - n, "%02x%s", bytes[i], (i & 3u) == 3u ? " " : "");
    }
    WL_LOG_E(TAG, "%s %08x: %s", what, (unsigned)(phys + PEEK_BYTES / 2u), text);
}

static void log_event(uint32_t i, const char *mark) {
    const Event *e = &h.ring[i % RING];

    WL_LOG_E(TAG, "%s%c %08x %08x @%08x  %s", mark, EVENT_KIND(e), (unsigned)e->a, (unsigned)e->b,
             (unsigned)EVENT_WRITE(e), event_name(EVENT_KIND(e)));
}

// the event the GPU stopped after: walking back from the newest, the commands each event's write
// pointer leaves behind it add up to the FIFO's backlog (write pointer to read pointer) at the
// last event that began before the read pointer
static void stopped_after(void) {
    uint32_t size = (h.snap.pi_end & 0x03FFFFFFu) - (h.snap.pi_base & 0x03FFFFFFu);
    uint32_t write = h.snap.pi_write & 0x03FFFFFFu;
    uint32_t backlog, behind = 0, prev = write, oldest, i, n, stuck = 0;
    bool found = false;

    if (size == 0 || h.head == 0) {
        return;
    }
    backlog = (write + size - h.snap.read) % size;
    oldest = h.head > RING ? h.head - RING : 0;
    for (i = h.head; i != oldest; i--) {
        const Event *e = &h.ring[(i - 1u) % RING];

        if (EVENT_WRITE(e) == 0) {
            continue;
        }
        behind += (prev + size - EVENT_WRITE(e)) % size;
        prev = EVENT_WRITE(e);
        if (behind >= backlog) {
            stuck = i - 1u;
            found = true;
            break;
        }
    }
    if (!found) {
        uint32_t kept = h.head - oldest;

        WL_LOG_E(TAG, "the GPU stopped %u bytes behind the writer, before the oldest of the %u events kept (%u bytes "
                      "behind)", (unsigned)backlog, (unsigned)kept, (unsigned)behind);
        if (h.head <= RING) {
            WL_LOG_E(TAG, "  why: the ring holds every event since GX began: the GPU stopped in commands sent before "
                          "the first event (wl_gx_init's own)");
        } else if (behind == 0) {
            WL_LOG_E(TAG, "  why: none of the %u events kept sent commands", (unsigned)kept);
        } else {
            WL_LOG_E(TAG, "  why: %u events of %u bytes on average reach %u bytes back; %u bytes need about %u events "
                          "(RING in gx_hang_wii.c is %u)",
                     (unsigned)kept, (unsigned)(behind / kept), (unsigned)behind, (unsigned)backlog,
                     (unsigned)(backlog / (behind / kept != 0 ? behind / kept : 1u) + 1u), (unsigned)RING);
        }
        return;
    }
    WL_LOG_E(TAG, "the GPU stopped %u bytes behind the writer: in the commands after event %u, %u bytes into them",
             (unsigned)backlog, (unsigned)(h.head - 1u - stuck), (unsigned)(behind - backlog));
    // (what it drew with: the layout and each map's texture last sent before it)
    for (i = stuck + 1u; i != oldest; i--) {
        if (EVENT_KIND(&h.ring[(i - 1u) % RING]) == 'L') {
            log_event(i - 1u, "  its layout: ");
            break;
        }
    }
    for (n = 0; n < 8u; n++) {
        for (i = stuck + 1u; i != oldest; i--) {
            const Event *e = &h.ring[(i - 1u) % RING];

            if (EVENT_KIND(e) == 'T' && (e->b >> 28) == n) {
                log_event(i - 1u, "  its map: ");
                break;
            }
        }
    }
    WL_LOG_E(TAG, "the events around it (the newest event is 0, it is %u):", (unsigned)(h.head - 1u - stuck));
    for (i = stuck >= oldest + AROUND_BEFORE ? stuck - AROUND_BEFORE : oldest;
         i != h.head && i <= stuck + AROUND_AFTER; i++) {
        log_event(i, i == stuck ? "> " : "  ");
    }
}


// ---- the registers at the hang, and again --------------------------------------------------------------------------

static void regs_log(const Regs *r) {
    WL_LOG_E(TAG, "CP status %04x control %04x clear %04x request-select %04x token %04x bbox %u %u %u %u",
             r->cp_status, r->cp_control, r->cp_clear, r->cp_req, r->cp_token, r->cp_bbox[0], r->cp_bbox[1],
             r->cp_bbox[2], r->cp_bbox[3]);
    WL_LOG_E(TAG, "CP counters %08x %08x %08x %08x vcache %08x %08x %08x clocks a vertex in %08x out %04x (hwcount "
                  "group %s)",
             (unsigned)r->cp_count[0], (unsigned)r->cp_count[1], (unsigned)r->cp_count[2], (unsigned)r->cp_count[3],
             (unsigned)r->cp_count[4], (unsigned)r->cp_count[5], (unsigned)r->cp_count[6], (unsigned)r->cp_vtx_in,
             r->cp_vtx_out, wl_gx_wii_gp_group());
    WL_LOG_E(TAG, "PE z %04x alpha %04x dst-alpha %04x alpha-mode %04x alpha-read %04x isr %04x (token int %u finish "
                  "int %u token pending %u finish pending %u) token %04x (GX's %04x) bbox %u %u %u %u",
             r->pe_z, r->pe_alpha, r->pe_dst_alpha, r->pe_alpha_mode, r->pe_alpha_read, r->pe_isr, r->pe_isr & 1u,
             (r->pe_isr >> 1) & 1u, (r->pe_isr >> 2) & 1u, (r->pe_isr >> 3) & 1u, r->pe_token, r->gx_token,
             r->pe_bbox[0], r->pe_bbox[1], r->pe_bbox[2], r->pe_bbox[3]);
    WL_LOG_E(TAG, "PE counters z-in-early %08x z-out-early %08x z-in %08x z-out %08x blend-in %08x copy-clocks %08x",
             (unsigned)r->pe_count[0], (unsigned)r->pe_count[1], (unsigned)r->pe_count[2], (unsigned)r->pe_count[3],
             (unsigned)r->pe_count[4], (unsigned)r->pe_count[5]);
    WL_LOG_E(TAG, "PI cause %08x (gp-error %u pe-token %u pe-finish %u cp %u) mask %08x write %08x",
             (unsigned)r->pi_cause, (unsigned)(r->pi_cause & 1u), (unsigned)((r->pi_cause >> 9) & 1u),
             (unsigned)((r->pi_cause >> 10) & 1u), (unsigned)((r->pi_cause >> 11) & 1u), (unsigned)r->pi_mask,
             (unsigned)r->pi_write);
}

// what moved between two readings: a unit whose counters move still works
static void regs_moved(const char *what, const Regs *a, const Regs *b, uint32_t ms) {
    WL_LOG_E(TAG, "%s (%u ms): read +%u distance %08x->%08x status %04x CP counters +%u +%u +%u +%u vcache +%u +%u +%u "
                  "vertex +%u; PE counters +%u +%u +%u +%u +%u +%u isr %04x token %04x->%04x",
             what, (unsigned)ms, (unsigned)(b->cp_read - a->cp_read), (unsigned)a->cp_distance,
             (unsigned)b->cp_distance, b->cp_status, (unsigned)(b->cp_count[0] - a->cp_count[0]),
             (unsigned)(b->cp_count[1] - a->cp_count[1]), (unsigned)(b->cp_count[2] - a->cp_count[2]),
             (unsigned)(b->cp_count[3] - a->cp_count[3]), (unsigned)(b->cp_count[4] - a->cp_count[4]),
             (unsigned)(b->cp_count[5] - a->cp_count[5]), (unsigned)(b->cp_count[6] - a->cp_count[6]),
             (unsigned)(b->cp_vtx_in - a->cp_vtx_in), (unsigned)(b->pe_count[0] - a->pe_count[0]),
             (unsigned)(b->pe_count[1] - a->pe_count[1]), (unsigned)(b->pe_count[2] - a->pe_count[2]),
             (unsigned)(b->pe_count[3] - a->pe_count[3]), (unsigned)(b->pe_count[4] - a->pe_count[4]),
             (unsigned)(b->pe_count[5] - a->pe_count[5]), b->pe_isr, a->gx_token, b->gx_token);
}

// ---- the FIFO before the read pointer, as GX reads it --------------------------------------------------------------

// the events whose commands began in the copy (their write pointers behind the read pointer, this lap's), oldest
// first
static void window_events(void) {
    uint32_t base, size, oldest, i, n = 0, last = 0;
    bool inside = false;

    h.win_events = 0;
    if (h.snap.fifo_bytes == 0 || h.head == 0) {
        return;
    }
    ring_of(&base, &size);
    oldest = h.head > RING ? h.head - RING : 0;
    for (i = h.head; i != oldest && n < WINDOW_EVENTS; i--) {
        const Event *e = &h.ring[(i - 1u) % RING];
        uint32_t w = EVENT_WRITE(e), back;

        if (w < base || w >= base + size) {
            continue;
        }
        back = (h.snap.read + size - w) % size;
        if (back > h.snap.fifo_before) {
            if (inside) {
                break; // (older ones lie further back)
            }
            continue; // (newer ones: after the read pointer, not read yet)
        }
        if (inside && back < last) {
            break; // (a lap before)
        }
        inside = true;
        last = back;
        h.win_event[n].pos = h.snap.fifo_before - back;
        h.win_event[n].kind = EVENT_KIND(e);
        h.win_event[n].a = e->a;
        h.win_event[n].b = e->b;
        n++;
    }
    for (i = 0; i < n / 2u; i++) {
        WinEvent t = h.win_event[i];

        h.win_event[i] = h.win_event[n - 1u - i];
        h.win_event[n - 1u - i] = t;
    }
    h.win_events = n;
}

// a primitive's vertex bytes when the decode has not seen its state: its primitive event's (the direct layer's
// format 7, gx_direct_wii.c's DIRECT_FORMAT; the event is noted before its commands: a token, the transform unit's
// flush strip and GX_Begin's state, never EVENT_REACH bytes, so that a reading out of step that takes an index for
// a primitive far from any is stopped)
#define EVENT_REACH 4096u
static uint32_t event_vertex_bytes(void *user, uint32_t at, unsigned format) {
    uint32_t i, bytes = 0, pos = 0;

    (void)user;
    if (format != 7u) {
        return 0;
    }
    for (i = 0; i < h.win_events && h.win_event[i].pos <= at; i++) {
        if (h.win_event[i].kind == 'P') {
            bytes = h.win_event[i].a >> 24;
            pos = h.win_event[i].pos;
        }
    }
    return at - pos <= EVENT_REACH ? bytes : 0u;
}

static uint32_t phys_of(uint32_t pos) {
    uint32_t base, size;

    ring_of(&base, &size);
    return base + (h.snap.read - base + size - h.snap.fifo_before + pos) % size;
}

// the window's lines as they are made: register loads of one kind four to a line, nops counted, a primitive, a
// marked command or one that breaks a rule a line of its own
static struct {
    char text[LINE_CHARS];
    uint32_t len, items, nops, lines;
    WlGxCmdKind kind;
} dl;

static bool dl_open(void) {
    return dl.len != 0 || dl.nops != 0;
}

static void dl_flush(void) {
    if (!dl_open()) {
        return;
    }
    if (dl.nops != 0 && dl.len < LINE_CHARS) {
        dl.len += (uint32_t)snprintf(dl.text + dl.len, LINE_CHARS - dl.len, " nop x%u", (unsigned)dl.nops);
    }
    if (dl.lines < DECODE_LINES) {
        memcpy(h.line[dl.lines++], dl.text, LINE_CHARS);
    }
    dl.len = dl.items = dl.nops = 0;
    dl.text[0] = '\0';
}

// (the line the next command goes on)
static uint32_t dl_add(const WlGxCmd *c, uint32_t read_pos, const char *mark) {
    char text[80];
    bool alone = c->kind >= WL_GX_CMD_PRIMITIVE || mark != NULL || c->rules != 0;
    uint32_t line;

    if (alone || c->kind != dl.kind || dl.items >= 4u) {
        dl_flush();
    }
    line = dl.lines;
    if (!dl_open()) {
        dl.len = (uint32_t)snprintf(dl.text, LINE_CHARS, "%+6d %08x", (int)c->at - (int)read_pos,
                                    (unsigned)phys_of(c->at));
        dl.kind = c->kind;
    }
    if (c->kind == WL_GX_CMD_NOP && mark == NULL) {
        dl.nops++;
        return line;
    }
    wl_gx_fifo_cmd_text(c, text, sizeof text);
    if (dl.len < LINE_CHARS) {
        dl.len += (uint32_t)snprintf(dl.text + dl.len, LINE_CHARS - dl.len, " %s%s", dl.items != 0 ? "| " : "", text);
    }
    dl.items++;
    if (mark != NULL && dl.len < LINE_CHARS) {
        dl.len += (uint32_t)snprintf(dl.text + dl.len, LINE_CHARS - dl.len, " %s", mark);
    }
    if (alone) {
        dl_flush();
    }
    return line;
}

static const char *hex_or_unknown(char *buf, size_t size, bool known, uint32_t v) {
    if (known) {
        snprintf(buf, size, "%08x", (unsigned)v);
    } else {
        snprintf(buf, size, "?");
    }
    return buf;
}

// a primitive's vertex at a position in it
static unsigned vertex_at(const WlGxCmd *c, uint32_t pos) {
    return c->vertex_bytes != 0 && pos >= c->at + 3u ? (unsigned)((pos - c->at - 3u) / c->vertex_bytes) : 0u;
}

static void decode_window(void) {
    static WlGxDecode s;
    WlGxCmd c;
    uint32_t n = h.snap.fifo_bytes, read_pos = h.snap.fifo_before, win, pre, from = 0, reach, at, got, i;
    uint32_t mark_line = UINT32_MAX, read_line = UINT32_MAX, rules = 0, first_rule_at = 0, show_from, shown, tail;
    char how[64], b[7][12];

    if (n == 0) {
        WL_LOG_E(TAG, "the FIFO behind the read pointer was not copied (ring %08x..%08x, distance %08x)",
                 (unsigned)h.snap.base, (unsigned)h.snap.end, (unsigned)h.snap.distance);
        return;
    }
    window_events();
    win = read_pos > WINDOW_BEFORE ? read_pos - WINDOW_BEFORE : 0u;
    pre = read_pos >= PREFETCH ? read_pos - PREFETCH : UINT32_MAX;
    // (from the oldest event whose decode reaches past the window's start: the state sent before the window
    // learnt too; else the copy's start)
    wl_gx_fifo_decode_init(&s);
    s.vertex_bytes = event_vertex_bytes;
    reach = 0;
    at = 0;
    for (i = 0; reach <= win && i < h.win_events; i++) {
        from = h.win_event[i].pos;
        at = wl_gx_fifo_decode_sync(&s, h.snap.fifo, n, from, &reach);
        snprintf(how, sizeof how, "event %c %08x%s", h.win_event[i].kind, (unsigned)h.win_event[i].a,
                 from > win ? ", in the window" : "");
    }
    if (reach <= win) {
        from = 0;
        at = wl_gx_fifo_decode_sync(&s, h.snap.fifo, n, 0, &reach);
        snprintf(how, sizeof how, "the copy's start, no event's decode reaching the window");
    }
    WL_LOG_E(TAG, "the FIFO as GX reads it (%u bytes kept behind the read pointer, %u events in them), decoded from "
                  "read %+d (%s, +%u) to read %+d; <<PREFETCH marks read - %u (the GPU's stop if the CP prefetched "
                  "a full buffer), <<READ the read pointer:",
             (unsigned)read_pos, (unsigned)h.win_events, (int)at - (int)read_pos, how, (unsigned)(at - from),
             (int)reach - (int)read_pos, (unsigned)PREFETCH);
    memset(&dl, 0, sizeof dl);
    for (;;) {
        char mark[64];
        uint32_t end, len = 0;
        bool has_pre, has_read;

        got = wl_gx_fifo_decode_one(&s, h.snap.fifo, n, at, &c);
        end = c.at + (c.bytes != 0 ? c.bytes : 1u);
        has_pre = pre != UINT32_MAX && c.at <= pre && pre < end;
        has_read = c.at <= read_pos && read_pos < end;
        mark[0] = '\0';
        if (has_pre) {
            len += (uint32_t)snprintf(mark, sizeof mark, "<<PREFETCH");
            if (c.vertex_bytes != 0) {
                len += (uint32_t)snprintf(mark + len, sizeof mark - len, " at vertex %u", vertex_at(&c, pre));
            }
        }
        if (has_read && len < sizeof mark) {
            len += (uint32_t)snprintf(mark + len, sizeof mark - len, "%s<<READ", len != 0 ? " " : "");
            if (c.vertex_bytes != 0 && len < sizeof mark) {
                len += (uint32_t)snprintf(mark + len, sizeof mark - len, " at vertex %u", vertex_at(&c, read_pos));
            }
        }
        if (end > win || got == 0) {
            uint32_t line;

            if (c.rules != 0 && rules == 0) {
                first_rule_at = c.at;
            }
            rules |= c.rules;
            line = dl_add(&c, read_pos, mark[0] != '\0' ? mark : NULL);
            if (has_pre) {
                mark_line = line;
            }
            if (has_read) {
                read_line = line;
            }
        }
        if (got == 0 || at + got >= n) {
            break;
        }
        at += got;
    }
    dl_flush();
    // (the lines from a few before the prefetch mark, then those up to the read pointer)
    show_from = mark_line != UINT32_MAX && mark_line > 8u ? mark_line - 8u : 0u;
    shown = 0;
    for (i = show_from; i < dl.lines && shown < DECODE_SHOWN - 8u; i++, shown++) {
        WL_LOG_E(TAG, "  %s", h.line[i]);
    }
    tail = read_line != UINT32_MAX && read_line + 2u < dl.lines ? read_line + 2u : dl.lines;
    if (i + 8u < tail) {
        WL_LOG_E(TAG, "  ... %u lines", (unsigned)(tail - 8u - i));
        i = tail - 8u;
    }
    for (; i < tail; i++) {
        WL_LOG_E(TAG, "  %s", h.line[i]);
    }
    if (rules == 0) {
        WL_LOG_E(TAG, "rules broken in the window: none of the %u checked", (unsigned)WL_GX_RULES);
    } else {
        char list[128];
        uint32_t len = 0, bit;

        list[0] = '\0';
        for (bit = 0; bit < WL_GX_RULES && len < sizeof list; bit++) {
            if ((rules >> bit) & 1u) {
                len += (uint32_t)snprintf(list + len, sizeof list - len, " %s", wl_gx_fifo_rule_name(bit));
            }
        }
        WL_LOG_E(TAG, "rules broken in the window:%s (the first at read %+d)", list,
                 (int)first_rule_at - (int)read_pos);
    }
    WL_LOG_E(TAG, "the state the bytes showed: VCD %s %s, format 7 %s %s %s (%u bytes a vertex), XF inputs %s "
                  "texgens %d colours %d, matrix index %s",
             hex_or_unknown(b[0], sizeof b[0], s.vcd_known & 1u, s.vcd[0]),
             hex_or_unknown(b[1], sizeof b[1], s.vcd_known & 2u, s.vcd[1]),
             hex_or_unknown(b[2], sizeof b[2], s.vat_known[7] & 1u, s.vat[7][0]),
             hex_or_unknown(b[3], sizeof b[3], s.vat_known[7] & 2u, s.vat[7][1]),
             hex_or_unknown(b[4], sizeof b[4], s.vat_known[7] & 4u, s.vat[7][2]),
             (unsigned)wl_gx_fifo_decode_vertex_bytes(&s, 7), hex_or_unknown(b[5], sizeof b[5], s.xf_in_known, s.xf_in),
             s.xf_texgens_known ? (int)(s.xf_texgens & 15u) : -1, s.xf_colors_known ? (int)(s.xf_colors & 3u) : -1,
             hex_or_unknown(b[6], sizeof b[6], s.cp_matidx_known & 1u, s.cp_matidx[0]));
}

// ---- what the SDK does to a hung GPU, one step at a time -----------------------------------------------------------

static bool tried(const char *what, Regs *last) {
    Regs r;
    bool on;

    wl_platform_thread_sleep_ms(EXPERIMENT_MS);
    regs_read(&r);
    on = r.cp_read != last->cp_read || r.gx_token != last->gx_token;
    WL_LOG_E(TAG, "try %s: read %08x distance %08x CP status %04x (read idle %u commands idle %u) PE isr %04x token "
                  "%04x PI cause %08x CP counter 0 +%u PE z-in +%u%s",
             what, (unsigned)r.cp_read, (unsigned)r.cp_distance, r.cp_status, (r.cp_status >> 2) & 1u,
             (r.cp_status >> 3) & 1u, r.pe_isr, r.gx_token, (unsigned)r.pi_cause,
             (unsigned)(r.cp_count[0] - last->cp_count[0]), (unsigned)(r.pe_count[2] - last->pe_count[2]),
             on ? " => THE GPU READ ON" : "");
    wl_platform_log_flush();
    *last = r;
    return on;
}

// (the run is lost either way: the report leaves to the loader after them)
static void experiments(void) {
    Regs last;

    regs_read(&last);
    if (tried("nothing (a wait)", &last)) {
        return;
    }
    GX_Flush();
    if (tried("a second GX_Flush", &last)) {
        return;
    }
    PE_REG(PE_ISR) = (uint16_t)(last.pe_isr | 0x0Cu); // (the pending token and finish acknowledged)
    if (tried("the PE's interrupts acknowledged", &last)) {
        return;
    }
    CP_REG(CP_CLEAR) = 3u; // (the overflow and underflow cleared)
    if (tried("the CP's FIFO interrupts cleared", &last)) {
        return;
    }
    GX_SetDrawSync((u16)h.snap.token);
    GX_Flush();
    if (tried("a token sent and flushed", &last)) {
        return;
    }
    GX_AbortFrame();
    (void)tried("GX_AbortFrame (the PI's FIFO reset)", &last);
}

static void *report(void *arg) {
    uint32_t i, count, start;

    (void)arg;
    LWP_ThreadSleep(h.queue);
    WL_LOG_E(TAG, "the GPU has read no command for %u s with work in its FIFO: a GPU hang", HANG_SECONDS);
    WL_LOG_E(TAG, "frames ended %u, in a frame %s; token sent %u, the GPU's token %u",
             (unsigned)h.snap.frames, h.snap.in_frame ? "yes" : "no", (unsigned)(h.snap.token & 0xFFFFu),
             (unsigned)h.snap.sync);
    for (i = 0; i < WHERE_SLOTS; i++) {
        if (h.where_name[i] != NULL) {
            WL_LOG_E(TAG, "where: %s %u", h.where_name[i], (unsigned)h.snap.where_value[i]);
        }
    }
    WL_LOG_E(TAG, "CP status %04x (high water %u, low water %u, read idle %u, commands idle %u, breakpoint %u) "
                  "control %04x",
             h.snap.status, h.snap.status & 1u, (h.snap.status >> 1) & 1u, (h.snap.status >> 2) & 1u,
             (h.snap.status >> 3) & 1u, (h.snap.status >> 4) & 1u, h.snap.control);
    WL_LOG_E(TAG, "CP FIFO base %08x end %08x high %08x low %08x distance %08x write %08x read %08x break %08x",
             (unsigned)h.snap.base, (unsigned)h.snap.end, (unsigned)h.snap.high, (unsigned)h.snap.low,
             (unsigned)h.snap.distance, (unsigned)h.snap.write, (unsigned)h.snap.read, (unsigned)h.snap.brk);
    WL_LOG_E(TAG, "PI FIFO base %08x end %08x write %08x (wrapped %u)", (unsigned)h.snap.pi_base,
             (unsigned)h.snap.pi_end, (unsigned)(h.snap.pi_write & 0x03FFFFFFu),
             (unsigned)((h.snap.pi_write >> 26) & 1u));
    wl_platform_log_flush(); // (the first lines on the card before anything else is read or tried)
    if (h.snap.regs_read) {
        regs_log(&h.snap.regs);
    } else {
        WL_LOG_E(TAG, "the GP's other registers not read, no recovery step tried (the switch gxhangtry)");
    }
    if (h.snap.peeked) {
        start = h.snap.read >= h.snap.base + PEEK_BYTES ? h.snap.read - PEEK_BYTES : h.snap.base;
        hex_line("before the read pointer", start, h.snap.before);
        hex_line("at the read pointer's 32 bytes", h.snap.read & ~31u, h.snap.at);
    }
    count = h.head < LAST ? h.head : LAST;
    WL_LOG_E(TAG, "the last %u GX events, oldest first:", (unsigned)count);
    for (i = h.head - count; i != h.head; i++) {
        log_event(i, "  ");
    }
    stopped_after();
    wl_platform_log_flush();
    decode_window();
    wl_platform_log_flush();
    if (h.snap.regs_read) {
        Regs now;

        regs_read(&now);
        regs_moved("moved since the snapshot", &h.snap.regs, &now,
                   (uint32_t)ticks_to_millisecs(diff_ticks(h.snap.when, gettime())));
        wl_platform_log_flush();
        experiments();
    }
    WL_LOG_E(TAG, "leaving to the loader in %u s", LEAVE_SECONDS);
    wl_platform_log_flush();
    sleep(LEAVE_SECONDS);
    WL_LOG_E(TAG, "leaving to the loader");
    GX_AbortFrame(); // (the GPU reset: the exit's own GX work then cannot wait on it)
    wl_platform_exit(WL_EXIT_LOADER);
    return NULL;
}

void wl_gx_wii_hang_init(void) {
    struct timespec period = {1, 0};

    if (h.up) {
        return;
    }
    if (LWP_InitQueue(&h.queue) != 0) {
        WL_LOG_W(TAG, "no queue: no GPU hang report");
        return;
    }
    if (LWP_CreateThread(&h.thread, report, NULL, h.stack, STACK_BYTES, LWP_PRIO_HIGHEST) != 0) {
        WL_LOG_W(TAG, "no thread: no GPU hang report");
        return;
    }
    if (SYS_CreateAlarm(&h.alarm) != 0 || SYS_SetPeriodicAlarm(h.alarm, &period, &period, tick, NULL) != 0) {
        WL_LOG_W(TAG, "no alarm: no GPU hang report");
        return;
    }
    h.up = true;
}
