/* The game host for 64-bit machines (R3: Windows x64 now, arm64 macOS next).
 *
 * What the retail launcher and COM do for FFXI on Windows, with no x86 anywhere: the retail
 * FFXiMain.dll and FFXi.dll are mapped into the guest window (FFXiMain at its preferred
 * 0x10000000, FFXi.dll - which prefers the same base - relocated), both CRTs start, FFXi.dll's
 * FFXiEntry is created through its class factory, and IFFXiEntry::GameStart runs the game with
 * our own gamecore (runtime/portable/gamecore/gamecore.c) in place of the retail core library.
 *
 * usage: host64 --game <FINAL FANTASY XI folder> [--reg <file.reg>]... [--reg-overlay <file.reg>]
 *               [--reg-final <file.reg>]...   loaded after the overlay: a launcher's settings
 *               [--data-dir <folder>]   where host64 writes its own files (default: beside it)
 *               [--server <name or a.b.c.d>]
 *               [--session <V: 16 characters, or 32 hex digits>]                   a launcher's sign-in
 *                [--auth <the authCode block: 104 hex digits>]
 *                [--pol-status stdio]   the game's PlayOnline status requests through the launcher
 *                                      (and FFXI_POL_CONTENTS, FFXI_POL_HANDLES, FFXI_POL_STATUS: the
 *                                      member's content and handle tables, status and id)
 *               [--user <name> [--pass <password>] [--otp <code>] [--login-token <t>]   LandSandBoat servers
 *                [--authport 54231] [--dataport 54230] [--viewport 54001] [--trust on|off]]
 *               [--dats <folder>]...   DAT overlays, as XIPivot: the first folder given wins
 *               [--textures <folder>]...   texture packs: high-resolution replacements for the
 *                                      game's textures (tools/make_texpack.py); default <data dir>/textures;
 *                                      the bundled ones (assets/textures) after these
 *               [--user-dir <folder>]  the game's USER folder (settings, macros) there instead of
 *                                      in the install, for installs that cannot be written (UWP)
 *
 * --server is where the game's servers are: the lobby and every other host under the game's
 * domain resolve to it instead of through DNS. Default 127.0.0.1 (this machine); --lobby is an
 * older name for it. With --session or --pol-status the game's hosts resolve through DNS, as
 * retail's do, unless --server is given too: then it is a private PlayOnline server, and the game's
 * hosts go there as they do for a LandSandBoat sign-in.
 *
 * --fps-divisor: FFXI's frames are 60 / divisor per second; 1 (60 fps) here, 2 (30) as shipped;
 * 0 uncapped: the world at its own speed (frame.c) in a build with the frame sites, else as fast as the
 * frames. --fps-limit n: uncapped at the world's speed, held to n a second (only with the frame sites).
 *
 * --aspect auto|off|<w:h>: the 3D scene's aspect ratio. auto (the default) follows the window's
 * shape, so a widescreen window shows more to the sides instead of a 4:3 view stretched across it.
 *
 * --ui-aspect <w:h>: the interface keeps this shape (16:9, say) centered in a wider or taller window, instead
 * of being stretched across it; the mouse is mapped to match. Off by default; an app bundle's
 * FFXIUIAspect key is the default.
 *
 * --nameplates fix|off: the names over characters' heads keep the shape they have in a 4:3 window
 * (fix, the default) or widen with the window as the game draws them (off).
 * --nameplate-scale <s>|<sx>x<sy>: their size, 1 as the game draws them (1.25; 1x1.2 for taller).
 * An app bundle's FFXINameplates and FFXINameplateScale keys are the defaults for both.
 *
 * --draw-distance <k>|<world>x<characters>: how far out the world and characters are drawn, as a
 * factor of the game's own distances (1 as shipped; 3, or 3x1.5). An app bundle's FFXIDrawDistance
 * key is the default.
 *
 * --lod near|game: the world's objects drawn with their most detailed model at every distance
 * (near, the default), or with the one the game picks for the distance (game). An app bundle's
 * FFXILod key is the default; the settings file's lod (1 near, 2 game) overrides it live.
 *
 * --cexi off|items|full: client changes for a CatsEyeXI-style server (host/cexi.c), off by default.
 * items: custom item ids 0x7800-0xDFFF and gear model ids up to 4095; full: those, and spell and
 * job-ability ids up to 0xFFF. They need the server's DATs in a --dats overlay. An app bundle's
 * FFXICexi key is the default.
 *
 * Two ways in:
 *   - a session value V the lobby checks (--session), from a launcher that signed in elsewhere
 *     and keeps that sign-in open while the game runs. --auth is the 0x34-byte authCode block the
 *     game sends its lobby with it (the core's slot 936), as that launcher made it; host64 only
 *     carries the bytes. Without it the block is zeros, which LandSandBoat's lobby accepts.
 *   - a LandSandBoat server (host/signin/lsb_login.c): --user signs in on the server's auth port first.
 *     The password comes from --pass, else FFXI_PASSWORD, else the sign-in screen; --otp is the
 *     two-factor code, if the account has one. --login-token is a launch token from the server's
 *     own launcher, in place of the password and code. --trust on is xiloader's "trust this
 *     computer": signing in with the code then saves the token the server hands out (keychain.h,
 *     per --server name and user), which stands in for the code for 30 days.
 *
 * With neither, the sign-in screen (host/signin/signin.c) comes first, in the game's own UI art, with the
 * LandSandBoat server in its Settings; it remembers them in <data dir>/signin.cfg
 * (--data-dir, else the user's app data), the password in the keychain, and writes display
 * defaults to <data dir>/settings.reg, loaded when no --reg-final is given. Its window becomes the
 * game's. */
#include <math.h>
#if defined(__SWITCH__)
#include <malloc.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gthread.h"
#include "gwin.h"
#include "../runtime/portable/winapi/k32.h"
#include "../runtime/portable/winapi/pe.h"
#include "../runtime/portable/gamecore/gamecore.h"
#include "../runtime/portable/gamecore/gamecore_config.h"
#include "signin/lsb_login.h"
#include "signin/signin.h"
#ifdef FFXI_POL
#include "signin/signin_pol.h"
#endif
#include "appdefaults.h"
#include "modern.h"
#include "ui/vicons.h"
#include "cexi.h"
#include "discord.h"
#include "frame.h"
#include "addons/addons.h"
#include "addons/game.h"
#include "addons/host.h"
#if defined(_WIN32) || defined(__SWITCH__)
#include "sampler.h"
#endif
#include "../runtime/portable/winapi/thunk.h"
#include "../runtime/portable/winapi/user32.h"
#include "../runtime/portable/winapi/d3d8.h"
#include "gfx.h"
#include "../runtime/portable/gfx/gfx_queue.h" /* -DGFX_QUEUE: the calls go through the render queue */
#include "../runtime/portable/winapi/dsound.h"
#include "../runtime/portable/winapi/dinput.h"
#include "../runtime/portable/winapi/ws2.h"
#include "plat.h"
#include "vfs.h"
#include "../runtime/portable/geometry/geometry_guest.h"
#include "watermark.h"
#include "scene.h"
#include "ps2fix.h"
#include "texload.h"
#include "texcache.h"
#ifdef FFXI_MOBILE
#include <SDL3/SDL.h>
#include "display_fit.h"
void touch_frame(int in_game); /* touch.c: the touch controls, each frame of the game */
#elif defined(__SWITCH__)
#include <SDL3/SDL.h> /* the chat line's keyboard */
#endif
#include "build.h" /* FFXI_VERSION */

/* --- features by client build ----------------------------------------------------------------------
 * recomp/meta/features.json says which of host64's additions work on which client builds; tools/build.py
 * resolves it for this build into FFXI_FEATURE_<ID> (1 or 0) and this table. A feature that is 0
 * is never switched on, whatever the command line or settings ask; the log and --features say why. */
typedef struct Feature
{
    const char* id;
    const char* title;
    int on;
    const char* why; /* "" when on */
} Feature;
static const Feature g_features[FFXI_FEATURE_COUNT] = { FFXI_FEATURE_TABLE };

static const char* feature_why(const char* id)
{
    for (int i = 0; i < FFXI_FEATURE_COUNT; ++i)
        if (!strcmp(g_features[i].id, id))
            return g_features[i].why;
    return "";
}

/* host64 --features: the table as JSON, for a launcher to show what this build can't do */
static void print_features(void)
{
    printf("{\"format\": \"xi-features/1\", \"build\": \"%s\", \"version\": \"%s\", \"features\": [", FFXI_BUILD,
        FFXI_VERSION);
    for (int i = 0; i < FFXI_FEATURE_COUNT; ++i)
        printf("%s\n  {\"id\": \"%s\", \"title\": \"%s\", \"on\": %s, \"why\": \"%s\"}", i ? "," : "", g_features[i].id,
            g_features[i].title, g_features[i].on ? "true" : "false", g_features[i].why);
    printf("\n]}\n");
}

static void log_features(void)
{
    for (int i = 0; i < FFXI_FEATURE_COUNT; ++i)
        if (!g_features[i].on)
            rt_log("[recomp] feature %s off for build %s: %s\n", g_features[i].id, FFXI_BUILD, g_features[i].why);
}
#if defined(FFXI_ANDROID_VULKAN)
#include "benchmark.h"
#endif

extern const RtModule rt_module_ffxi; /* recomp.py --module ffxi */

#define FFXI_BASE 0x0F000000u /* where FFXi.dll goes: free, below FFXiMain */
#define DEFAULT_GAME_SERVER 0x7F000001u /* 127.0.0.1: a server on this machine */
#define XI_APP_ID "xi-on-anything"      /* Linux: the windows' app id, its .desktop file's name */

#if defined(FFXI_WRAP_PROBE_TEST) && !defined(FFXI_ANDROID_VULKAN)
/* FFXiMain 2025-11-12's occlusion test of a screen rectangle (0x1006c110): its eighth argument is 0 for the sun
 * flare's, at the sky's depth (d3d8_probe_test). FFXI_PROBE_DRAW=1 leaves it as the game draws it. */
extern GuestFn rt_wrap_probe_test;
extern const GuestFn rt_orig_probe_test;
static void probe_test(Guest* g) { d3d8_probe_test(g, rt_orig_probe_test, (rt_arg(g, 7) & 0xFFu) != 0); }
#endif

static void probe_hooks_init(void)
{
#if defined(FFXI_WRAP_PROBE_TEST) && !defined(FFXI_ANDROID_VULKAN)
    static const uint8_t entry[16] = { 0x83, 0xec, 0x18, 0x53, 0x55, 0x56, 0x57, 0x8b,
                                       0x7c, 0x24, 0x2c, 0x89, 0x4c, 0x24, 0x14, 0xd9 }; /* its first bytes */
    const char* keep = getenv("FFXI_PROBE_DRAW");
    int ok = FFXI_WRAP_PROBE_TEST == 0x1006c110u && !rt_wrap_probe_test && !(keep && keep[0] == '1');
    for (int i = 0; ok && i < 16; ++i)
        ok = rd8(FFXI_WRAP_PROBE_TEST + RD + i) == entry[i];
    if (ok)
        rt_wrap_probe_test = probe_test, d3d8_probe_wrapped();
    rt_log("[recomp] d3d8: characters' occlusion probes %s\n",
        ok ? "answered without drawing" : "drawn as the game draws them");
#endif
}

/* FFXiEntry {989D790D-6236-11D4-80E9-00105A81E890}, IFFXiEntry {989D790C-...} */
static const uint8_t CLSID_FFXiEntry[16] = { 0x0D, 0x79, 0x9D, 0x98, 0x36, 0x62, 0xD4, 0x11,
                                             0x80, 0xE9, 0x00, 0x10, 0x5A, 0x81, 0xE8, 0x90 };
static const uint8_t IID_IFFXiEntry[16] = { 0x0C, 0x79, 0x9D, 0x98, 0x36, 0x62, 0xD4, 0x11,
                                            0x80, 0xE9, 0x00, 0x10, 0x5A, 0x81, 0xE8, 0x90 };
/* GameMain {1027DC46-750D-4B1F-8834-1D25B8BEBAB8} (FFXiMain), FxFileManager
 * {0DF0E951-D03C-4A94-90EF-40AE60668F5F} (FFXi.dll): the classes FFXi.dll creates */
static const uint8_t CLSID_GameMain[16] = { 0x46, 0xDC, 0x27, 0x10, 0x0D, 0x75, 0x1F, 0x4B,
                                            0x88, 0x34, 0x1D, 0x25, 0xB8, 0xBE, 0xBA, 0xB8 };
static const uint8_t CLSID_FxFileManager[16] = { 0x51, 0xE9, 0xF0, 0x0D, 0x3C, 0xD0, 0x94, 0x4A,
                                                 0x90, 0xEF, 0x40, 0xAE, 0x60, 0x66, 0x8F, 0x5F };
static const uint8_t IID_IClassFactory[16] = { 0x01, 0, 0, 0, 0, 0, 0, 0, 0xC0, 0, 0, 0, 0, 0, 0, 0x46 };

static uint32_t guest_bytes(const void* p, uint32_t n)
{
    uint32_t a = gheap_alloc(n, 1);
    memcpy(GUEST_PTR(a), p, n);
    return a;
}

static uint32_t com_call(uint32_t obj, unsigned slot, unsigned nargs, const uint32_t* args)
{
    uint32_t all[8] = { obj };
    for (unsigned i = 0; i < nargs && i < 7; ++i)
        all[i + 1] = args[i];
    return guest_call(rd32(rd32(obj) + 4u * slot), nargs + 1, all);
}

/* --- the frame rate ---------------------------------------------------------------------------------
 * FFXiMain paces its frames by a divisor of 60: 2 (30 fps) as shipped, 1 for 60. It is a field
 * of an object FFXiMain creates at startup; Ashita's fps addon finds it the same way: the code
 * `sub esp, 0x100; cmp eax, ecx; je +0x21; mov ecx, [global]` names the global that points at
 * the object, and the divisor is at +0x30. The game may reset it (zoning), so every frame puts
 * it back: the player's (g_fps_divisor, Config > Display > Frame Rate), or an addon's for the
 * session (g_fps_addon: Ashita's fps addon, FastCS through a cutscene), until the player picks one. */
/* Android starts at 30 (a phone runs hot and on battery) until the player picks another (modern.cfg) */
#ifdef __ANDROID__
static uint32_t g_fps_divisor = 2, g_fps_global;
#else
static uint32_t g_fps_divisor = 1, g_fps_global;
#endif
static uint32_t g_fps_limit; /* uncapped, held to this many frames a second (Frame Rate 120, 144); 0 none */
static int g_fps_addon = -1; /* an addon's divisor (fps_request); -1 none */

static void find_fps_global(void)
{
    if (!FFXI_FEATURE_FRAME_DIVISOR)
    {
        g_fps_global = 0xFFFFFFFFu; /* frame60 (below) gives the old clients their 60 */
        return;
    }
    static const uint8_t PAT[] = { 0x81, 0xEC, 0x00, 0x01, 0x00, 0x00, 0x3B, 0xC1, 0x74, 0x21, 0x8B, 0x0D };
    uint32_t start = rt_image_base + rt_image_text_rva, end = start + rt_image_text_size;
    for (uint32_t a = start; a + sizeof PAT + 4 <= end; ++a)
        if (!memcmp(GUEST_PTR(a), PAT, sizeof PAT))
        {
            g_fps_global = rd32(a + sizeof PAT);
            rt_log("[recomp] frame-rate divisor: global %08x (code at %08x), set to %u (%u fps)\n", g_fps_global, a,
                g_fps_divisor, g_fps_divisor ? 60 / g_fps_divisor : 0);
            return;
        }
    rt_log("[recomp] frame-rate divisor: not found; the game keeps its own frame rate\n");
    g_fps_global = 0xFFFFFFFFu;
}

/* the addon host's (AddonsSetup): the divisor's address, and an addon's divisor for the session */
static uint32_t fps_field(void)
{
    if (!g_fps_global)
        find_fps_global();
    uint32_t object = g_fps_global != 0xFFFFFFFFu ? rd32(g_fps_global) : 0;
    return object ? object + 0x30 : 0;
}

static void fps_request(int divisor)
{
    if (divisor == g_fps_addon)
        return;
    g_fps_addon = divisor;
    if (divisor < 0)
        rt_log("[recomp] frame-rate divisor: back to the player's %u\n", g_fps_divisor);
    else
        rt_log("[recomp] frame-rate divisor: %d from an addon, until the menu's Frame Rate is picked\n", divisor);
}

/* Config > Display > Frame Rate picked (modern.c), the one it showed too: an addon's ends */
static void fps_chosen(void) { fps_request(-1); }

/* --- 60 fps on clients with no frame divisor (recomp/meta/features.json frame60) ---------------------------
 * The 2009 and 2010 clients' frame loop (0x10010c40 on) waits for, and steps the world by, a fixed two
 * sixtieths: it compares the elapsed time with the float 2.0 four times and floors its step at 2.0.
 * recomp/meta/builds.json "patches" frame60 re-points those compares at a 1.0 and makes the floor 1.0;
 * recomp.py translates the loop a second time with those bytes, and the variant runs while its
 * rt_patches flag is set (the game's code bytes stay as they are). It is set in the world with a
 * divisor of 1 (--fps-divisor 1, the default): the title and the lobby count frames made for 30 a
 * second and would run fast. FFXI_FRAME60=always sets it everywhere (testing), 0 never. */
static int g_addons_on; /* (defined again below, with the addon host) */
static volatile int* g_frame60[8];
static int g_frame60_n = -1, g_frame60_on;

static void frame60_frame(void)
{
    if (!FFXI_FEATURE_FRAME60)
        return;
    if (g_frame60_n < 0)
    {
        g_frame60_n = 0;
        for (unsigned i = 0; i < rt_patch_count && g_frame60_n < 8; ++i)
            if (rt_patches[i].group && !strcmp(rt_patches[i].group, "frame60"))
            {
                int seen = 0;
                for (int j = 0; j < g_frame60_n; ++j)
                    seen |= g_frame60[j] == rt_patches[i].on;
                if (!seen)
                    g_frame60[g_frame60_n++] = rt_patches[i].on;
            }
        rt_log("[recomp] frame60: %s\n", g_frame60_n ? "60 fps in the world with --fps-divisor 1"
                                                       : "no translated variant (recomp/meta/builds.json patches.frame60)");
    }
    if (!g_frame60_n)
        return;
    const char* env = getenv("FFXI_FRAME60");
    uint32_t want = g_fps_addon >= 0 ? (uint32_t)g_fps_addon : g_fps_divisor;
    int on = env && !strcmp(env, "always") ? 1
           : env && !strcmp(env, "0")      ? 0
                                            : want == 1 && g_addons_on && xi_game_login_status() == 2;
    for (int i = 0; i < g_frame60_n; ++i)
        if (*g_frame60[i] != on)
            *g_frame60[i] = on; /* every frame: host/addons/patch.c turns it off if an addon writes there */
    if (on != g_frame60_on)
    {
        g_frame60_on = on;
        rt_log("[recomp] frame60: %s\n", on ? "on (60 fps)" : "off (the game's 30)");
    }
}

/* --- the aspect ratio ---------------------------------------------------------------------------------
 * FFXiMain's projection takes its shape from a float of its camera object, which the game
 * sets from the configured resolution as h / (w * 0.25 * 3): 1 for 4:3, and a window of another
 * shape stretches the scene. Ashita's aspect addon finds the setter by its code,
 * `mov eax, [global]; test eax, eax; je; fld [esp+4]; fmul [0.25]; fmul [3.0]; fdivr [esp+8];
 * fstp [eax+field]`, where the global points at the object; every frame puts the value back from
 * the shape the frame is shown at. The field is read from the setter's own fstp: +0x2F0 in today's
 * builds, +0x2E8 in 2009-07-09 and 2010-03-16, where writing +0x2F0 clobbered another camera field
 * every frame and wrecked the title screen's scene. */
static float g_aspect;          /* width / height to project for; 0 follows the window, < 0 off */
static uint32_t g_aspect_global; /* 0 not looked for yet, 0xFFFFFFFF not found */
static uint32_t g_aspect_field;  /* the float's offset in the camera object, from the setter's fstp */

static void find_aspect_global(void)
{
    static const uint8_t PAT[] = { 0xA1, 0, 0, 0, 0, 0x85, 0xC0, 0x74, 0, 0xD9, 0x44, 0x24, 0x04, 0xD8, 0x0D,
                                   0, 0, 0, 0, 0xD8, 0x0D };
    static const uint8_t ANY[] = { 0, 1, 1, 1, 1, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0 };
    uint32_t start = rt_image_base + rt_image_text_rva, end = start + rt_image_text_size;
    for (uint32_t a = start; a + sizeof PAT <= end; ++a)
    {
        const uint8_t* p = GUEST_PTR(a);
        size_t i = 0;
        while (i < sizeof PAT && (ANY[i] || p[i] == PAT[i]))
            ++i;
        if (i == sizeof PAT)
        {
            /* the fstp [eax+disp32] (d9 98) that stores the result, a few instructions on */
            uint32_t field = 0;
            for (uint32_t b = a + sizeof PAT + 4; b + 6 <= end && b < a + sizeof PAT + 4 + 16; ++b)
                if (rd8(b) == 0xD9 && rd8(b + 1) == 0x98)
                {
                    field = rd32(b + 2);
                    break;
                }
            if (!field || field > 0x10000)
                continue; /* not the setter's shape: don't write a guessed field */
            g_aspect_global = rd32(a + 1);
            g_aspect_field = field;
            rt_log("[recomp] aspect ratio: global %08x +%x (code at %08x), %s\n", g_aspect_global, field, a,
                g_aspect > 0 ? "fixed" : "following the window");
            return;
        }
    }
    rt_log("[recomp] aspect ratio: not found; the scene keeps the game's shape\n");
    g_aspect_global = 0xFFFFFFFFu;
}

static void fix_aspect(void)
{
    if (g_aspect < 0 || !FFXI_FEATURE_ASPECT)
        return;
    if (!g_aspect_global)
        find_aspect_global();
    if (g_aspect_global == 0xFFFFFFFFu)
        return;
    uint32_t object = rd32(g_aspect_global);
    if (!object)
        return;
    float ratio = g_aspect;
    if (!(ratio > 0))
    {
        uint32_t w = 0, h = 0;
        d3d8_screen_size(&w, &h);
        if (!w || !h)
            return;
        ratio = (float)w / (float)h;
    }
    float v = 4.0f / 3.0f / ratio; /* the game's h / (w * 0.75) */
    uint32_t bits;
    memcpy(&bits, &v, 4);
    if (rd32(object + g_aspect_field) != bits)
        wr32(object + g_aspect_field, bits);
}

/* --- draw distance -------------------------------------------------------------------------------------
 * How far out FFXiMain draws is a scale it works out per kind (2026-09-03: 0x101892b0, 1.0 or a
 * quality setting's 0.5, never below a zone's floor) times one of two floats in its graphics
 * settings: the world's (0x10456ab8) and characters' (0x10456aa8), both 1.0 unless its settings
 * change them. Ashita's drawdistance addon finds them by the code that multiplies,
 * `mov eax, ecx; dec eax; je +8; fmul [world]; jmp +6; fmul [characters]`. Every frame puts our
 * factor on top of what the game last chose. The scene effects' settings file (draw,
 * draw_entities) overrides the factors while the game runs, for tuning. */
static float g_draw_world = 1.0f, g_draw_entities = 1.0f; /* --draw-distance */
static uint32_t g_draw_global[2];                          /* world, characters; 0 not looked for, ~0 not found */

static void find_draw_globals(void)
{
    static const uint8_t PAT[] = { 0x8B, 0xC1, 0x48, 0x74, 0x08, 0xD8, 0x0D, 0, 0, 0, 0, 0xEB, 0x06, 0xD8, 0x0D };
    static const uint8_t ANY[] = { 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 0, 0, 0, 0 };
    uint32_t start = rt_image_base + rt_image_text_rva, end = start + rt_image_text_size;
    for (uint32_t a = start; a + sizeof PAT + 4 <= end; ++a)
    {
        const uint8_t* p = GUEST_PTR(a);
        size_t i = 0;
        while (i < sizeof PAT && (ANY[i] || p[i] == PAT[i]))
            ++i;
        if (i == sizeof PAT)
        {
            g_draw_global[0] = rd32(a + 7), g_draw_global[1] = rd32(a + 15);
            rt_log("[recomp] draw distance: world %08x, characters %08x (code at %08x)\n", g_draw_global[0],
                g_draw_global[1], a);
            return;
        }
    }
    rt_log("[recomp] draw distance: not found; the game keeps its own\n");
    g_draw_global[0] = g_draw_global[1] = 0xFFFFFFFFu;
}

static void fix_draw_distance(void)
{
    static uint32_t game[2] = { 0x3F800000u, 0x3F800000u }, ours[2]; /* the game's last value, what we wrote */
    if (!FFXI_FEATURE_DRAW_DISTANCE)
        return;
    float live[2] = { gfx_fx_get("draw"), gfx_fx_get("draw_entities") };
    float k[2] = { live[0] > 0 ? live[0] : g_draw_world, live[1] > 0 ? live[1] : g_draw_entities };
    if (!g_draw_global[0])
    {
        if (k[0] == 1.0f && k[1] == 1.0f)
            return; /* nothing asked for: leave the game's code unsearched */
        find_draw_globals();
    }
    if (g_draw_global[0] == 0xFFFFFFFFu)
        return;
    for (int i = 0; i < 2; ++i)
    {
        uint32_t now = rd32(g_draw_global[i]);
        if (now != ours[i])
            game[i] = now; /* the game changed it (its settings) */
        float base, v;
        memcpy(&base, &game[i], 4);
        v = base * k[i];
        memcpy(&ours[i], &v, 4);
        if (now != ours[i])
            wr32(g_draw_global[i], ours[i]);
    }
}

/* a factor, or world x characters (2, 3x1.5); 0 if it is neither */
static int parse_draw_distance(const char* s, float* world, float* entities)
{
    char* end;
    double a = strtod(s, &end), b = a;
    if (*end == 'x' || *end == ',')
        b = strtod(end + 1, &end);
    if (*end || !(a >= 0.5 && a <= 20) || !(b >= 0.5 && b <= 20))
        return 0;
    *world = (float)a, *entities = (float)b;
    return 1;
}

/* --session: 16 characters as they are, or 32 hex digits */
static int parse_session(const char* s, uint8_t v[16])
{
    size_t n = strlen(s);
    if (n == 16)
    {
        memcpy(v, s, 16);
        return 1;
    }
    if (n != 32)
        return 0;
    for (int i = 0; i < 16; ++i)
    {
        unsigned b;
        if (sscanf(s + 2 * i, "%2x", &b) != 1)
            return 0;
        v[i] = (uint8_t)b;
    }
    return 1;
}

/* --auth: exactly 2 * n hex digits -> n bytes */
static int parse_hex(const char* s, uint8_t* out, size_t n)
{
    if (strlen(s) != 2 * n)
        return 0;
    for (size_t i = 0; i < 2 * n; ++i)
    {
        char c = s[i];
        int d = c >= '0' && c <= '9' ? c - '0' : c >= 'a' && c <= 'f' ? c - 'a' + 10 : c >= 'A' && c <= 'F' ? c - 'A' + 10 : -1;
        if (d < 0)
            return 0;
        out[i / 2] = (uint8_t)(i % 2 ? out[i / 2] << 4 | d : d);
    }
    return 1;
}

/* --pol-status stdio: the game's PlayOnline requests go to the launcher that holds the PlayOnline
 * session, which sends them on it as retail's core does on its own: the status requests (slots
 * 195/196: at the lobby, at character select, on leaving the world), the content ID list (slots
 * 175/176: loaded again in the game) and the in-game message client's
 * (slots 278/275/280: list, read and delete the member's messages). One line out
 * on stdout per request,
 *     [pol-req] begin <id> <verb> <data: hex>
 * and one back on stdin,
 *     pol-req <id> <result> [<payload: hex>]
 * result > 0 done, < 0 the error the slot returns; the payload is the reply's data (gamecore_config.h
 * GamecoreRequestHost lists the verbs). A request with no answer in 100 s fails with -260, retail's
 * request timeout. */
#define POL_REQ_SLOTS 8
#define POL_REQ_TIMEOUT_MS 100000
#define POL_REQ_MAX 0x4000 /* the largest payload: a message body (retail reads at most 0x2000) */
typedef struct PolReqSlot
{
    volatile uint32_t state; /* 0 free, 1 waiting for the launcher, 2 answered */
    uint32_t gen;            /* in the id, so a late answer for a slot used again is dropped */
    uint64_t started;
    int32_t result;
    uint32_t got;
    uint8_t payload[POL_REQ_MAX];
} PolReqSlot;
static PolReqSlot g_pol_req[POL_REQ_SLOTS];

static int32_t pol_req_stdio_begin(void* ctx, const char* verb, const uint8_t* data, uint32_t n)
{
    (void)ctx;
    for (int i = 0; i < POL_REQ_SLOTS; ++i)
    {
        PolReqSlot* s = &g_pol_req[i];
        if (plat_atomic_cas32(&s->state, 0, 1) != 0)
            continue;
        s->gen = (s->gen + 1) & 0xFFFFF;
        s->started = plat_wall_ms();
        s->got = 0;
        int32_t id = (int32_t)(s->gen << 4 | (uint32_t)i);
        printf("[pol-req] begin %d %s ", id, verb);
        for (uint32_t k = 0; k < n; ++k)
            printf("%02x", data[k]);
        printf("\n");
        fflush(stdout);
        return id;
    }
    return -256; /* no free request slot, as retail's 0x1001eba0 */
}

static int32_t pol_req_stdio_poll(void* ctx, int32_t id, uint8_t* out, uint32_t cap, uint32_t* got)
{
    (void)ctx;
    PolReqSlot* s = &g_pol_req[id & (POL_REQ_SLOTS - 1)];
    *got = 0;
    if (id < 0 || (uint32_t)id >> 4 != s->gen || s->state == 0)
        return -5136; /* not in use */
    if (s->state == 1)
    {
        if (plat_wall_ms() - s->started < POL_REQ_TIMEOUT_MS)
            return 0;
        if (plat_atomic_cas32(&s->state, 1, 0) == 1)
            return -260;
    }
    int32_t r = s->result;
    uint32_t n = s->got < cap ? s->got : cap;
    if (n)
        memcpy(out, s->payload, n);
    *got = n;
    s->state = 0;
    return r;
}

/* the launcher's answers, read on a thread of their own (stdin blocks) */
static void pol_req_stdio_reader(void* arg)
{
    (void)arg;
    static char line[2 * POL_REQ_MAX + 128];
    while (fgets(line, sizeof line, stdin))
    {
        int id, result, at = 0;
        if (sscanf(line, "pol-req %d %d%n", &id, &result, &at) < 2 || id < 0)
            continue;
        PolReqSlot* s = &g_pol_req[id & (POL_REQ_SLOTS - 1)];
        if ((uint32_t)id >> 4 != s->gen || s->state != 1)
            continue;
        const char* hex = line + at;
        while (*hex == ' ')
            ++hex;
        uint32_t n = 0;
        unsigned b;
        while (n < POL_REQ_MAX && sscanf(hex + 2 * n, "%2x", &b) == 1)
            s->payload[n++] = (uint8_t)b;
        s->got = n;
        s->result = result;
        plat_atomic_cas32(&s->state, 1, 2);
    }
    /* the launcher is gone: whatever is waiting fails now rather than at the timeout */
    for (int i = 0; i < POL_REQ_SLOTS; ++i)
    {
        g_pol_req[i].result = -260;
        plat_atomic_cas32(&g_pol_req[i].state, 1, 2);
    }
}

#ifdef FFXI_POL
/* the sign-in screen's own PlayOnline session (signin_pol.h), in this process */
static int32_t pol_req_own_begin(void* ctx, const char* verb, const uint8_t* data, uint32_t n)
{
    (void)ctx;
    return signin_pol_request_begin(verb, data, n);
}

static int32_t pol_req_own_poll(void* ctx, int32_t id, uint8_t* out, uint32_t cap, uint32_t* got)
{
    (void)ctx;
    return signin_pol_request_poll(id, out, cap, got);
}
#endif

/* w:h (16:9), wxh, w/h, or a ratio (1.778); 0 if it is none of those */
static double parse_shape(const char* s)
{
    char* end;
    double a = strtod(s, &end), b = 1.0;
    if (*end == ':' || *end == 'x' || *end == '/')
        b = strtod(end + 1, &end);
    if (*end || !(a > 0) || !(b > 0) || a / b < 0.5 || a / b > 8)
        return 0;
    return a / b;
}

/* --- nameplates ----------------------------------------------------------------------------------------
 * FFXiMain draws the names over characters' heads (2026-09-03: 0x10086210, given a point in the
 * world, the text and a size) as screen-space quads into the 3D scene's render target: every glyph
 * corner is its offset from the projected point times [esp+0x4c] across and [esp+0x50] down. It
 * sets those from the target's width and height, which the target's stretch to the window turns
 * into the window's, so a name keeps the shape it was drawn for only in a 4:3 window and widens
 * with the window (1.8 times at 3440x1440). The hook point (recomp/meta/builds.json "nameplate_scale")
 * is just after both are set: the across factor is brought back to a 4:3 window's, and both take
 * the size asked for. Text stays centred on the point, since offsets are from it. */
#ifdef FFXI_HOOK_NAMEPLATE_SCALE
extern GuestFn rt_hook_nameplate_scale;
#endif
static int g_nameplate_fix = 1;                     /* --nameplates: 1 the 4:3 shape, 0 as the game draws */
static float g_nameplate_sx = 1.0f, g_nameplate_sy = 1.0f; /* --nameplate-scale */

static void nameplate_scale(Guest* g)
{
    float kx = g_nameplate_sx, ky = g_nameplate_sy;
    if (g_nameplate_fix)
    {
        uint32_t w = 0, h = 0;
        d3d8_screen_size(&w, &h);
        if (w && h)
            kx *= (4.0f / 3.0f) * (float)h / (float)w;
    }
    wrf32(g->esp + 0x4c, rdf32(g->esp + 0x4c) * kx);
    wrf32(g->esp + 0x50, rdf32(g->esp + 0x50) * ky);
}

/* The hook is in whatever the settings: Config > Advanced > Interface changes them as the game runs */
static void setup_nameplates(void)
{
    int wanted = g_nameplate_fix || g_nameplate_sx != 1.0f || g_nameplate_sy != 1.0f;
    if (!FFXI_FEATURE_NAMEPLATES)
    {
        (void)nameplate_scale;
        if (wanted)
            rt_log("[recomp] nameplates: off for build %s (%s); they stay as the game draws them\n", FFXI_BUILD,
                feature_why("nameplates"));
        return;
    }
#ifdef FFXI_HOOK_NAMEPLATE_SCALE
    (void)wanted;
    rt_hook_nameplate_scale = nameplate_scale;
    rt_log("[recomp] nameplates: %s, scale %gx%g\n", g_nameplate_fix ? "4:3 shape" : "as the game draws them",
        g_nameplate_sx, g_nameplate_sy);
#else
    (void)nameplate_scale;
    if (wanted)
        rt_log("[recomp] nameplates: build %s has no nameplate hook; they stay as the game draws them\n", FFXI_BUILD);
#endif
}

/* --- water ---------------------------------------------------------------------------------------------
 * FFXiMain loads a map model (DAT chunk type 0x2e) in 0x10176ed0 (2026-09-03), with ecx the resource:
 * its FourCC at +0x20, and at +0x28 its parent's handle (*handle is the parent resource). The zone
 * DATs keep their water models under effect directories named for it - mizu, miz1, umi1, sea, taki
 * (waterfalls), kawa (rivers) - so a model with one of those above it is water. The hooks bracket the
 * load (recomp/meta/builds.json "water_model_load" at its start, "water_model_loaded" just after the call
 * that makes the model's vertex buffers) and d3d8 marks the buffers made meanwhile (d3d8_water_loading).
 * FFXI_WATERLOG=1 logs every model loaded with the directories above it, to find more. */
#ifdef FFXI_HOOK_WATER_MODEL_LOAD
extern GuestFn rt_hook_water_model_load;
#endif
#ifdef FFXI_HOOK_WATER_MODEL_LOADED
extern GuestFn rt_hook_water_model_loaded;
#endif
static int g_water_log;

static int water_dir(uint32_t cc)
{
    char n[5];
    memcpy(n, &cc, 4), n[4] = 0;
    static const char* const prefix[] = { "miz", "umi", "sea", "taki", "kawa", "wat" };
    for (size_t i = 0; i < sizeof prefix / sizeof prefix[0]; ++i)
        if (!strncmp(n, prefix[i], strlen(prefix[i])))
            return 1;
    return 0;
}

static void water_model_load(Guest* g)
{
    uint32_t res = g->ecx, cc = rd32(res + 0x20), up[4] = { 0 };
    int water = 0, n = 0;
    uint32_t h = rd32(res + 0x28);
    for (; n < 4 && h; ++n)
    {
        uint32_t parent = rd32(h);
        if (!parent)
            break;
        up[n] = rd32(parent + 0x20);
        water |= water_dir(up[n]);
        h = rd32(parent + 0x28);
    }
    if (g_water_log)
        rt_log("[recomp] water: model %.4s in %.4s/%.4s/%.4s%s\n", (const char*)&cc, (const char*)&up[2], (const char*)&up[1],
            (const char*)&up[0], water ? " - water" : "");
    d3d8_water_loading(water);
}

static void water_model_loaded(Guest* g)
{
    (void)g;
    d3d8_water_loading(0);
}

static void setup_water(void)
{
    const char* log = getenv("FFXI_WATERLOG");
    g_water_log = log && log[0] && log[0] != '0';
    if (!FFXI_FEATURE_WATER)
    {
        (void)water_model_load, (void)water_model_loaded;
        return;
    }
#if defined(FFXI_HOOK_WATER_MODEL_LOAD) && defined(FFXI_HOOK_WATER_MODEL_LOADED)
    rt_hook_water_model_load = water_model_load;
    rt_hook_water_model_loaded = water_model_loaded;
#else
    (void)water_model_load, (void)water_model_loaded;
    rt_log("[recomp] water: build %s has no model-loader hook; its water is drawn as the game draws it\n", FFXI_BUILD);
#endif
}

/* --- level of detail -----------------------------------------------------------------------------------
 * Every map object (a zone's placed model, 0xf4 bytes, 2026-09-03) has three models: near at +0x18,
 * middle at +0x14, far at +0x10, and two squared distances from the camera: past +0xcc it draws the
 * far one, past +0xc8 the middle one, else the near one; an empty slot is not drawn at that range.
 * Two passes pick this way: "lod_pick" (the object in ecx, its model in ebx) and "lod_pick2" (the
 * object in edi, its model at [esp+0x54]), both hooked just after the pick. --lod near (the default)
 * draws an object's near model at every distance when it has one; one without keeps the game's pick.
 * FFXI_LODLOG=1 counts the objects each second: how many have no near model, how many have one
 * model in every slot, how many really have levels, and how many picks were changed. */
#ifdef FFXI_HOOK_LOD_PICK
extern GuestFn rt_hook_lod_pick;
#endif
#ifdef FFXI_HOOK_LOD_PICK2
extern GuestFn rt_hook_lod_pick2;
#endif
static int g_lod_near = 1; /* --lod: 1 near (the default), 0 as the game picks */
static int g_lod_near_now; /* this frame's: the settings file's lod (1 near, 2 as the game picks) over --lod */
static int g_lod_log;
static uint32_t g_lod_count[4]; /* picks: no near model, one model in every slot, levels, changed */

static uint32_t lod_pick_model(uint32_t obj, uint32_t model)
{
    uint32_t near = rd32(obj + 0x18);
    if (g_lod_log)
    {
        uint32_t mid = rd32(obj + 0x14), far = rd32(obj + 0x10);
        ++g_lod_count[!near ? 0 : near == mid && near == far ? 1 : 2];
        if (g_lod_near_now && near && near != model)
            ++g_lod_count[3];
    }
    return g_lod_near_now && near ? near : model;
}

static void lod_pick(Guest* g)
{
    /* then the scene renderer may take the instance (the light list and moving flag are the walk's arguments) */
    g->ebx = scene_zone_pick(g->ecx, lod_pick_model(g->ecx, g->ebx), rd32(g->esp + 0x1d8), (int)rd32(g->esp + 0x1e0));
}

static void lod_pick2(Guest* g)
{
    wr32(g->esp + 0x54, lod_pick_model(g->edi, rd32(g->esp + 0x54)));
}

static void lod_frame(void)
{
    float live = gfx_fx_get("lod");
    g_lod_near_now = live >= 0.5f && live < 1.5f ? 1 : live >= 1.5f ? 0 : g_lod_near;
    if (!g_lod_log)
        return;
    static uint64_t last;
    uint64_t now = rt_monotonic_ns();
    if (!last)
        last = now;
    if (now - last < 1000000000ull)
        return;
    last = now;
    rt_log("[recomp] lod: %u picks/s - %u no near model, %u one model, %u with levels; %u changed (%s)\n",
        g_lod_count[0] + g_lod_count[1] + g_lod_count[2], g_lod_count[0], g_lod_count[1], g_lod_count[2], g_lod_count[3],
        g_lod_near_now ? "near" : "as the game picks");
    memset(g_lod_count, 0, sizeof g_lod_count);
}

static void setup_lod(void)
{
    const char* log = getenv("FFXI_LODLOG");
    g_lod_log = log && log[0] && log[0] != '0';
    if (!FFXI_FEATURE_LOD)
    {
        (void)lod_pick, (void)lod_pick2;
        return;
    }
#if defined(FFXI_HOOK_LOD_PICK) && defined(FFXI_HOOK_LOD_PICK2)
    rt_hook_lod_pick = lod_pick;
    rt_hook_lod_pick2 = lod_pick2;
    rt_log("[recomp] lod: %s\n", g_lod_near ? "near models at every distance" : "as the game picks");
#else
    (void)lod_pick, (void)lod_pick2;
    if (g_lod_near)
        rt_log("[recomp] lod: build %s has no level-of-detail hook; the game picks\n", FFXI_BUILD);
#endif
}

/* --- the sun's casters out of view ----------------------------------------------------------------
 * The map renderer draws only what its frustum tests pass ("cull_test" and its twin "cull_test2",
 * 2026-09-03: a matrix and the eight corners of a box, stdcall; nonzero when every corner is outside
 * one plane), so the zone behind the camera is never drawn and the sun's map has nothing of it to
 * cast: at a low sun the character stood lit under trees behind the camera until the camera had
 * looked their way. When the graphics back end asks (gfx_sun_prime: after a zone-in, and as the
 * camera moves on), each box the map renderer tests within its radius passes for that frame: the
 * matrix argument becomes one that puts every corner in the middle of the view. Drawn out of view,
 * it shows nothing; the back end's caster cache keeps it.
 *
 * The map renderer's tests are told apart by where they return to: map_cull_ret1-5 test boxes in the
 * world (the map objects and their tree's nodes, in three passes); map_cull_model1 and 2 test a
 * model's own box against its world matrix times the view, the world matrix still in ebp and ebx
 * there. FFXI_PRIMELOG=1 counts the boxes each time. */
#if defined(FFXI_HOOK_CULL_TEST) && defined(FFXI_HOOK_CULL_TEST2) && defined(FFXI_MAP_CULL_RET1) && \
    defined(FFXI_MAP_CULL_RET2) && defined(FFXI_MAP_CULL_RET3) && defined(FFXI_MAP_CULL_RET4) && \
    defined(FFXI_MAP_CULL_RET5) && defined(FFXI_MAP_CULL_MODEL1) && defined(FFXI_MAP_CULL_MODEL2)
#define HAVE_CULL_PRIME 1
extern GuestFn rt_hook_cull_test;
extern GuestFn rt_hook_cull_test2;
static uint32_t g_cull_pass; /* the matrix that passes every box: all zero but w = 1 */
static int g_prime_log;
static uint32_t g_prime_count[8][2]; /* by site (cull_site): boxes passed, boxes tested, while asked */

/* which of the map renderer's tests this is (0-6), from the return address; -1 another caller */
static int cull_site(uint32_t ret)
{
    static const uint32_t at[7] = { FFXI_MAP_CULL_RET1, FFXI_MAP_CULL_RET2, FFXI_MAP_CULL_RET3, FFXI_MAP_CULL_RET4,
        FFXI_MAP_CULL_RET5, FFXI_MAP_CULL_MODEL1, FFXI_MAP_CULL_MODEL2 };
    for (int i = 0; i < 7; ++i)
        if (ret == at[i])
            return i;
    return -1;
}

static void cull_test(Guest* g)
{
    float c[3], r = gfx_sun_prime(c);
    if (r <= 0.0f)
    {
        if (g_prime_log && (g_prime_count[0][1] | g_prime_count[1][1] | g_prime_count[2][1] | g_prime_count[3][1] |
                               g_prime_count[4][1] | g_prime_count[5][1] | g_prime_count[6][1]))
        {
            char line[256];
            int n = 0;
            for (int i = 0; i < 7; ++i)
                n += snprintf(line + n, sizeof line - (size_t)n, " %u/%u", g_prime_count[i][0], g_prime_count[i][1]);
            rt_log("[recomp] shadows: boxes drawn out of view / tested, by test:%s\n", line);
            memset(g_prime_count, 0, sizeof g_prime_count);
        }
        return;
    }
    int site = cull_site(rd32(g->esp) - RD);
    if (site < 0)
        return;
    uint32_t box = rd32(g->esp + 8), world = site == 5 ? g->ebp : site == 6 ? g->ebx : 0;
    float W[16];
    if (world)
        for (int i = 0; i < 16; ++i)
            W[i] = rdf32(world + 4u * (uint32_t)i);
    float lo[3] = { INFINITY, INFINITY, INFINITY }, hi[3] = { -INFINITY, -INFINITY, -INFINITY };
    for (uint32_t i = 0; i < 8; ++i)
    {
        float p[3] = { rdf32(box + 12 * i), rdf32(box + 12 * i + 4), rdf32(box + 12 * i + 8) }, q[3];
        for (int j = 0; j < 3; ++j)
            q[j] = world ? p[0] * W[j] + p[1] * W[4 + j] + p[2] * W[8 + j] + W[12 + j] : p[j];
        for (int j = 0; j < 3; ++j)
        {
            if (!isfinite(q[j]))
                return;
            lo[j] = fminf(lo[j], q[j]), hi[j] = fmaxf(hi[j], q[j]);
        }
    }
    float d2 = 0.0f;
    for (int j = 0; j < 3; ++j)
    {
        float e = c[j] < lo[j] ? lo[j] - c[j] : c[j] > hi[j] ? c[j] - hi[j] : 0.0f;
        d2 += e * e;
    }
    ++g_prime_count[site][1];
    if (d2 > r * r)
        return;
    ++g_prime_count[site][0];
    wr32(g->esp + 4, g_cull_pass);
}
#endif

static void setup_cull_prime(void)
{
#ifdef HAVE_CULL_PRIME
    if (!FFXI_FEATURE_SUN_PRIME)
        return;
    const char* log = getenv("FFXI_PRIMELOG");
    g_prime_log = log && log[0] && log[0] != '0';
    g_cull_pass = gwin_alloc(64);
    if (!g_cull_pass)
        return;
    for (uint32_t i = 0; i < 16; ++i)
        wr32(g_cull_pass + 4 * i, 0);
    float one = 1.0f;
    uint32_t bits;
    memcpy(&bits, &one, 4);
    wr32(g_cull_pass + 0x3c, bits);
    rt_hook_cull_test = cull_test;
    rt_hook_cull_test2 = cull_test;
#else
    rt_log("[recomp] shadows: build %s has no map culling hook; what is behind the camera casts once seen\n", FFXI_BUILD);
#endif
}

/* --- the Mog House --------------------------------------------------------------------------------
 * The zone-in packet (0x00A) says whether the player is in their Mog House: the byte at 0x80 is 1
 * there and 2 elsewhere, on logging in and on zoning alike (the zone id is the city's either way; as
 * a LandSandBoat server sends it). The next zone-in, leaving it, clears it. The graphics back end
 * scales the sun's shadows there (gfx_set_moghouse), which the room's ceiling would otherwise cast
 * over all of it. */
static void moghouse_tap(const uint8_t* p, size_t n)
{
    static int in = -1;
    if (((p[0] | p[1] << 8) & 0x1FF) != 0x00A || n <= 0x80)
        return;
    int now = p[0x80] == 1; /* 1 in it, 2 elsewhere: not merely nonzero */
    if (now != in)
    {
        in = now;
        gfx_set_moghouse(now);
        rt_log("[recomp] %s a Mog House\n", now ? "in" : "out of");
    }
}

/* s, or sx x sy (1.25, 1x1.2); 0 if it is neither */
static int parse_scale(const char* s, float* sx, float* sy)
{
    char* end;
    double a = strtod(s, &end), b = a;
    if (*end == 'x' || *end == ':' || *end == ',')
        b = strtod(end + 1, &end);
    if (*end || !(a >= 0.25 && a <= 4) || !(b >= 0.25 && b <= 4))
        return 0;
    *sx = (float)a, *sy = (float)b;
    return 1;
}

/* w:h or a ratio (16:9, 1.778) as width / height, or off (0); 0 if it is none of these */
static int parse_aspect(const char* s, float* aspect)
{
    if (!strcmp(s, "off"))
        return *aspect = 0.0f, 1;
    char* end;
    double a = strtod(s, &end), b = 1.0;
    if (*end == ':' || *end == 'x' || *end == '/')
        b = strtod(end + 1, &end);
    if (*end || !(a > 0) || !(b > 0) || a / b < 0.5 || a / b > 8)
        return 0;
    *aspect = (float)(a / b);
    return 1;
}

static int g_profile_shims;
static int g_addons_on; /* the addon host (host/addons/): off with FFXI_ADDONS=0 */

/* The player's place for the sun's near shadow map (gfx_set_focus): entity_t.Movement.LocalPosition
 * (+4 in Ashita's SDK), x, height, z, the world's own coordinates. */
/* (the render queue's, through d3d8_host_call: with the d3d8 worker on, a queue call from the game's thread waits for
 * it to finish the frame so far) */
typedef struct FocusWeather
{
    float p[3];
    int has_p, set_weather, weather;
} FocusWeather;
static void focus_weather_set(const void* data)
{
    const FocusWeather* f = (const FocusWeather*)data;
    gfx_set_focus(f->has_p ? f->p : NULL);
    if (f->set_weather)
        gfx_set_weather(f->weather);
}

static void shadow_focus(void)
{
    int32_t pi = xi_game_player_index();
    uint32_t e = pi >= 0 ? xi_game_entity((uint32_t)pi) : 0;
    FocusWeather f;
    memset(&f, 0, sizeof f);
    float* p = f.p;
    f.has_p = e && xi_game_rd(e + 4, p, 3 * sizeof *p) && isfinite(p[0]) && isfinite(p[1]) && isfinite(p[2]);
    /* the weather, from the newer of the zone-in (0x00A, +0x68) and the weather change (0x057, +0x08), as the addon host
     * keeps them (none without it) */
    if (g_addons_on)
    {
        uint8_t b[0x200];
        uint64_t ta = 0, tb = 0;
        size_t na = xi_packet_last(0, 0x00A, b, sizeof b, &ta);
        int w = na > 0x69 ? b[0x68] | b[0x69] << 8 : -1;
        size_t nb = xi_packet_last(0, 0x057, b, sizeof b, &tb);
        if (nb > 0x08 && (!na || tb >= ta))
            w = b[0x08];
        f.set_weather = 1, f.weather = w;
    }
    d3d8_host_call(focus_weather_set, &f, (uint32_t)sizeof f);
}

#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
#include "cachedir.h"
/* An fx setting before the back end reads them (gfx_fx.c's order): fx.txt's line, else FFXI_FX_<KEY>, else def */
static float fx_peek(const char* key, float def)
{
    char name[64], *c;
    snprintf(name, sizeof name, "FFXI_FX_%s", key);
    for (c = name; *c; ++c)
        if (*c >= 'a' && *c <= 'z')
            *c -= 32;
    const char* e = getenv(name);
    float v = e && *e ? (float)atof(e) : def;
    const char* file = getenv("FFXI_FX_FILE");
    char path[1024], dir[900];
    if (file && *file)
        snprintf(path, sizeof path, "%s", file);
    else if (cache_dir(dir, sizeof dir))
        snprintf(path, sizeof path, "%s/fx.txt", dir);
    else
        return v;
    FILE* f = fopen(path, "r");
    if (!f)
        return v;
    char line[256], k[64];
    float fv;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, " %63[a-z_] = %f", k, &fv) == 2 && !strcmp(k, key))
            v = fv;
    fclose(f);
    return v;
}

/* FSR 1 (upscale, on Direct3D 12 and Linux's Vulkan; Metal's MetalFX draws the world smaller itself, and
 * Android's Vulkan and WebGPU have no upscaler yet, so their background is left as it is): the
 * game draws its world into a background of the back buffer's size times upscale_scale, in place of the
 * Background Resolution it has (2048 to 8192 across, drawn larger than the screen and made smaller), and
 * the back end makes it up to the screen through EASU and RCAS where the game puts it there. Read by the
 * game, never saved: with upscale off the next run has the player's own again. */
static void upscale_background(void)
{
    if (fx_peek("upscale", 0.0f) < 0.5f)
        return;
    static const char KEY[] = "HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI";
    uint32_t w = 0, h = 0;
    if (!reg_get_dword(KEY, "0001", &w) || !reg_get_dword(KEY, "0002", &h) || w < 320 || h < 240)
        return;
    float scale = fx_peek("upscale_scale", 0.67f);
    scale = scale < 0.5f ? 0.5f : scale > 1.0f ? 1.0f : scale;
    uint32_t bw = (uint32_t)(w * scale + 0.5f) & ~1u, bh = (uint32_t)(h * scale + 0.5f) & ~1u;
    reg_override_dword(KEY, "0003", bw);
    reg_override_dword(KEY, "0004", bh);
    fprintf(stderr, "[recomp] upscaling: the world drawn at %ux%u and made up to %ux%u (FSR 1)\n", bw, bh, w, h);
}
#endif

#if defined(FFXI_SAVE_USER_DATA) && defined(FFXI_MOBILE)
/* The app going to the background (a phone's home button, the app switcher): the game writes the
 * character's files - cnf.dat's settings, the macros, the item lists - only at logout and shutdown, and
 * Android ends a backgrounded app without either, so what changed since was lost. The same save
 * (logout's, 101acda0: three null-checked saves through globals), once the game runs (its window). */
static void save_user_data(void)
{
    if (!d3d8_window())
        return;
    rt_log("[recomp] to the background: the character's settings and macros saved\n");
    guest_call(FFXI_SAVE_USER_DATA, 0, NULL);
}
#endif

#ifdef FFXI_MOBILE
static void* g_signin_window; /* the window the game takes over: display_fit_start */

/* The game's own soft keyboard (the PS2 client's: ffxi-pc client/systems/soft-keyboard.md) off for
 * good: iOS has its own (chat_keyboard). It opens from the pad button the 26th value of padsin000
 * names (the lobby always, the field with Config option 0xc9 on); that value made none (-1). */
static void soft_keyboard_off(void)
{
    static const char KEY[] = "HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI";
    char v[256], out[256];
    if (!reg_get_string(KEY, "padsin000", v, sizeof v))
        return;
    size_t n = 0;
    int field = 1;
    for (const char* p = v; *p && n + 4 < sizeof out; ++p)
    {
        if (*p == ',')
        {
            if (++field == 26)
            {
                n += (size_t)snprintf(out + n, sizeof out - n, ",-1");
                while (p[1] && p[1] != ',')
                    ++p;
                continue;
            }
        }
        out[n++] = *p;
    }
    out[n] = 0;
    if (field >= 26)
        reg_set_string(KEY, "padsin000", out);
}

/* a tap on the screen while the player types in the chat line: the keyboard away, or back */
static SDL_AtomicInt g_chat_taps;

static bool SDLCALL chat_tap(void* unused, SDL_Event* e)
{
    (void)unused;
    if (e->type == SDL_EVENT_FINGER_UP) /* the keyboard's own keys are not the game's fingers */
        SDL_AddAtomicInt(&g_chat_taps, 1);
    return true;
}

/* iOS's keyboard while the game's chat line is typed in (with a hardware keyboard none shows); off the
 * rest of the time, when it would cover the game. A tap on the game puts it away, the next brings it
 * back; iPad's key that hides it works too, and the next time the line opens it shows again. */
static void chat_keyboard(void)
{
    static int typing, want, set, watching;
    SDL_Window* win = (SDL_Window*)user32_sdl_window(d3d8_window());
    if (!win)
        return;
    if (!watching)
        watching = SDL_AddEventWatch(chat_tap, NULL);
    int taps = SDL_SetAtomicInt(&g_chat_taps, 0);
    int active = SDL_TextInputActive(win) ? 1 : 0;
    if (active != set) /* put away or brought back without us (iPad's key, Return) */
        want = set = active;
    int now = xi_chat_typing();
    if (now != typing)
        typing = now, want = now; /* the line opened (shown) or closed (away) */
    else if (typing && (taps & 1))
        want = !active;
    if (want == active)
        return;
    set = want;
    if (want)
    {
        /* the chat line, at the foot of the game, as the text input area: while iOS's keyboard is up,
         * SDL slides the view up just far enough to keep it above the keyboard, with 12 points to spare */
        SDL_Rect safe, line;
        if (SDL_GetWindowSafeArea(win, &safe))
        {
            line = (SDL_Rect){ safe.x, safe.y + safe.h - 32, safe.w, 32 + 12 };
            SDL_SetTextInputArea(win, &line, 0);
        }
        SDL_PropertiesID p = SDL_CreateProperties();
        SDL_SetBooleanProperty(p, SDL_PROP_TEXTINPUT_AUTOCORRECT_BOOLEAN, false);
        SDL_StartTextInputWithProperties(win, p);
        SDL_DestroyProperties(p);
    }
    else
        SDL_StopTextInput(win);
}
#endif

#if defined(__SWITCH__)
/* The Switch's keyboard when the chat line opens (sdl_nx.c: swkbd, over the game until the player is done):
 * what is typed goes into the line, and Enter sends it. Once per opening: cancelled, the line stays open as
 * it is, and the next opening brings the keyboard again. */
static void chat_keyboard(void)
{
    static int typing;
    int now = xi_chat_typing();
    if (now == typing)
        return;
    typing = now;
    if (!now)
        return;
    SDL_Window* win = (SDL_Window*)user32_sdl_window(d3d8_window());
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_StartTextInputWithProperties(win, p);
    SDL_DestroyProperties(p);
}

/* The game drawn at the screen's size: 1280x720 in the hand (not 1920x1080 made smaller: less than half the
 * pixels, for the battery and the frame rate), 1920x1080 on a TV, following a dock or undock as it happens.
 * The menus keep the size they had at the start (the registry's, 960x540 at 2x), the same on either screen.
 * FFXI_SWITCH_DOCK=<w>x<h> draws at that size on a TV instead, fitted to it. FFXI_SWITCH_FIT=0 leaves the size to
 * Config > Display. */
static void switch_screen(int* w, int* h)
{
    const char* e = getenv("FFXI_SWITCH_DOCK");
    int dw = 0, dh = 0;
    if (*h >= 1080 && e && sscanf(e, "%dx%d", &dw, &dh) == 2 && dw >= 640 && dh >= 360 && dw <= *w && dh <= *h)
        *w = dw & ~1, *h = dh & ~1;
}

static int g_switch_menu_w, g_switch_menu_h; /* at the start: the registry's 0037/0038 */
static void switch_fit(void)
{
    static int on = -1, last_w, last_h;
    if (on < 0)
    {
        const char* e = getenv("FFXI_SWITCH_FIT");
        on = !(e && *e == '0');
    }
    SDL_Window* win = on ? (SDL_Window*)user32_sdl_window(d3d8_window()) : NULL;
    int w = 0, h = 0;
    if (!win || !SDL_GetWindowSizeInPixels(win, &w, &h) || (w == last_w && h == last_h))
        return;
    last_w = w, last_h = h;
    switch_screen(&w, &h);
    modern_window_size(w, h, g_switch_menu_w, g_switch_menu_h);
    rt_log("[switch] the game at %dx%d (the screen's, or FFXI_SWITCH_DOCK's), menus %dx%d\n", w, h, g_switch_menu_w, g_switch_menu_h);
}

/* FFXI_FRAMELOG (run.args: --switch-env FFXI_FRAMELOG=1): the frames presented, every 5 seconds, with the
 * longest one (a hitch) */
static void switch_fps(void)
{
    static int on = -1;
    static uint64_t since, last, longest;
    static unsigned frames;
    if (on < 0)
    {
        const char* e = getenv("FFXI_FRAMELOG");
        on = e && *e && *e != '0';
    }
    extern int gfx_gl_prof_take(char* out, size_t n); /* gfx_gl.c: its FFXI_PROFILE line, from the render thread */
    char line[4096]; /* (the render thread's split line runs past 2 KB) */
    if (gfx_gl_prof_take(line, sizeof line))
        rt_log("%s", line);
    if (!on)
        return;
    uint64_t now = rt_monotonic_ns();
    if (last && now - last > longest)
        longest = now - last;
    last = now;
    if (!since)
        since = now;
    ++frames;
    if (now - since >= 5000000000ull)
    {
        rt_log("[switch] %.1f fps, longest frame %.1f ms\n", frames * 1e9 / (double)(now - since), longest * 1e-6);
        since = now, frames = 0, longest = 0;
        /* the C heap (capped, plat_posix.c): what is in use, every 30 seconds */
        static int nth;
        if (nth++ % 6 == 0)
        {
            struct mallinfo mi = mallinfo();
            uint32_t made = 0, idle = 0;
            plat_thread_counts(&made, &idle);
            rt_log("[switch] heap: %.1f MB in use of %.1f MB taken (%.1f MB free in it); pool threads %u (%u idle)\n",
                (double)(size_t)mi.uordblks / 1048576.0, (double)(size_t)mi.arena / 1048576.0,
                (double)(size_t)mi.fordblks / 1048576.0, made, idle);
#if defined(HEAP_SITES)
            extern void heap_sites_report(void); /* platforms/switch/heap_sites.c (XI_SWITCH_HEAP_SITES=1, FFXI_HEAP_SITES=1) */
            heap_sites_report();
#endif
        }
    }
}
#endif

/* host/ui/vicons.c reads the install through the DAT overlays, as the game would */
static char g_vicons_game[1024];

static uint8_t* vicons_read(const char* rel, size_t* size)
{
    char guest[1200], path[1200];
    snprintf(guest, sizeof guest, "%s\\%s", g_vicons_game, rel);
    for (char* c = guest; *c; ++c)
        if (*c == '/')
            *c = '\\';
    if (!vfs_overlay_path(guest, path, sizeof path) && !vfs_host_path(guest, path, sizeof path))
        return NULL;
    return plat_read_file(path, size);
}

static void present_hook(void)
{
#if defined(FFXI_ANDROID_VULKAN)
    benchmark_frame();
#endif
    if (g_profile_shims)
    {
        static uint64_t last;
        uint64_t now = rt_monotonic_ns();
        thunk_prof_thread = plat_thread_id();
        if (!last)
            last = now;
        if (now - last >= 2000000000ull)
            thunk_prof_report(), last = now;
    }
    fix_aspect();
    fix_draw_distance();
    lod_frame();
    scene_frame();
    modern_frame();
    cexi_frame();
    shadow_focus();
    if (g_addons_on)
        addons_frame();
    discord_frame();
    watermark_frame();
#ifdef FFXI_MOBILE
    display_fit_frame();
    chat_keyboard();
    touch_frame(1);
#elif defined(__SWITCH__)
    chat_keyboard();
    switch_fit();
    switch_fps();
    extern void switch_clock_frame(void); /* switch_main.c: the loading boost, the CPU's clock */
    switch_clock_frame();
#endif
#if defined(__EMSCRIPTEN__)
    extern void web_frame(void); /* sdl_web.c */
    extern int web_take_resize(int* w, int* h, int* menu_w, int* menu_h);
    web_frame();
    {
        int w, h, mw, mh; /* the page was resized: the game's resolution follows */
        if (web_take_resize(&w, &h, &mw, &mh))
            modern_window_size(w, h, mw, mh);
    }
#endif
    frame60_frame();
    if (!g_fps_global)
        find_fps_global();
    if (g_fps_global == 0xFFFFFFFFu)
    {
        frame_present(0, 0, 0, 0);
        return;
    }
    uint32_t want = g_fps_addon >= 0 ? (uint32_t)g_fps_addon : g_fps_divisor;
    uint32_t object = rd32(g_fps_global);
    if (object && rd32(object + 0x30) != want)
        wr32(object + 0x30, want);
    /* the player's uncapped frame rate keeps the world at its speed (frame.c); an addon's 0
     * (FastCS through a cutscene) is the game's own, and runs fast as it means to. Either way the
     * connection's wait for the server keeps the wall clock's pace (frame_net_wait) */
    frame_present(object && g_fps_addon < 0 && want == 0, object && g_fps_addon < 0 && want < 2 && xi_game_login_status() != 2,
        g_fps_addon < 0 ? g_fps_limit : 0, want == 0);
}

/* A file or folder that comes with host64: beside it, in an app bundle's Resources, or in the
 * source tree host64 was built in (build/host64), at its top or under assets/. ffxi.reg is the
 * base registry (--reg); textures/ the texture packs loaded by default. */
static int bundled_path(const char* argv0, const char* name, char* out, size_t n)
{
    const char *end = argv0, *p;
    for (p = argv0; *p; ++p)
        if (*p == '/' || *p == '\\')
            end = p + 1;
    static const char* const WHERE[] = { "", "../Resources/", "../", "../assets/" };
    for (size_t i = 0; i < sizeof WHERE / sizeof *WHERE; ++i)
    {
        PlatStat st;
        snprintf(out, n, "%.*s%s%s", (int)(end - argv0), argv0, WHERE[i], name);
        if (plat_stat(out, &st))
            return 1;
    }
    return 0;
}

static void report_overlay(const char* name, unsigned files)
{
    rt_log("[recomp] dats: %s, %u files\n", name, files);
}

/* A file the game reads that installs launched without the viewer (private servers) do not have:
 * written to name in --data-dir (else next to the host) and mounted over guest, the game's path
 * to it. The install itself is never written. 0 with a message if it cannot be written. */
static int stand_in(const char* data_dir, const char* argv0, const char* name, const void* bytes, uint32_t n, const char* guest)
{
    char host[760];
    if (data_dir)
        snprintf(host, sizeof host, "%s%c%s", data_dir, plat_path_sep, name);
    else
    {
        const char *dir_end = argv0, *p;
        for (p = argv0; *p; ++p)
            if (*p == '/' || *p == plat_path_sep)
                dir_end = p + 1;
        snprintf(host, sizeof host, "%.*s%s", (int)(dir_end - argv0), argv0, name);
    }
    PlatFile* f = plat_file_open(host, PLAT_WRITE | PLAT_CREATE | PLAT_TRUNCATE);
    int ok = f && plat_file_write(f, bytes, n) == n;
    if (f)
        plat_file_close(f);
    if (!ok)
    {
        fprintf(stderr, "cannot write %s\n", host);
        return 0;
    }
    vfs_mount(guest, host);
    printf("[recomp] %s: none in the install, %s stands in\n", guest, host);
    return 1;
}

#ifndef _WIN32
#include <SDL3/SDL.h>
#include <signal.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#if defined(_WIN32) && !defined(_MSC_VER)
/* mingw-w64 (llvm-mingw's clang): the UCRT writes an unbuffered stderr a character at a time, a
 * system call each - 0.5 ms a line, where MSVC's build buffers each fprintf whole (6 us) - and the
 * game thread's log lines (the profile's, every 2 s) stalled it ~200 ms each time. So stdout and
 * stderr get buffers, emptied every 100 ms: the launcher still sees the log as it is written, and a
 * crash loses at most the last tenth of a second of it. */
static void log_flusher(void* unused)
{
    (void)unused;
    for (;;)
    {
        plat_sleep_ms(100);
        fflush(stdout);
        fflush(stderr);
    }
}
#endif

/* 1 once the game has started (IFFXiEntry::GameStart): what ends after it is a game, not the sign-in
 * screen (switch_main.c goes back to the sign-in screen then) */
int xi_host_game_started;

/* A Windows path in its verbatim form ("\\?\C:\...", "\\?\UNC\server\share\..."), as Rust's
 * canonicalize and Tauri's resource folder give them, made the plain one ("C:\...",
 * "\\server\share\..."), in place. The game sees host paths as its own on Windows, and neither it
 * nor vfs.c knows the verbatim form: vfs_full_path made "\\?\C:\FFXI" into "C:\?\C:\FFXI", where
 * no file is, and GameStart gave up before it opened a window. */
static void plain_windows_path(char* p)
{
    if (strncmp(p, "\\\\?\\", 4) != 0 && strncmp(p, "//?/", 4) != 0)
        return;
    if ((p[4] == 'U' || p[4] == 'u') && (p[5] == 'N' || p[5] == 'n') && (p[6] == 'C' || p[6] == 'c') &&
        (p[7] == '\\' || p[7] == '/'))
        memmove(p + 1, p + 7, strlen(p + 7) + 1); /* "\\?\UNC\server" -> "\\server" */
    else if (((p[4] >= 'A' && p[4] <= 'Z') || (p[4] >= 'a' && p[4] <= 'z')) && p[5] == ':')
        memmove(p, p + 4, strlen(p + 4) + 1); /* "\\?\C:\" -> "C:\" */
}

int main(int argc, char** argv)
{
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--features"))
        {
            print_features();
            return 0;
        }
#ifdef _WIN32
    for (int i = 1; i < argc; ++i)
        plain_windows_path(argv[i]);
#endif
#if defined(_WIN32) && !defined(_MSC_VER)
    setvbuf(stdout, NULL, _IOFBF, 1 << 16);
    setvbuf(stderr, NULL, _IOFBF, 1 << 16);
    plat_thread_start(log_flusher, NULL);
#endif
#ifndef _WIN32
    /* a write to a closed socket (the game's, the sign-in's TLS, Discord's) is an error, not a signal */
    signal(SIGPIPE, SIG_IGN);
#endif
#if defined(__linux__) && !defined(__ANDROID__)
    /* the Wayland app id (X11 class) of the sign-in's and the game's windows, before SDL starts:
     * xi-on-anything.desktop (install.sh, build_posix.py desktop) names its icon; without it docks
     * and switchers see SDL's default, the executable's name, and guess */
    SDL_SetAppMetadata("FINAL FANTASY XI", NULL, XI_APP_ID);
#endif
#ifdef __APPLE__
    /* started from Finder or the Dock (an app bundle, no terminal): the log goes to host64.log
     * beside the sign-in screen's files. stdout stays where it is when it is a pipe: a launcher
     * reads it (--pol-status stdio sends the game's PlayOnline requests there). */
    if (app_bundled() && !isatty(2))
    {
        char* pref = SDL_GetPrefPath("FFXIRecompile", "FFXI");
        if (pref)
        {
            char log[1100];
            snprintf(log, sizeof log, "%shost64.log", pref);
            if (freopen(log, "w", stderr))
                setvbuf(stderr, NULL, _IOLBF, 0);
            struct stat out;
            if (fstat(1, &out) != 0 || !S_ISFIFO(out.st_mode))
                freopen(log, "a", stdout);
            setvbuf(stdout, NULL, _IOLBF, 0);
            SDL_free(pref);
        }
    }
#endif
    static char app_game[1024], app_server[256], app_bg[1100], app_dats[1024], app_val[64];
    const char* game = NULL;
    const char* regs[8];
    unsigned nregs = 0;
    const char* overlay = NULL;
    const char* data_dir = NULL;
    const char* addon_harness = NULL; /* --addon-harness script: addons without the game (host/addons/harness.c) */
    const char* finals[8];
    unsigned nfinals = 0;
    const char* dats[8];
    unsigned ndats = 0;
    const char* packs[8];
    unsigned npacks = 0;
    const char* user_dir = NULL;
    uint32_t game_server = DEFAULT_GAME_SERVER;
    LsbLogin lsb = { 0, 54231, 54230, 54001, NULL, NULL, "", NULL, NULL, NULL };
    int have_session = 0; /* --session: a launcher signed in */
    static char base_reg[1100];
    /* the texture packs that come with the game (assets/textures: the fonts drawn at 4x), after
     * the player's own; FFXI_BUNDLED_TEXTURES=0 leaves them out */
    static char bundled_tex[1100];
    const char* bundled_tex_env = getenv("FFXI_BUNDLED_TEXTURES");
    if ((bundled_tex_env && bundled_tex_env[0] == '0') || !bundled_path(argv[0], "textures", bundled_tex, sizeof bundled_tex))
        bundled_tex[0] = 0;
    const char* server_name = NULL; /* --server as given, for the sign-in screen; with a PlayOnline
                                     * session, a private PlayOnline server the game's hosts go to */
    int nameplates_given = 0, nameplate_scale_given = 0, ui_aspect_given = 0, draw_given = 0, fps_given = 0, lod_given = 0;
    int cexi = CEXI_OFF, cexi_given = 0;
    float ui_aspect = 0.0f;
    for (int i = 1; i + 1 < argc; i += 2)
    {
        if (!strcmp(argv[i], "--game"))
            game = argv[i + 1];
        else if (!strcmp(argv[i], "--reg") && nregs < 8)
            regs[nregs++] = argv[i + 1];
        else if (!strcmp(argv[i], "--reg-overlay"))
            overlay = argv[i + 1];
        else if (!strcmp(argv[i], "--reg-final") && nfinals < 8)
            finals[nfinals++] = argv[i + 1];
        else if (!strcmp(argv[i], "--data-dir"))
            data_dir = argv[i + 1];
        else if (!strcmp(argv[i], "--addon-harness"))
            addon_harness = argv[i + 1];

        else if (!strcmp(argv[i], "--dats") && ndats < 8)
            dats[ndats++] = argv[i + 1];
        else if (!strcmp(argv[i], "--textures") && npacks < 8)
            packs[npacks++] = argv[i + 1];
        else if (!strcmp(argv[i], "--user-dir"))
            user_dir = argv[i + 1];
        else if (!strcmp(argv[i], "--session"))
        {
            uint8_t v[16];
            if (!parse_session(argv[i + 1], v))
            {
                fprintf(stderr, "--session: 16 characters or 32 hex digits\n");
                return 2;
            }
            gamecore_set_session(v);
            have_session = 1;
        }
        else if (!strcmp(argv[i], "--auth"))
        {
            uint8_t block[0x34];
            if (!parse_hex(argv[i + 1], block, sizeof block))
            {
                fprintf(stderr, "--auth: 104 hex digits (the 0x34-byte authCode block)\n");
                return 2;
            }
            gamecore_set_auth_block(block);
        }
        else if (!strcmp(argv[i], "--pol-status"))
        {
            if (strcmp(argv[i + 1], "stdio"))
            {
                fprintf(stderr, "--pol-status: stdio\n");
                return 2;
            }
            GamecoreRequestHost h = { pol_req_stdio_begin, pol_req_stdio_poll, NULL };
            gamecore_set_request_host(&h);
            plat_thread_start(pol_req_stdio_reader, NULL);
            /* the member as the launcher's session keeps it: content table (slot 177), handle table
             * (slot 173), status (slots 189/190/204/206/207) and id (slot 283) */
            const char* contents = getenv("FFXI_POL_CONTENTS");
            static uint8_t table[64 * 0x68];
            if (contents && parse_hex(contents, table, sizeof table))
                gamecore_set_contents(table);
            else if (contents)
                fprintf(stderr, "FFXI_POL_CONTENTS: %u hex digits (64 records of 0x68 bytes)\n", (unsigned)(2 * sizeof table));
            const char* handles = getenv("FFXI_POL_HANDLES");
            static uint8_t htable[64 * 0x28];
            if (handles && parse_hex(handles, htable, sizeof htable))
                gamecore_set_handles(htable);
            else if (handles)
                fprintf(stderr, "FFXI_POL_HANDLES: %u hex digits (64 records of 0x28 bytes)\n", (unsigned)(2 * sizeof htable));
            const char* status = getenv("FFXI_POL_STATUS");
            int st[5];
            unsigned long long id;
            unsigned long long key;
            if (status &&
                sscanf(status, "%d %d %d %d %d %llx %llx", &st[0], &st[1], &st[2], &st[3], &st[4], &id, &key) == 7)
            {
                gamecore_set_presence(st[0], st[1], st[2], st[3], st[4]);
                gamecore_set_member_id((uint64_t)id);
                gamecore_set_member_key((uint64_t)key);
            }
            else if (status)
                fprintf(stderr, "FFXI_POL_STATUS: <handle> <chr> <mode> <openstat> <class> <id hex> <key hex>\n");
            have_session = 1; /* the lobby's session value comes from the game's own request */
        }
        else if (!strcmp(argv[i], "--server") || !strcmp(argv[i], "--lobby"))
        {
            server_name = argv[i + 1];
            if (!net_resolve_ipv4(argv[i + 1], &game_server))
            {
                fprintf(stderr, "%s: cannot resolve %s\n", argv[i], argv[i + 1]);
                return 2;
            }
        }
        else if (!strcmp(argv[i], "--user"))
            lsb.user = argv[i + 1];
        else if (!strcmp(argv[i], "--pass"))
            lsb.password = argv[i + 1];
        else if (!strcmp(argv[i], "--otp"))
            lsb.otp = argv[i + 1];
        else if (!strcmp(argv[i], "--login-token"))
            lsb.login_token = argv[i + 1];
        else if (!strcmp(argv[i], "--trust"))
            lsb.trust = !strcmp(argv[i + 1], "on");
        else if (!strcmp(argv[i], "--loader-version"))
        {
            int v[3];
            if (!lsb_parse_version(argv[i + 1], v))
            {
                fprintf(stderr, "--loader-version: major.minor.patch, the version the server expects (" LSB_LOADER_VERSION " by default)\n");
                return 2;
            }
            lsb.version = argv[i + 1];
        }
        else if (!strcmp(argv[i], "--fps-divisor"))
        {
            long d = strtol(argv[i + 1], NULL, 10);
            if (d < 0 || d > 60)
            {
                fprintf(stderr, "--fps-divisor: 0 (uncapped), 1 (60 fps), 2 (30 fps, as shipped), ...\n");
                return 2;
            }
            g_fps_divisor = (uint32_t)d;
            fps_given = 1;
        }
        else if (!strcmp(argv[i], "--fps-limit"))
        {
            long n = strtol(argv[i + 1], NULL, 10);
            if (n != 0 && (n < 30 || n > 1000))
            {
                fprintf(stderr, "--fps-limit: frames a second while uncapped (--fps-divisor 0), 30 to 1000; 0 none\n");
                return 2;
            }
            if (!frame_supported())
            {
                /* the game's own uncapped pacing would run the world as fast as the frames, unheld */
                fprintf(stderr, "--fps-limit: game build %s cannot run uncapped at the game's speed (tools/version/frame_sites.py)\n",
                    FFXI_BUILD);
                return 2;
            }
            g_fps_limit = (uint32_t)n, g_fps_divisor = 0;
            fps_given = 1;
        }
        else if (!strcmp(argv[i], "--ui-aspect"))
        {
            if (!parse_aspect(argv[i + 1], &ui_aspect))
            {
                fprintf(stderr, "--ui-aspect: a shape as w:h (16:9), a ratio (1.778), or off\n");
                return 2;
            }
            ui_aspect_given = 1;
        }
        else if (!strcmp(argv[i], "--nameplates"))
        {
            if (strcmp(argv[i + 1], "fix") && strcmp(argv[i + 1], "off"))
            {
                fprintf(stderr, "--nameplates: fix (their 4:3 shape in any window) or off (as the game draws them)\n");
                return 2;
            }
            g_nameplate_fix = !strcmp(argv[i + 1], "fix");
            nameplates_given = 1;
        }
        else if (!strcmp(argv[i], "--nameplate-scale"))
        {
            if (!parse_scale(argv[i + 1], &g_nameplate_sx, &g_nameplate_sy))
            {
                fprintf(stderr, "--nameplate-scale: a size from 0.25 to 4 (1.25), or across x down (1x1.2)\n");
                return 2;
            }
            nameplate_scale_given = 1;
        }
        else if (!strcmp(argv[i], "--draw-distance"))
        {
            if (!parse_draw_distance(argv[i + 1], &g_draw_world, &g_draw_entities))
            {
                fprintf(stderr, "--draw-distance: a factor from 0.5 to 20 (1 as the game draws; 3), or world x characters (3x1.5)\n");
                return 2;
            }
            draw_given = 1;
        }
        else if (!strcmp(argv[i], "--lod"))
        {
            if (strcmp(argv[i + 1], "near") && strcmp(argv[i + 1], "game"))
            {
                fprintf(stderr, "--lod: near (the world's most detailed models at every distance) or game (as the game picks)\n");
                return 2;
            }
            g_lod_near = !strcmp(argv[i + 1], "near");
            lod_given = 1;
        }
        else if (!strcmp(argv[i], "--cexi"))
        {
            if ((cexi = cexi_parse(argv[i + 1])) < 0)
            {
                fprintf(stderr, "--cexi: off (as the game ships), items (a CatsEyeXI-style server's custom item and gear ids) or full (and its spells and abilities)\n");
                return 2;
            }
            cexi_given = 1;
        }
        else if (!strcmp(argv[i], "--authport") || !strcmp(argv[i], "--dataport") || !strcmp(argv[i], "--viewport"))
        {
            long port = strtol(argv[i + 1], NULL, 10);
            if (port <= 0 || port > 65535)
            {
                fprintf(stderr, "%s: a port number\n", argv[i]);
                return 2;
            }
            *(argv[i][2] == 'a' ? &lsb.auth_port : argv[i][2] == 'd' ? &lsb.data_port : &lsb.view_port) = (uint16_t)port;
        }
    }
    if (!game && app_default("FFXIGameFolder", app_game, sizeof app_game))
        game = app_game;
    if (!ndats && app_default("FFXIDats", app_dats, sizeof app_dats))
        dats[ndats++] = app_dats;
    if (!ui_aspect_given && app_default("FFXIUIAspect", app_val, sizeof app_val) && !parse_aspect(app_val, &ui_aspect))
        ui_aspect = 0.0f;
    user32_set_ui_aspect(ui_aspect);
    if (!nameplates_given && app_default("FFXINameplates", app_val, sizeof app_val))
        g_nameplate_fix = strcmp(app_val, "off") != 0;
    if (!nameplate_scale_given && app_default("FFXINameplateScale", app_val, sizeof app_val)
        && !parse_scale(app_val, &g_nameplate_sx, &g_nameplate_sy))
        g_nameplate_sx = g_nameplate_sy = 1.0f;
    if (!draw_given && app_default("FFXIDrawDistance", app_val, sizeof app_val)
        && !parse_draw_distance(app_val, &g_draw_world, &g_draw_entities))
        g_draw_world = g_draw_entities = 1.0f;
    if (!lod_given && app_default("FFXILod", app_val, sizeof app_val))
        g_lod_near = !strcmp(app_val, "near");
    if (!cexi_given && app_default("FFXICexi", app_val, sizeof app_val) && (cexi = cexi_parse(app_val)) < 0)
        cexi = CEXI_OFF;
    if (!game)
    {
        fprintf(stderr, "usage: host64 --game <FINAL FANTASY XI folder> [--reg f.reg]... [--reg-overlay f.reg] [--reg-final f.reg]... [--data-dir folder] "
                        "[--server name] [--session V [--auth block] | --user name [--pass p] [--otp code] [--authport n] "
                        "[--dataport n] [--viewport n] [--trust on|off]] [--loader-version a.b.c] [--dats folder]... [--nameplates fix|off] [--nameplate-scale s] [--draw-distance k] [--lod near|game] [--cexi off|items|full]\n");
        return 2;
    }
    if (!lsb.password)
        lsb.password = getenv("FFXI_PASSWORD");
    if (!addon_harness)
        discord_init();
    /* a launcher's PlayOnline session with --server: its PlayOnline server is a private one, and the
     * game's hosts go there too. Taken before the sign-in screen, whose own PlayOnline sign-in is
     * retail's whatever --server says. */
    const int private_pol = have_session && server_name;
    if (!addon_harness && !have_session && !(lsb.user && (lsb.password || lsb.login_token)))
    {
        /* Nothing on the command line signs in: the sign-in screen, in the game's own art. Its
         * window becomes the game's. */
        SigninSetup su = { game, data_dir, server_name, lsb.user,
                           lsb.password, lsb.otp, lsb.auth_port != 54231 ? lsb.auth_port : 0,
                           lsb.data_port != 54230 ? lsb.data_port : 0, lsb.view_port != 54001 ? lsb.view_port : 0 };
        /* an app bundle's first-run defaults (appdefaults.h) */
        su.default_mode = -1, su.default_space = -1;
        su.user_dir = user_dir;
        su.textures = bundled_tex[0] ? bundled_tex : NULL;
        su.loader_version = lsb.version;
        if (app_default("FFXIFullscreenSpace", app_val, sizeof app_val))
            su.default_space = atoi(app_val) != 0;
        if (app_default("FFXIServer", app_server, sizeof app_server))
            su.default_server = app_server;
        if (app_default("FFXIWindowMode", app_val, sizeof app_val))
            su.default_mode = atoi(app_val);
        if (app_default("FFXIResolution", app_val, sizeof app_val))
            sscanf(app_val, "%dx%d", &su.default_w, &su.default_h);
        if (app_default("FFXIMenuResolution", app_val, sizeof app_val))
            sscanf(app_val, "%dx%d", &su.default_menu_w, &su.default_menu_h);
        if (app_default("FFXIBackground", app_val, sizeof app_val) && app_resource(app_val, app_bg, sizeof app_bg))
            su.default_background = app_bg;
        SigninResult sr;
        int r = signin_run(&su, &sr);
        if (r == 0)
            return 0;
        if (r > 0)
        {
            if (sr.method == SIGNIN_POL)
            {
                /* as a launcher's --session and --auth: the game's hosts through DNS, below */
                gamecore_set_session(sr.session);
                gamecore_set_auth_block(sr.auth);
                memset(sr.session, 0, sizeof sr.session);
                have_session = 1;
#ifdef FFXI_POL
                /* the game's own status requests on the session the screen signed in */
                GamecoreRequestHost h = { pol_req_own_begin, pol_req_own_poll, NULL };
                gamecore_set_request_host(&h);
                static uint8_t table[64 * 0x68], htable[64 * 0x28];
                int32_t st[5];
                uint64_t id, key;
                if (signin_pol_state(table, htable, st, &id, &key))
                {
                    gamecore_set_contents(table);
                    gamecore_set_handles(htable);
                    gamecore_set_presence(st[0], st[1], st[2], st[3], st[4]);
                    gamecore_set_member_id(id);
                    gamecore_set_member_key(key);
                }
#endif
            }
            else
                game_server = sr.server;
            user32_adopt_window(sr.window);
#ifdef FFXI_MOBILE
            g_signin_window = sr.window;
#endif
            if (!nfinals)
                finals[nfinals++] = strdup(sr.settings_reg);
            /* its folder for host64's files and the game's saved settings, the bundled registry
             * under them */
            if (!data_dir)
                data_dir = strdup(sr.data_dir);
            if (!overlay)
            {
                char o[1100];
                snprintf(o, sizeof o, "%s%ssaved.reg", data_dir,
                    data_dir[0] && data_dir[strlen(data_dir) - 1] == '/' ? "" : "/");
                overlay = strdup(o);
            }
            if (!nregs && bundled_path(argv[0], "ffxi.reg", base_reg, sizeof base_reg))
                regs[nregs++] = base_reg;
            lsb.user = NULL; /* signed in */
        }
        else if (!lsb.user)
        {
            fprintf(stderr, "no sign-in screen here: --session V, or --user name for a LandSandBoat server\n");
            return 2;
        }
    }
#if defined(FFXI_ANDROID_VULKAN)
    if (benchmark_init() < 0)
        return 1;
#endif
    if (lsb.user)
    {
        /* a LandSandBoat server: sign in before anything is loaded, so a refusal costs nothing */
        char pw[256], err[512];
        if (!lsb.password && lsb.login_token)
            lsb.password = ""; /* the token replaces it */
        if (!lsb.password)
        {
            if (!read_secret("Password: ", pw, sizeof pw))
            {
                fprintf(stderr, "--user: no password (--pass, FFXI_PASSWORD, or a terminal to ask on)\n");
                return 2;
            }
            lsb.password = pw;
        }
        lsb.server = game_server;
        lsb.trust_name = server_name; /* the saved trust token's key; none without --server */
        int ok = lsb_login(&lsb, err, sizeof err);
        memset(pw, 0, sizeof pw);
        if (!ok)
        {
            fprintf(stderr, "sign-in failed: %s\n", err);
            return 1;
        }
    }

    if (!gwin_init())
    {
        fprintf(stderr, "cannot reserve the guest window\n");
        return 1;
    }
    gt_init();
    rt_set_native_handler(thunk_dispatch);
    /* The game sees Windows paths. On Windows they are the host's own; elsewhere the install
     * (FINAL FANTASY XI and the viewer folder, side by side as retail installs them) is mounted
     * where a retail install puts them. */
    char exe[700], path[700], guest_game[700], host_game[700];
    snprintf(host_game, sizeof host_game, "%s", game);
    if (plat_path_sep == '\\')
        plain_windows_path(host_game); /* from the sign-in screen or appdefaults too, not only argv */
    for (size_t n = strlen(host_game); n > 1 && (host_game[n - 1] == '/' || host_game[n - 1] == '\\'); --n)
        host_game[n - 1] = 0;
    if (plat_path_sep == '\\')
        snprintf(guest_game, sizeof guest_game, "%s", host_game);
    else
    {
        char host_viewer[760];
        snprintf(guest_game, sizeof guest_game, "C:\\PlayOnline\\SquareEnix\\FINAL FANTASY XI");
        snprintf(host_viewer, sizeof host_viewer, "%s/../PlayOnlineViewer", host_game);
        vfs_mount(guest_game, host_game);
        vfs_mount("C:\\PlayOnline\\SquareEnix\\PlayOnlineViewer", host_viewer);
    }
    game = guest_game;
    snprintf(exe, sizeof exe, "%s\\..\\PlayOnlineViewer\\pol.exe", game);
    k32_init(game, exe);
    k32_io_init();
    k32_misc_init();
    ole_init();
    user32_init();
    d3d8_init();
    dsound_init();
    dinput_init();
    dinput_xinput_order(FFXI_FEATURE_DINPUT_PAD); /* padsin000's codes on a DirectInput-only client */
    ws2_init();
    /* the game's hosts: the lobby through gamecore's resolver, every other one through
     * gethostbyname. With a PlayOnline session none is redirected: they resolve through DNS, as
     * retail's, unless the launcher named a private PlayOnline server with --server. */
    if (have_session && !private_pol)
    {
        ws2_set_game_server(0);
        gamecore_set_lobby_resolver(ws2_resolve_ipv4);
        rt_log("[recomp] game hosts through DNS (--session)\n");
    }
    else
    {
        ws2_set_game_server(game_server);
        gamecore_set_lobby(game_server);
        rt_log("[recomp] game hosts -> %u.%u.%u.%u\n", game_server >> 24, (game_server >> 16) & 255,
            (game_server >> 8) & 255, game_server & 255);
    }
    /* no sign-in screen and no --reg-final (the Switch, signed in from run.args): the display settings
     * still have the file the sign-in screen keeps, <data dir>/settings.reg, loaded last when it is
     * there; Config > Modern's Display page reads and writes it */
    static char display_reg[1100];
    if (!nfinals && data_dir)
    {
        snprintf(display_reg, sizeof display_reg, "%s%csettings.reg", data_dir, plat_path_sep);
        if (!overlay || strcmp(overlay, display_reg))
            finals[nfinals++] = display_reg;
    }
    reg_init(regs, nregs, overlay);
    for (unsigned i = 0; i < nfinals; ++i)
        reg_load_final(finals[i]);
#if !defined(__APPLE__) && !defined(__ANDROID__) && !defined(__EMSCRIPTEN__)
    upscale_background();
#endif
#ifdef FFXI_MOBILE
#ifdef FFXI_SAVE_USER_DATA
    user32_background_hook = save_user_data;
#endif
    display_fit_start(g_signin_window, data_dir); /* the game's size from the screen, whatever the file says (its UI Scale the player's) */
    soft_keyboard_off();
#elif defined(__SWITCH__)
#if defined(HEAP_SITES)
    {
        extern void heap_sites_start(void); /* platforms/switch/heap_sites.c (XI_SWITCH_HEAP_SITES=1, FFXI_HEAP_SITES=1) */
        heap_sites_start();
    }
#endif
    {
        /* the sizes the game draws at, from ffxi.reg and Config's saved settings (settings.reg) */
        static const char KEY[] = "HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\SquareEnix\\FinalFantasyXI";
        /* The world's background (the game draws its 3D into it, then makes it the screen's size): the
         * screen's size by default, 1280x720 started handheld and 1920x1080 docked (or FFXI_SWITCH_DOCK's), read once at the start
         * (a dock or undock keeps it until the next). Config's smallest is 2048x2048, 4.5 times the handheld's
         * pixels: the stock GPU's whole frame at 60 fps (docs/switch.md). Never saved.
         * FFXI_SWITCH_BG=<w>[x<h>] (run.args) another size; FFXI_SWITCH_BG=config Config's own. */
        uint32_t v[6] = { 0 };
        static const char* const names[6] = { "0001", "0002", "0003", "0004", "0037", "0038" };
        for (int i = 0; i < 6; ++i)
            reg_get_dword(KEY, names[i], &v[i]);
        const char* bg = getenv("FFXI_SWITCH_BG");
        unsigned bw = 0, bh = 0;
        const char* why = "Config's";
        if (bg && *bg && strcmp(bg, "config"))
        {
            if (sscanf(bg, "%ux%u", &bw, &bh) < 2)
                bh = bw;
            why = "FFXI_SWITCH_BG";
        }
        else if (!bg || !*bg)
        {
            int sw = 0, sh = 0; /* sdl_nx.c: the screen, whatever the window */
            SDL_GetWindowSizeInPixels(NULL, &sw, &sh);
            const char* fit = getenv("FFXI_SWITCH_FIT"); /* (a fixed size has no docked one) */
            if (!(fit && *fit == '0'))
                switch_screen(&sw, &sh);
            bw = (unsigned)sw, bh = (unsigned)sh, why = "the screen's";
        }
        if (bw >= 256 && bh >= 256 && bw <= 8192 && bh <= 8192)
        {
            v[2] = bw & ~1u, v[3] = bh & ~1u;
            reg_override_dword(KEY, "0003", v[2]), reg_override_dword(KEY, "0004", v[3]);
        }
        else
            why = "Config's";
        rt_log("[switch] resolution: the game %ux%u, the world (background) %ux%u (%s), the interface %ux%u\n", v[0], v[1],
            v[2], v[3], why, v[4], v[5]);
        g_switch_menu_w = (int)v[4], g_switch_menu_h = (int)v[5]; /* switch_fit keeps them */
    }
#endif
    {
        /* The install folders are where the game is now, whatever the imported registry says (it
         * comes from another machine or folder); the game checks them (FFXI-9001). Retail writes
         * 0001 with a trailing backslash and 1000 without. */
        char p[760];
        snprintf(p, sizeof p, "%s\\", game);
        reg_set_string("HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\InstallFolder", "0001", p);
        snprintf(p, sizeof p, "%s\\..\\PlayOnlineViewer", game);
        char viewer[760];
        if (vfs_full_path(p, viewer, sizeof viewer))
            snprintf(p, sizeof p, "%s", viewer);
        reg_set_string("HKEY_LOCAL_MACHINE\\SOFTWARE\\PlayOnlineUS\\InstallFolder", "1000", p);
    }
    vfs_init(game);
    if (user_dir)
    {
        char guest_user[760];
        snprintf(guest_user, sizeof guest_user, "%s\\USER", game);
#if defined(_WIN32) && !defined(FFXI_UWP)
        /* main's argv is in the ANSI code page and a mount's folder is a UTF-8 host path (vfs.h). Only
         * the mount takes it converted: the sign-in screen opens tig.dat with fopen, which takes the
         * ANSI form. (The Xbox app passes UTF-8.) A folder that does not fit a mount in UTF-8 is longer
         * than MAX_PATH, which host64 cannot open (its arguments lose the \\?\ prefix, plain_windows_path):
         * it is mounted as given and logged. */
        char host_user[VFS_MOUNT_HOST];
        if (plat_win_arg_utf8(user_dir, host_user, sizeof host_user))
            vfs_mount(guest_user, host_user);
        else
        {
            rt_log("[recomp] USER: --user-dir is longer than a Windows path; the game will not find its USER folder\n");
            vfs_mount(guest_user, user_dir);
        }
#else
        vfs_mount(guest_user, user_dir);
#endif
        rt_log("[recomp] USER -> %s\n", user_dir);
    }
    for (unsigned i = 0; i < ndats; ++i)
    {
        /* DAT overlays: files under their ROM*\ and sound*\ folders replace the install's */
        if (!vfs_add_overlay(dats[i], report_overlay))
            rt_log("[recomp] dats: no ROM or sound files in %s\n", dats[i]);
    }
    {
        /* texture packs: --textures, else <data dir>/textures if there is one; then the bundled
         * ones (the first pack with an entry for a texture wins) */
        char def[1100];
        PlatStat st;
        if (!npacks && data_dir)
        {
            snprintf(def, sizeof def, "%s%ctextures", data_dir, plat_path_sep);
            if (plat_stat(def, &st))
                packs[npacks++] = def;
        }
        if (bundled_tex[0] && npacks < sizeof packs / sizeof *packs)
            packs[npacks++] = bundled_tex;
        for (unsigned i = 0; i < npacks; ++i)
            d3d8_texture_pack(packs[i]);
    }
    {
        /* The game reads patch.ver from its folder and will not start without it; the lobby sees
         * the version inside. Without one, one is made for this build's version. */
        char pv[760], guest_pv[760], name[64];
        PlatStat st;
        uint8_t file[0x120];
        snprintf(pv, sizeof pv, "%s%cpatch.ver", host_game, plat_path_sep);
        snprintf(guest_pv, sizeof guest_pv, "%s\\patch.ver", game);
        snprintf(name, sizeof name, "patch.%s.ver", FFXI_VERSION);
        if (!plat_stat(pv, &st) &&
            (!gamecore_make_patch_ver(FFXI_VERSION, file) || !stand_in(data_dir, argv[0], name, file, sizeof file, guest_pv)))
            return 1;
        /* Character creation checks a new name against the viewer's name dictionary, and without
         * one refuses every name itself ("That name is taken", FFXI-3322) and asks the server
         * nothing. Our gamecore lets every name through (gamecore_files.c, 1110): an empty
         * dictionary, its four section sizes 0, will do. */
        static const uint8_t EMPTY_DIC[0x20];
        snprintf(pv, sizeof pv, "%s%c..%cPlayOnlineViewer%cdata%cdic%centryz.dic", host_game, plat_path_sep,
            plat_path_sep, plat_path_sep, plat_path_sep, plat_path_sep);
        snprintf(guest_pv, sizeof guest_pv, "%s\\..\\PlayOnlineViewer\\data\\dic\\entryz.dic", game);
        if (!plat_stat(pv, &st))
            stand_in(data_dir, argv[0], "entryz.dic", EMPTY_DIC, sizeof EMPTY_DIC, guest_pv);
    }
    gamecore_slots_init();
    gamecore_files_init();
    gamecore_presence_init();
    {
        char viewer[700];
        snprintf(viewer, sizeof viewer, "%s\\..\\PlayOnlineViewer", game);
        char full[700];
        if (vfs_full_path(viewer, full, sizeof full))
            gamecore_set_root(full);
    }

    /* the images first, before the heap spreads through the low window */
    snprintf(path, sizeof path, "%s%cFFXiMain.dll", host_game, plat_path_sep);
    if (!pe_load(path))
        return 1;
    snprintf(path, sizeof path, "%s%cFFXi.dll", host_game, plat_path_sep);
    if (!pe_load_module(path, &rt_module_ffxi, FFXI_BASE))
        return 1;
    k32_add_module("FFXi.dll", FFXI_BASE);
    ole_register_class(CLSID_GameMain, rt_image_base);
    ole_register_class(CLSID_FxFileManager, FFXI_BASE);
    ole_register_class(CLSID_FFXiEntry, FFXI_BASE);
    log_features();
    gamecore_init();
    geometry_hooks_init();
    probe_hooks_init();
    d3d8_setup();
    d3d8_set_present_hook(present_hook);
    ModernSetup ms = { game, data_dir, &g_fps_divisor, fps_given, ui_aspect_given, nfinals ? finals[nfinals - 1] : NULL,
        &g_nameplate_fix, &g_nameplate_sx, &g_nameplate_sy, nameplates_given || nameplate_scale_given, fps_chosen, &g_fps_limit };
    modern_init(&ms);
    /* status icons drawn from vectors (host/ui/vicons.c); FFXI_VECTOR_ICONS=0 keeps the game's */
    if (!getenv("FFXI_VECTOR_ICONS") || strcmp(getenv("FFXI_VECTOR_ICONS"), "0"))
    {
        snprintf(g_vicons_game, sizeof g_vicons_game, "%s", game);
        vicons_init(vicons_read);
        d3d8_set_texture_source(vicons_texture);
    }
    setup_nameplates();
    setup_water();
    setup_lod();
    ps2fix_setup();
    texload_setup();
    texcache_setup(data_dir);
    scene_setup();
    frame_setup();
    setup_cull_prime();
    cexi_init(cexi, game);
    addons_packet_tap(moghouse_tap);
    {
        /* the addon host: Ashita v4 and Windower 4 Lua addons, and our own (docs/addons.md) */
        const char* off = getenv("FFXI_ADDONS");
        if (!off || strcmp(off, "0"))
        {
            const char* where = data_dir;
#ifndef _WIN32
            char* pref = NULL;
            if (!where)
                where = pref = SDL_GetPrefPath("FFXIRecompile", "FFXI");
#endif
            AddonsSetup as = { where ? where : ".", host_game, dats, ndats, fps_field, fps_request };
            addons_init(&as);
            modern_set_addons(addons_menu());
            g_addons_on = 1;
#ifndef _WIN32
            SDL_free(pref);
#endif
        }
        else
        {
            /* Discord's zone names are the addon host's DAT reader's */
            extern void xi_res_setup(const char* game_dir, const char* const* overlays, unsigned n);
            xi_res_setup(host_game, dats, ndats);
        }
    }
    if (getenv("FFXI_PROFILE") && getenv("FFXI_PROFILE")[0] && getenv("FFXI_PROFILE")[0] != '0')
        thunk_timer = gfx_prof_shim, g_profile_shims = 1; /* the profile splits the game's time into its code and our API calls */
    dsound_setup();
    dinput_setup();
    if (getenv("FFXI_RECOMP_MISSING"))
        thunk_report_missing();

    /* both CRTs, as the Windows loader would run them */
    uint32_t attach[3] = { rt_image_base, 1, 0 };
    if (!guest_call(rt_image_oep, 3, attach))
    {
        fprintf(stderr, "FFXiMain's DllMain failed\n");
        return 1;
    }
    uint32_t attach_ffxi[3] = { FFXI_BASE, 1, 0 };
    if (!guest_call(rt_module_ffxi.oep + *rt_module_ffxi.delta, 3, attach_ffxi))
    {
        fprintf(stderr, "FFXi.dll's DllMain failed\n");
        return 1;
    }

    if (addon_harness)
        return addons_harness(addon_harness);

    /* FFXiEntry, through FFXi.dll's class factory */
    gt_lock();
    uint32_t clsid = guest_bytes(CLSID_FFXiEntry, 16), iid_cf = guest_bytes(IID_IClassFactory, 16),
             iid_entry = guest_bytes(IID_IFFXiEntry, 16), out = gheap_alloc(4, 1);
    gt_unlock();
    uint32_t gco[3] = { clsid, iid_cf, out };
    uint32_t hr = guest_call(pe_export_at(FFXI_BASE, "DllGetClassObject"), 3, gco);
    uint32_t cf = rd32(out);
    if (hr || !cf)
    {
        fprintf(stderr, "FFXi.dll DllGetClassObject(FFXiEntry): %08x\n", hr);
        return 1;
    }
    uint32_t ci[3] = { 0, iid_entry, out };
    hr = com_call(cf, 3, 3, ci);
    uint32_t entry = rd32(out);
    if (hr || !entry)
    {
        fprintf(stderr, "IClassFactory::CreateInstance(IFFXiEntry): %08x\n", hr);
        return 1;
    }

    /* IFFXiEntry::GameStart(pCore, &pFFXiMessage): the game runs inside this call */
    rt_log("[recomp] GameStart\n");
#if defined(_WIN32) || defined(__SWITCH__)
    /* FFXI_SAMPLE=<file>: where this thread's time goes, sampled (tools/debug/sample_report.py) */
    if (getenv("FFXI_SAMPLE") && getenv("FFXI_SAMPLE")[0])
        rt_log("[recomp] sampling the game thread to %s: %s\n", getenv("FFXI_SAMPLE"),
            sampler_start(getenv("FFXI_SAMPLE")) ? "on" : "cannot write it");
#endif
    uint32_t start[2] = { gamecore_object(), out };
    xi_host_game_started = 1;
    hr = com_call(entry, 3, 2, start);
    const char* message = NULL;
    int32_t code = gamecore_exit_code(&message);
    rt_log("[recomp] GameStart returned %08x; exit code %d%s%s\n", hr, code, message && *message ? ", message: " : "",
        message ? message : "");
    /* the game has ended (its /shutdown, the window closing): every addon's unload, where they save their settings */
    int held = gt_holds();
    if (!held)
        gt_lock();
    addons_shutdown();
    if (!held)
        gt_unlock();
    return hr ? 1 : 0;
}
