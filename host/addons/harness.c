/* host64 --addon-harness <script>: the addon host without the game running.
 *
 * The game's image is mapped and its DLLs initialised (patterns, the guest heap and guest calls
 * work), but GameStart never runs: no window, no GPU, no server, and the game's structures are
 * empty. Chat lines go to stdout as "[chat <mode>] text"; lines the game would run as
 * "[game] line". For testing the Lua layers against real addons (tools/addons/addon_survey.py).
 *
 * Script lines ('#' starts a comment):
 *   load <name> [xi|ashita|windower]    unload <name>
 *   command <line>                      a line as if typed (the host's commands, the addons')
 *   frames <n>                          n frames (tasks, frame and drawing events)
 *   run <seconds>                       frames at 60 a second for that long (tasks that sleep)
 *   packet_in <hex> / packet_out <hex>  one packet (header included) through the pipeline
 *   text_in <mode> <text>               a line the chat log is given
 *   key <dik> <0|1>                     a key event
 *   mouse <message> <x> <y> [delta]     a mouse event
 *   sdl <event> ...                     an SDL event through the window's input hook, as the pump
 *                                       gives it (prints whether the overlay took it from the game):
 *                                       key <scancode> <0|1>, button <1-3> <0|1> <x> <y>,
 *                                       motion <x> <y>, focus <0|1>, leave
 *   xpad <buttons hex>                  pad 0 read by the game with these XInput buttons (prints what
 *                                       the game gets)
 *   lua <addon> <code>                  runs code in an addon's state (prints what it returns)
 *   echo <text>                         prints the text
 *   d3dx_load <format> <w> <h> <sw> <sh> <seed>
 *                                       the game's D3DXLoadSurfaceFromMemory (host/texcache.c's wrap) into a w x h
 *                                       surface of that format (dxt1, dxt3, argb, rgb565), the game's own as D3DX
 *                                       sees it, from an sw x sh A8R8G8B8 image the seed makes, filter D3DX_DEFAULT;
 *                                       prints the result and an FNV-1a hash of the surface's bytes
 *   texcache_id <version>               the pack identity (host/texcache.c) for texload's encoder <version>, as octal
 *                                       escapes of the header's bytes 8-15 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL3/SDL.h>

#include "addons.h"
#include "../../runtime/portable/winapi/dinput.h"
#include "../texcache.h"
#include "build.h"
#include "gthread.h"
#include "gwin.h"
#include "host.h"
#include "plat.h"
#include "runtime.h"
#include "../../runtime/portable/winapi/thunk.h"
#include "../../runtime/portable/winapi/user32.h"

#include "lauxlib.h"
#include "lua.h"

static int hexbytes(const char* s, uint8_t* out, size_t cap)
{
    size_t n = 0;
    while (*s && n < cap)
    {
        while (*s && !isxdigit((unsigned char)*s))
            ++s;
        if (!s[0] || !s[1])
            break;
        char b[3] = { s[0], s[1], 0 };
        out[n++] = (uint8_t)strtoul(b, NULL, 16);
        s += 2;
    }
    return (int)n;
}

static void packet(int outgoing, const char* hex)
{
    uint8_t p[0x200], buf[0x400], out[0x4000];
    int n = hexbytes(hex, p, sizeof p);
    if (n < 4)
    {
        printf("[harness] packet: too short\n");
        return;
    }
    /* the packet's size field follows its length */
    size_t padded = ((size_t)n + 3) & ~(size_t)3;
    memset(buf, 0, sizeof buf);
    memcpy(buf + 0x1C, p, (size_t)n);
    /* the buffer's sequence number is the one its packet carries, as in the game's buffers */
    buf[0] = p[2], buf[1] = p[3];
    uint16_t h = (uint16_t)((buf[0x1C] | buf[0x1D] << 8) & 0x1FF) | (uint16_t)((padded / 4) << 9);
    buf[0x1C] = (uint8_t)h, buf[0x1D] = (uint8_t)(h >> 8);
    size_t w = xi_packets_process(outgoing, buf, 0x1C + padded, out, sizeof out);
    printf("[harness] %s: %zu bytes in, %zu out", outgoing ? "packet_out" : "packet_in", 0x1C + padded, w);
    for (size_t i = 0x1C; i < w && i < 0x1C + 64; ++i)
        printf("%s%02x", i == 0x1C ? " : " : "", out[i]);
    printf("\n");
}

static void run_lua(const char* rest)
{
    char name[64];
    int k = 0;
    while (*rest && *rest != ' ' && k < 63)
        name[k++] = *rest++;
    name[k] = 0;
    while (*rest == ' ')
        ++rest;
    Addon* a = xi_addon_find(name);
    if (!a || a->dead)
    {
        printf("[harness] lua: %s is not loaded\n", name);
        return;
    }
    lua_State* L = a->L;
    int top = lua_gettop(L);
    char code[4200];
    snprintf(code, sizeof code, "return %s", rest);
    if (luaL_loadstring(L, code) && (lua_settop(L, top), luaL_loadstring(L, rest)))
    {
        printf("[harness] lua: %s\n", lua_tostring(L, -1));
        lua_settop(L, top);
        return;
    }
    gt_noyield(1);
    if (lua_pcall(L, 0, LUA_MULTRET, 0))
        printf("[harness] lua error: %s\n", lua_tostring(L, -1));
    else
        for (int i = top + 1; i <= lua_gettop(L); ++i)
        {
            lua_getglobal(L, "tostring");
            lua_pushvalue(L, i);
            lua_pcall(L, 1, 1, 0);
            printf("[harness] = %s\n", lua_tostring(L, -1));
            lua_pop(L, 1);
        }
    gt_noyield(0);
    lua_settop(L, top);
}

static void sdl_event(const char* rest)
{
    SDL_Event e;
    memset(&e, 0, sizeof e);
    char kind[16] = "";
    int a = 0, b = 0, c = 0, d = 0;
    sscanf(rest, "%15s %d %d %d %d", kind, &a, &b, &c, &d);
    if (!strcmp(kind, "key"))
    {
        e.type = b ? SDL_EVENT_KEY_DOWN : SDL_EVENT_KEY_UP;
        e.key.scancode = (SDL_Scancode)a, e.key.down = b != 0;
    }
    else if (!strcmp(kind, "button"))
    {
        e.type = b ? SDL_EVENT_MOUSE_BUTTON_DOWN : SDL_EVENT_MOUSE_BUTTON_UP;
        e.button.button = (Uint8)a, e.button.down = b != 0, e.button.x = (float)c, e.button.y = (float)d;
    }
    else if (!strcmp(kind, "motion"))
        e.type = SDL_EVENT_MOUSE_MOTION, e.motion.x = (float)a, e.motion.y = (float)b;
    else if (!strcmp(kind, "focus"))
        e.type = a ? SDL_EVENT_WINDOW_FOCUS_GAINED : SDL_EVENT_WINDOW_FOCUS_LOST;
    else if (!strcmp(kind, "leave"))
        e.type = SDL_EVENT_WINDOW_MOUSE_LEAVE;
    else
    {
        printf("[harness] sdl: unknown event %s\n", kind);
        return;
    }
    int taken = user32_event_hook ? user32_event_hook(&e, 0, 0) : 0;
    printf("[harness] sdl %s -> %s\n", rest, taken ? "overlay" : "game");
}

#if defined(FFXI_WRAP_D3DX_LOAD_SURFACE)
/* d3dx_load's surface: an IDirect3DSurface8 in guest memory whose GetDesc, LockRect and UnlockRect are these
 * shims (the rest fail), over bytes of its own, managed pool */
static struct
{
    uint32_t fmt, w, h, mem, pitch, block, unit;
} g_surf;
static void surf_fail(Guest* g, unsigned nargs) { RET(0x80004005u, nargs); }
static void surf_qi(Guest* g) { RET(0x80004002u, 3); }
static void surf_ref(Guest* g) { RET(1, 1); }
static void surf_getdevice(Guest* g) { surf_fail(g, 2); }
static void surf_setprivate(Guest* g) { surf_fail(g, 5); }
static void surf_getprivate(Guest* g) { surf_fail(g, 4); }
static void surf_freeprivate(Guest* g) { surf_fail(g, 2); }
static void surf_getcontainer(Guest* g) { surf_fail(g, 3); }
static void surf_getdesc(Guest* g)
{
    uint32_t rows = g_surf.block ? (g_surf.h + 3) / 4 : g_surf.h;
    uint32_t d[8] = { g_surf.fmt, 1 /* D3DRTYPE_SURFACE */, 0, 1 /* D3DPOOL_MANAGED */, g_surf.pitch * rows, 0, g_surf.w,
        g_surf.h };
    memcpy(GUEST_PTR(ARG(1)), d, sizeof d);
    RET(0, 2);
}
static void surf_lockrect(Guest* g)
{
    uint32_t bits = g_surf.mem, rect = ARG(2);
    if (rect)
    {
        uint32_t l = rd32(rect), t = rd32(rect + 4);
        bits += g_surf.block ? (t / 4) * g_surf.pitch + (l / 4) * g_surf.unit : t * g_surf.pitch + l * g_surf.unit;
    }
    wr32(ARG(1), g_surf.pitch);
    wr32(ARG(1) + 4, bits);
    RET(0, 4);
}
static void surf_unlockrect(Guest* g) { RET(0, 1); }
static const ShimDef SURF_SHIMS[] = { { "harness-surface", "QueryInterface", surf_qi },
    { "harness-surface", "AddRef", surf_ref }, { "harness-surface", "Release", surf_ref },
    { "harness-surface", "GetDevice", surf_getdevice }, { "harness-surface", "SetPrivateData", surf_setprivate },
    { "harness-surface", "GetPrivateData", surf_getprivate }, { "harness-surface", "FreePrivateData", surf_freeprivate },
    { "harness-surface", "GetContainer", surf_getcontainer }, { "harness-surface", "GetDesc", surf_getdesc },
    { "harness-surface", "LockRect", surf_lockrect }, { "harness-surface", "UnlockRect", surf_unlockrect },
    { NULL, NULL, NULL } };

static void d3dx_load(const char* args)
{
    char name[16];
    unsigned w, h, sw, sh, seed;
    if (sscanf(args, "%15s %u %u %u %u %u", name, &w, &h, &sw, &sh, &seed) != 6 || !w || !h || !sw || !sh || w > 4096 ||
        h > 4096 || sw > 4096 || sh > 4096)
    {
        printf("[harness] d3dx_load: <format> <w> <h> <sw> <sh> <seed>\n");
        return;
    }
    static const struct
    {
        const char* name;
        uint32_t fmt, block, unit;
    } FORMATS[] = { { "dxt1", 0x31545844, 1, 8 }, { "dxt3", 0x33545844, 1, 16 }, { "argb", 21, 0, 4 },
        { "rgb565", 23, 0, 2 } };
    int f = -1;
    for (int i = 0; i < 4; i++)
        if (!strcmp(name, FORMATS[i].name))
            f = i;
    if (f < 0)
    {
        printf("[harness] d3dx_load: no format %s\n", name);
        return;
    }
    static uint32_t obj;
    if (!obj)
    {
        static const char* const SLOTS[11] = { "QueryInterface", "AddRef", "Release", "GetDevice", "SetPrivateData",
            "GetPrivateData", "FreePrivateData", "GetContainer", "GetDesc", "LockRect", "UnlockRect" };
        thunk_register(SURF_SHIMS);
        obj = gheap_alloc(4 + 4 * 11, 1);
        wr32(obj, obj + 4);
        for (int i = 0; i < 11; i++)
            wr32(obj + 4 + 4 * i, thunk_for("harness-surface", SLOTS[i]));
    }
    g_surf.fmt = FORMATS[f].fmt, g_surf.block = FORMATS[f].block, g_surf.unit = FORMATS[f].unit;
    g_surf.w = w, g_surf.h = h;
    g_surf.pitch = g_surf.block ? (w + 3) / 4 * g_surf.unit : w * g_surf.unit;
    uint32_t size = g_surf.pitch * (g_surf.block ? (h + 3) / 4 : h);
    g_surf.mem = gheap_alloc(size, 1);
    uint32_t src = gheap_alloc(sw * sh * 4, 0), rect = gheap_alloc(16, 0);
    uint32_t x = seed * 2654435761u + 1;
    for (uint32_t i = 0; i < sw * sh; i++)
    {
        x = x * 1664525u + 1013904223u;
        wr32(src + 4 * i, x ^ (x >> 13));
    }
    wr32(rect, 0), wr32(rect + 4, 0), wr32(rect + 8, sw), wr32(rect + 12, sh);
    uint32_t a[10] = { obj, 0, 0, src, 21, sw * 4, 0, rect, 0xffffffffu, 0 };
    uint32_t hr = guest_call(FFXI_WRAP_D3DX_LOAD_SURFACE, 10, a);
    uint32_t fnv = 2166136261u;
    for (uint32_t i = 0; i < size; i++)
        fnv = (fnv ^ rd8(g_surf.mem + i)) * 16777619u;
    printf("[harness] d3dx_load %s %ux%u from %ux%u seed %u: %08x, %u bytes, %08x\n", name, w, h, sw, sh, seed, hr, size,
        fnv);
    gheap_free(rect), gheap_free(src), gheap_free(g_surf.mem);
}

/* the pack identity texload's encoder <version> has, as the octal escapes of the header's bytes 8-15 */
static void texcache_id_print(const char* args)
{
    int version = atoi(args);
    uint64_t id = texcache_id(version);
    printf("[harness] texcache_id %d: ", version);
    for (int i = 0; i < 8; i++)
        printf("\\%03o", (unsigned)(id >> (8 * i)) & 255u);
    printf("\n");
}
#else
static void d3dx_load(const char* args)
{
    (void)args;
    printf("[harness] d3dx_load: this build has no d3dx_load_surface wrap\n");
}

static void texcache_id_print(const char* args)
{
    (void)args;
    printf("[harness] texcache_id: this build has no d3dx_load_surface wrap\n");
}
#endif

int addons_harness(const char* script)
{
    FILE* f = fopen(script, "r");
    if (!f)
    {
        fprintf(stderr, "--addon-harness: cannot read %s\n", script);
        return 2;
    }
    xi_headless = 1;
    gt_lock();
    char line[4096];
    int errors = 0;
    while (fgets(line, sizeof line, f))
    {
        size_t l = strlen(line);
        while (l && (line[l - 1] == '\n' || line[l - 1] == '\r'))
            line[--l] = 0;
        char* p = line;
        while (*p == ' ' || *p == '\t')
            ++p;
        if (!*p || *p == '#')
            continue;
        char cmd[32];
        int k = 0;
        while (*p && *p != ' ' && k < 31)
            cmd[k++] = *p++;
        cmd[k] = 0;
        while (*p == ' ')
            ++p;
        fflush(stdout);
        if (!strcmp(cmd, "load"))
        {
            char name[64] = "", kind[16] = "";
            sscanf(p, "%63s %15s", name, kind);
            int kd = -1;
            for (int i = 0; i < XI_KINDS; ++i)
                if (!strcmp(kind, xi_kind_name[i]))
                    kd = i;
            if (!xi_addon_load(name, kd))
                errors++;
        }
        else if (!strcmp(cmd, "unload"))
        {
            Addon* a = xi_addon_find(p);
            if (a)
                xi_addon_unload(a);
        }
        else if (!strcmp(cmd, "command"))
        {
            if (!xi_command(p, 1, 0))
                printf("[game] %.*s\n", (int)xi_game_line_len(p), p);
        }
        else if (!strcmp(cmd, "frames") || !strcmp(cmd, "run"))
        {
            int n = !strcmp(cmd, "run") ? (int)(atof(p) * 60) : atoi(p);
            for (int i = 0; i < n; ++i)
            {
                addons_frame();
                if (!strcmp(cmd, "run"))
                    plat_sleep_ms(16);
            }
        }
        else if (!strcmp(cmd, "packet_in") || !strcmp(cmd, "packet_out"))
            packet(!strcmp(cmd, "packet_out"), p);
        else if (!strcmp(cmd, "text_in"))
        {
            int mode = atoi(p);
            while (*p && *p != ' ')
                ++p;
            while (*p == ' ')
                ++p;
            xi_chat_write(mode, p);
            addons_frame();
        }
        else if (!strcmp(cmd, "key"))
        {
            XiEvent e;
            memset(&e, 0, sizeof e);
            unsigned dik = 0;
            int down = 0;
            sscanf(p, "%x %d", &dik, &down);
            e.name = "key", e.key = dik, e.down = down;
            xi_raise(&e);
            printf("[harness] key %02x %s%s\n", dik, down ? "down" : "up", e.blocked || e.handled ? " (blocked)" : "");
        }
        else if (!strcmp(cmd, "mouse"))
        {
            XiEvent e;
            memset(&e, 0, sizeof e);
            unsigned msg = 0;
            sscanf(p, "%x %d %d %d", &msg, &e.x, &e.y, &e.delta);
            e.name = "mouse", e.msg = (int)msg;
            xi_raise(&e);
            printf("[harness] mouse %x%s\n", msg, e.blocked || e.handled ? " (blocked)" : "");
        }
        else if (!strcmp(cmd, "sdl"))
            sdl_event(p);
        else if (!strcmp(cmd, "xpad"))
        {
            XPad x;
            memset(&x, 0, sizeof x);
            unsigned b = 0;
            sscanf(p, "%x", &b);
            x.buttons = (uint16_t)b;
            if (dinput_xpad_hook)
                dinput_xpad_hook(0, &x);
            printf("[harness] xpad %04x -> game sees %04x\n", b, x.buttons);
        }
        else if (!strcmp(cmd, "lua"))
            run_lua(p);
        else if (!strcmp(cmd, "echo"))
            printf("%s\n", p);
        else if (!strcmp(cmd, "d3dx_load"))
            d3dx_load(p);
        else if (!strcmp(cmd, "texcache_id"))
            texcache_id_print(p);
        else
            printf("[harness] unknown: %s\n", cmd);
        fflush(stdout);
    }
    fclose(f);
    addons_shutdown();
    /* the chat lines unload queued */
    xi_hooks_frame();
    gt_unlock();
    fflush(stdout);
    return errors ? 1 : 0;
}
