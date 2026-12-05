/*
 * The addon host's core: addons, their Lua states, events, errors and
 * crash guards.
 *
 * Each addon gets one LuaJIT state, set up in this order:
 * 1. The standard libraries and LuaJIT's.
 * 2. The native xi table (lua_xi.c).
 * 3. xi.lua: events, tasks, print. It returns the hooks table the host
 *    calls.
 * 4. The kind's compatibility layer (ashita.lua, windower.lua).
 * 5. The addon's own file.
 *
 * Every entry into Lua is on a thread holding the guest lock, with the
 * lock's safepoint yields off (gt_noyield). No other guest thread can
 * reach an addon while one runs, so the states need no lock of their own.
 * Lua never calls the game in a way that raises events at once: chat
 * lines and commands from Lua are queued. So dispatch never nests into a
 * running state, except through the command path, which is handled as a
 * nested call on the same state.
 *
 * A signal guard around each call catches a native fault inside an addon,
 * such as an ffi access out of bounds. The addon is marked dead and its
 * state abandoned, never closed, since it may be corrupt. The game
 * carries on.
 */
#include <ctype.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "build.h"
#include "host.h"
#include "addons.h"
#include "gui_lua.h"
#include "../../runtime/portable/winapi/d3d8.h"
#include "gthread.h"
#include "gwin.h"
#include "plat.h"
#include "../modern.h"

#ifndef ARRAY_SIZE
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#endif

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

#if defined(_WIN32)
#include <windows.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

const char *const xi_kind_name[XI_KINDS] = { "xi", "ashita", "windower" };

/* --- logging -------------------------------------------------------------- */

void xi_log(const char *fmt, ...)
{
	char line[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	size_t n = strlen(line);
	rt_log("[addons] %s%s", line, n && line[n - 1] == '\n' ? "" : "\n");
}

void xi_log_once(const char *key, const char *fmt, ...)
{
	static uint64_t seen[4096];
	uint64_t h = 1469598103934665603ull;
	for (const unsigned char *p = (const unsigned char *)key; *p; ++p)
		h = (h ^ *p) * 1099511628211ull;
	h |= 1;
	for (unsigned i = (unsigned)h & 4095, n = 0; n < 4096;
	     i = (i + 1) & 4095, ++n) {
		if (seen[i] == h)
			return;
		if (!seen[i]) {
			seen[i] = h;
			break;
		}
	}
	char line[2048];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	xi_log("%s", line);
}

/* --- guest memory --------------------------------------------------------- */

int xi_mapped(uint32_t a, uint32_t n)
{
	if (a < 0x10000u || (uint64_t)a + n > 0xFFF00000ull)
		return 0;
	if (!n)
		return 1;
	for (uint32_t p = a & ~0xFFFu, end = a + n - 1;; p += 0x1000) {
		if (!gwin_is_committed(p))
			return 0;
		if (p >= (end & ~0xFFFu))
			break;
	}
	return 1;
}

uint32_t xi_guest_addr(double v, int *ok)
{
	if (ok)
		*ok = 1;
	if (v >= 0 && v < 4294967296.0)
		return (uint32_t)v;
	double base = (double)(uintptr_t)rt_guest_base;
	if (v >= base && v < base + 4294967296.0)
		return (uint32_t)(v - base);
	if (ok)
		*ok = 0;
	return 0;
}

double xi_host_addr(uint32_t guest)
{
	return guest ? (double)(uintptr_t)(rt_guest_base + guest) : 0.0;
}

void xi_image(uint32_t *base, uint32_t *size, uint32_t *text,
	      uint32_t *text_size)
{
	if (base)
		*base = rt_image_lo;
	if (size)
		*size = rt_image_hi - rt_image_lo;
	if (text)
		*text = rt_image_lo + rt_image_text_rva;
	if (text_size)
		*text_size = rt_image_text_size;
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	c = tolower(c);
	return c >= 'a' && c <= 'f' ? c - 'a' + 10 : -1;
}

/*
 * Scans whose match lies in the image's headers or code are cached.
 * Addons scan every frame (hgather's moon phase and weather, rest's menu
 * check), a few MB each time.
 *
 * The cache stays valid because:
 * - The code changes only by a code patch. xi_code_changes counts a write
 *   through xi.memory at once, and any other store when the watcher next
 *   looks, once a second.
 * - The headers are compared with a copy taken at the first scan.
 * - The bytes at the match are checked again on every hit.
 *
 * A scan that fails or matches in data is never cached. Nor is any scan
 * while the code isn't watched.
 */
typedef struct FindEntry {
	uint32_t start, size, count, at, changes;
	int32_t offset;
	char pattern[128];
} FindEntry;
static FindEntry g_finds[64];
static unsigned g_find_next;
static uint8_t *
	g_headers; /* the image's headers, [base, text), as at the first scan */
static uint32_t g_headers_size;

/*
 * Whether the image's headers, which precede the code, are as they were
 * at the first scan.
 */
static int headers_same(uint32_t base, uint32_t text)
{
	if (!g_headers) {
		if (text <= base || !xi_mapped(base, text - base) ||
		    !(g_headers = (uint8_t *)malloc(text - base)))
			return 0;
		g_headers_size = text - base;
		memcpy(g_headers, GUEST_PTR(base), g_headers_size);
	}
	return g_headers_size == text - base &&
	       !memcmp(g_headers, GUEST_PTR(base), g_headers_size);
}

uint32_t xi_find_pattern(uint32_t start, uint32_t size, const char *pattern,
			 int32_t offset, uint32_t count)
{
	uint8_t want[512], any[512];
	size_t n = 0;
	for (const char *p = pattern; *p && n < sizeof want;) {
		if (*p == ' ' || *p == '\t') {
			++p;
			continue;
		}
		if (p[0] == '?') {
			any[n] = 1, want[n++] = 0;
			p += p[1] == '?' ? 2 : 1;
			continue;
		}
		int h = hexval(p[0]), l = p[1] ? hexval(p[1]) : -1;
		if (h < 0 || l < 0)
			return 0;
		any[n] = 0, want[n++] = (uint8_t)(h << 4 | l);
		p += 2;
	}
	if (!n || size < n)
		return 0;
	const uint8_t *mem = GUEST_PTR(start);
	uint32_t base, image_size, text, text_size;
	xi_image(&base, &image_size, &text, &text_size);
	/*
	 * Only inside the image, which stays mapped, so a hit can skip
	 * xi_mapped's walk over its pages.
	 */
	int cacheable = strlen(pattern) < sizeof g_finds[0].pattern &&
			start >= base &&
			(uint64_t)start + size <= (uint64_t)base + image_size &&
			xi_code_watched() &&
			(start >= text || headers_same(base, text));
	for (unsigned e = 0; cacheable && e < sizeof g_finds / sizeof *g_finds;
	     ++e) {
		FindEntry *f = &g_finds[e];
		if (f->at && f->start == start && f->size == size &&
		    f->offset == offset && f->count == count &&
		    f->changes == xi_code_changes() &&
		    !strcmp(f->pattern, pattern)) {
			size_t k = 0;
			while (k < n &&
			       (any[k] || mem[f->at - start + k] == want[k]))
				++k;
			if (k == n)
				return f->at + (uint32_t)offset;
			f->at = 0;
			break;
		}
	}
	if (!xi_mapped(start, size))
		return 0;
	/*
	 * Find candidates by the first byte that isn't a wildcard (memchr),
	 * then compare the rest at each.
	 */
	uint32_t nth = count;
	size_t lead = 0;
	while (lead < n && any[lead])
		++lead;
	for (uint32_t i = 0; i + n <= size; ++i) {
		if (lead < n) {
			const uint8_t *c = (const uint8_t *)memchr(
				mem + i + lead, want[lead], size - n - i + 1);
			if (!c)
				break;
			i = (uint32_t)(c - mem - lead);
		}
		size_t k = 0;
		while (k < n && (any[k] || mem[i + k] == want[k]))
			++k;
		if (k == n && count-- == 0) {
			uint32_t at = start + i;
			if (cacheable && at + n <= text + text_size) {
				FindEntry *f = &g_finds[g_find_next++ %
							(sizeof g_finds /
							 sizeof *g_finds)];
				f->start = start, f->size = size,
				f->offset = offset, f->count = nth;
				f->at = at, f->changes = xi_code_changes();
				snprintf(f->pattern, sizeof f->pattern, "%s",
					 pattern);
			}
			return at + (uint32_t)offset;
		}
	}
	return 0;
}

/* --- paths ---------------------------------------------------------------- */

static char g_data_dir[1024], g_game_dir[1024], g_kind_root[XI_KINDS][1100];

const char *xi_data_dir(void)
{
	return g_data_dir;
}
const char *xi_game_dir(void)
{
	return g_game_dir;
}
const char *xi_kind_root(int kind)
{
	return kind >= 0 && kind < XI_KINDS ? g_kind_root[kind] : g_data_dir;
}

static void with_slash(char *s, size_t n)
{
	size_t l = strlen(s);
	if (l && s[l - 1] != '/' && l + 1 < n)
		s[l] = '/', s[l + 1] = 0;
}

static void make_dirs(const char *path)
{
	char p[1100];
	snprintf(p, sizeof p, "%s", path);
	for (char *c = p + 1; *c; ++c)
		if (*c == '/') {
			*c = 0;
			plat_mkdir(p);
			*c = '/';
		}
	plat_mkdir(p);
}

#if !defined(_WIN32)
/*
 * Looks up, without case, one path component that doesn't exist as
 * written in its folder.
 */
static int fix_case(char *path, size_t start)
{
	struct stat st;
	if (!stat(path, &st))
		return 1;
	char *slash = strrchr(path, '/');
	if (!slash || (size_t)(slash - path) < start)
		return 0;
	*slash = 0;
	int parent_ok = fix_case(path, start);
	*slash = '/';
	if (!parent_ok)
		return 0;
	*slash = 0;
	DIR *d = opendir(path[0] ? path : "/");
	*slash = '/';
	if (!d)
		return 0;
	struct dirent *e;
	int found = 0;
	while ((e = readdir(d)))
		if (!strcasecmp(e->d_name, slash + 1)) {
			memcpy(slash + 1, e->d_name, strlen(e->d_name));
			found = 1;
			break;
		}
	closedir(d);
	return found;
}
#endif

char *xi_host_path(const char *in, char *out, size_t n)
{
	if (!n)
		return out;
	{
		/*
		 * C:\Windows\Fonts\<file> maps to a font of this system's
		 * that stands in for it (gui.cpp).
		 */
		extern int xi_gui_windows_font(const char *file, char *out,
					       size_t n);
		const char *p = in;
		for (; *p; ++p)
			if (!strncasecmp(p, "windows\\fonts\\", 14) ||
			    !strncasecmp(p, "windows/fonts/", 14))
				break;
		if (*p && xi_gui_windows_font(p + 14, out, n))
			return out;
	}
	size_t o = 0;
	const char *p = in;
#if defined(_WIN32)
	/*
	 * Our own paths are Windows paths here. Keep the drive letter and
	 * make every separator a backslash.
	 */
	const char sep = '\\';
#else
	/*
	 * Drop a drive letter an addon put in front of our own paths. They
	 * are never Windows paths here.
	 */
	const char sep = '/';
	if (isalpha((unsigned char)p[0]) && p[1] == ':' &&
	    (p[2] == '\\' || p[2] == '/'))
		p += 2;
#endif
	for (; *p && o + 1 < n; ++p) {
		char c = (*p == '\\' || *p == '/') ? sep : *p;
#if defined(_WIN32)
		/* "\\\\server\\share", "\\\\?\\C:\\": the leading pair stays */
		if (c == sep && o == 1 && out[0] == sep) {
			out[o++] = c;
			continue;
		}
#endif
		if (c == sep && o && out[o - 1] == sep)
			continue; /* "a\\\\b", "dir/" .. "/file" */
		out[o++] = c;
	}
	out[o] = 0;
#if !defined(_WIN32)
	/*
	 * Strip "./" pieces the concatenations leave. Resolve case only
	 * below our own folders.
	 */
	size_t root = strlen(g_data_dir);
	if (!strncmp(out, g_data_dir, root))
		fix_case(out, root ? root - 1 : 0);
#endif
	return out;
}

/* --- addons --------------------------------------------------------------- */

#define MAX_ADDONS 256
static Addon *g_addons[MAX_ADDONS];
static unsigned g_naddons;
/* Lua calls in progress. They nest when an addon runs a command. */
static int g_depth;
static Addon *g_running[64]; /* the addon each depth is running */
static int g_pending_unloads;

unsigned xi_addon_count(void)
{
	return g_naddons;
}
Addon *xi_addon_at(unsigned i)
{
	return i < g_naddons ? g_addons[i] : NULL;
}
Addon *xi_current(void)
{
	return g_depth > 0 ? g_running[g_depth - 1] : NULL;
}

Addon *xi_addon_find(const char *name)
{
	for (unsigned i = 0; i < g_naddons; ++i)
		if (!strcasecmp(g_addons[i]->name, name))
			return g_addons[i];
	return NULL;
}

/* Chat mode for the host's own messages: white on most themes. */
#define XI_CHAT_MODE 207

static void chatf(const char *fmt, ...)
{
	char line[512];
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(line, sizeof line, fmt, ap);
	va_end(ap);
	xi_chat_write(XI_CHAT_MODE, line);
}

void xi_addon_error(Addon *a, const char *where, const char *msg)
{
	uint64_t now = rt_monotonic_ns() / 1000000ull;
	const char *nl = strchr(msg, '\n');
	size_t first = nl ? (size_t)(nl - msg) : strlen(msg);
	xi_log("%s: %s: %s", a ? a->name : "?", where, msg);
	if (!a)
		return;
	/* The chat log gets each distinct first line once while it repeats. */
	if (strncmp(a->err_text, msg, first) ||
	    a->err_text[first < sizeof a->err_text ? first :
						     sizeof a->err_text - 1]) {
		snprintf(a->err_text, sizeof a->err_text, "%.*s", (int)first,
			 msg);
		a->err_repeats = 0;
		char line[400];
		snprintf(line, sizeof line, "[%s] error: %.300s", a->name,
			 a->err_text);
		xi_chat_write(XI_CHAT_MODE, line);
	} else
		a->err_repeats++;
	/*
	 * Errors less than a second apart for 5 s in a row unload the
	 * addon.
	 */
	if (!a->err_since || now - a->err_last > 1000)
		a->err_since = now;
	a->err_last = now;
	if (now - a->err_since >= 5000 && !a->unloading) {
		chatf("[%s] kept failing for 5 seconds; unloaded", a->name);
		xi_addon_unload(a);
	}
}

/* --- the crash guard ------------------------------------------------------ */

#if !defined(_WIN32)
static RT_TLS sigjmp_buf *t_guard;
static RT_TLS volatile int t_fault_sig;
static RT_TLS volatile uintptr_t t_fault_addr;
static struct sigaction g_old_segv, g_old_bus;

static void on_fault(int sig, siginfo_t *si, void *ctx)
{
	sigjmp_buf *jb = t_guard;

	if (jb) {
		t_guard = NULL;
		t_fault_sig = sig;
		t_fault_addr = (uintptr_t)si->si_addr;
		siglongjmp(*jb, 1);
	}
	/*
	 * Not ours. Pass it to whoever had it before, by default a crash
	 * report.
	 */
	struct sigaction *old = sig == SIGBUS ? &g_old_bus : &g_old_segv;
	if (old->sa_flags & SA_SIGINFO)
		old->sa_sigaction(sig, si, ctx);
	else if (old->sa_handler != SIG_DFL && old->sa_handler != SIG_IGN)
		old->sa_handler(sig);
	else {
		sigaction(sig, old, NULL);
		raise(sig);
	}
}

static void guard_install(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	struct sigaction sa;
	memset(&sa, 0, sizeof sa);
	sa.sa_sigaction = on_fault;
	/*
	 * SA_NODEFER leaves SIGSEGV/SIGBUS unblocked across siglongjmp so
	 * guarded_pcall can use sigsetjmp(jb, 0) without a sigprocmask
	 * syscall on every Lua entry.
	 */
	sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
	sigemptyset(&sa.sa_mask);
	sigaction(SIGSEGV, &sa, &g_old_segv);
	sigaction(SIGBUS, &sa, &g_old_bus);
}

static void guard_altstack(void)
{
	/*
	 * A stack overflow in an addon (runaway C recursion through ffi)
	 * needs another stack for the handler to run on.
	 */
	static RT_TLS int done;
	if (done)
		return;
	done = 1;
	stack_t ss;
	ss.ss_size = 256 * 1024;
	ss.ss_sp = malloc(ss.ss_size);
	ss.ss_flags = 0;
	if (ss.ss_sp)
		sigaltstack(&ss, NULL);
}
#elif !defined(_MSC_VER)
/*
 * mingw-w64 (clang) has no __try, so this is the POSIX guard's shape over
 * a vectored handler. A hardware fault while guarded resumes in
 * guard_escape, off the handler, which jumps back to guarded_pcall.
 * LuaJIT's own errors and C++ exceptions pass through, as the MSVC
 * build's __except filter lets them.
 */
static RT_TLS void **t_guard; /* __builtin_setjmp's five words */
static RT_TLS volatile DWORD t_fault_code;

static void guard_escape(void)
{
	__builtin_longjmp(t_guard, 1);
}

static LONG CALLBACK on_fault(EXCEPTION_POINTERS *ep)
{
	DWORD code = ep->ExceptionRecord->ExceptionCode;
	if (!t_guard ||
	    (code & 0xFFFFFF00u) == 0xE24C4A00u /* LuaJIT (lj_err.c) */ ||
	    code == 0xE06D7363u /* C++ */ ||
	    (code & 0xF0000000u) !=
		    0xC0000000u /* not an error: debug output, breakpoints, ... */)
		return EXCEPTION_CONTINUE_SEARCH;
	t_fault_code = code;
	ep->ContextRecord->Rip = (DWORD64)(uintptr_t)guard_escape;
	return EXCEPTION_CONTINUE_EXECUTION;
}

static void guard_install(void)
{
	static int done;
	if (done)
		return;
	done = 1;
	AddVectoredExceptionHandler(1, on_fault);
}
#endif

/*
 * lua_pcall under the crash guard. Returns the pcall status, or -1 when
 * the addon faulted and its state must not be used again.
 */
static int guarded_pcall(Addon *a, lua_State *L, int nargs, int nres,
			 int errfunc)
{
	/*
	 * Guest state the interrupted guest code expects back if a guest
	 * call faults (gthread.h).
	 */
	GtSaved guest;
	gt_save(&guest);
#if !defined(_WIN32)
	sigjmp_buf jb, *saved = t_guard;
	guard_altstack();
	if (sigsetjmp(jb, 0)) {
		t_guard = saved;
		gt_restore(&guest);
		char msg[200];
		snprintf(msg, sizeof msg,
			 "native fault (signal %d at %p): the addon is stopped",
			 t_fault_sig, (void *)t_fault_addr);
		a->dead = 1;
		xi_log("%s: %s", a->name, msg);
		chatf("[%s] crashed in native code and was stopped (the game carries on)",
		      a->name);
		return -1;
	}
	t_guard = &jb;
	int r = lua_pcall(L, nargs, nres, errfunc);
	t_guard = saved;
	return r;
#elif !defined(_MSC_VER)
	void *jb[5], **saved = t_guard;
	if (__builtin_setjmp(jb)) {
		t_guard = saved;
		gt_restore(&guest);
		a->dead = 1;
		xi_log("%s: native fault %08lx: the addon is stopped", a->name,
		       (unsigned long)t_fault_code);
		chatf("[%s] crashed in native code and was stopped (the game carries on)",
		      a->name);
		return -1;
	}
	t_guard = jb;
	int r = lua_pcall(L, nargs, nres, errfunc);
	t_guard = saved;
	return r;
#else
	int r = -1;
	__try {
		r = lua_pcall(L, nargs, nres, errfunc);
	} __except (
		(GetExceptionCode() &
		 0xFFFFFF00u) == 0xE24C4A00u /* LuaJIT's own errors (lj_err.c) */
				|| GetExceptionCode() == 0xE06D7363u /* C++ */
			?
			EXCEPTION_CONTINUE_SEARCH :
			EXCEPTION_EXECUTE_HANDLER) {
		gt_restore(&guest);
		a->dead = 1;
		xi_log("%s: native fault %08x: the addon is stopped", a->name,
		       GetExceptionCode());
		chatf("[%s] crashed in native code and was stopped (the game carries on)",
		      a->name);
		r = -1;
	}
	return r;
#endif
}

static int traceback(lua_State *L)
{
	const char *msg = lua_tostring(L, 1);
	if (!msg)
		msg = lua_isnoneornil(L, 1) ? "error (nil)" :
					      luaL_typename(L, 1);
	luaL_traceback(L, L, msg, 1);
	return 1;
}

int xi_prof_active(void);

/* Registry lightuserdata keys for cached traceback and hook closures. */
static char k_traceback, k_hook_frame, k_hook_raise, k_hook_present,
	k_hook_postrender;

static void push_traceback(lua_State *L)
{
	lua_pushlightuserdata(L, &k_traceback);
	lua_rawget(L, LUA_REGISTRYINDEX);
	if (!lua_isfunction(L, -1)) {
		lua_pop(L, 1);
		lua_pushcfunction(L, traceback);
	}
}

static void cache_hook(lua_State *L, int hooks_ref, const char *name, void *key)
{
	lua_rawgeti(L, LUA_REGISTRYINDEX, hooks_ref);
	lua_getfield(L, -1, name);
	if (lua_isfunction(L, -1)) {
		lua_pushlightuserdata(L, key);
		lua_insert(L, -2);
		lua_rawset(L, LUA_REGISTRYINDEX);
	} else {
		lua_pop(L, 1);
	}
	lua_pop(L, 1);
}

static int push_hook_key(Addon *a, void *key)
{
	lua_pushlightuserdata(a->L, key);
	lua_rawget(a->L, LUA_REGISTRYINDEX);
	if (lua_isfunction(a->L, -1))
		return 1;
	lua_pop(a->L, 1);
	return 0;
}

/*
 * Calls the function under the top nargs values on a's state, protected
 * and guarded. On error the message is reported. Returns 1 on success,
 * with nres results left on the stack.
 */
static int call(Addon *a, int nargs, int nres, const char *where)
{
	lua_State *L = a->L;
	int base = lua_gettop(L) - nargs;

	push_traceback(L);
	lua_insert(L, base);
	if (g_depth >= (int)(sizeof g_running / sizeof *g_running)) {
		lua_settop(L, base - 1);
		xi_addon_error(a, where, "calls nested too deeply");
		return 0;
	}
	g_running[g_depth++] = a;
	if (g_depth == 1)
		gt_noyield(1);
	int prof = xi_prof_active();
	XiProfMark mark;

	if (prof)
		xi_prof_begin(&mark, a);
	int r = guarded_pcall(a, L, nargs, nres, base);

	if (prof)
		xi_prof_end(&mark, a, where);
	if (--g_depth == 0)
		gt_noyield(0);
	if (r == -1)
		return 0; /* dead: the stack is not ours to fix */
	if (r) {
		xi_addon_error(a, where,
			       lua_tostring(L, -1) ? lua_tostring(L, -1) :
						     "error");
		lua_settop(L, base - 1);
		return 0;
	}
	lua_remove(L, base);
	return 1;
}

/* Calls a cached zero-argument hook without lua_insert/lua_remove churn. */
static int call_hook_0(Addon *a, void *key, const char *where)
{
	lua_State *L = a->L;
	int top = lua_gettop(L);
	int base = top + 1;

	push_traceback(L);
	if (!push_hook_key(a, key)) {
		lua_settop(L, top);
		return 0;
	}
	if (g_depth >= (int)ARRAY_SIZE(g_running)) {
		lua_settop(L, top);
		xi_addon_error(a, where, "calls nested too deeply");
		return 0;
	}
	g_running[g_depth++] = a;
	if (g_depth == 1)
		gt_noyield(1);
	int prof = xi_prof_active();
	XiProfMark mark;

	if (prof)
		xi_prof_begin(&mark, a);
	int r = guarded_pcall(a, L, 0, 0, base);

	if (prof)
		xi_prof_end(&mark, a, where);
	if (--g_depth == 0)
		gt_noyield(0);
	if (r == -1)
		return 0;
	if (r) {
		xi_addon_error(a, where,
			       lua_tostring(L, -1) ? lua_tostring(L, -1) :
						     "error");
		lua_settop(L, top);
		return 0;
	}
	lua_settop(L, top);
	return 1;
}

/* Pushes hooks[name] (a function) on a's state; 0 if there is none. */
static int push_hook(Addon *a, const char *name)
{
	lua_rawgeti(a->L, LUA_REGISTRYINDEX, a->hooks);
	lua_getfield(a->L, -1, name);
	lua_remove(a->L, -2);
	if (lua_isfunction(a->L, -1))
		return 1;
	lua_pop(a->L, 1);
	return 0;
}

/*
 * Guesses the API an addon's file is written for from the names it uses.
 * Like vana, it counts identifiers not preceded by a word character or
 * '.'. Returns -1 if undecided.
 */
static int detect_kind(const char *src, size_t n)
{
	static const struct {
		const char *word;
		int kind;
	} W[] = { { "xi.", XI_KIND_XI },
		  { "windower.", XI_KIND_WINDOWER },
		  { "_addon.", XI_KIND_WINDOWER },
		  { "ashita.", XI_KIND_ASHITA },
		  { "AshitaCore", XI_KIND_ASHITA },
		  { "addon.", XI_KIND_ASHITA } };
	unsigned count[XI_KINDS] = { 0 };
	for (size_t i = 0; i < n; ++i) {
		if (i && (isalnum((unsigned char)src[i - 1]) ||
			  src[i - 1] == '_' || src[i - 1] == '.'))
			continue;
		for (unsigned k = 0; k < sizeof W / sizeof *W; ++k) {
			size_t l = strlen(W[k].word);
			if (i + l <= n && !memcmp(src + i, W[k].word, l))
				count[W[k].kind]++;
		}
	}
	if (count[XI_KIND_XI] && !count[XI_KIND_ASHITA] &&
	    !count[XI_KIND_WINDOWER])
		return XI_KIND_XI;
	if (count[XI_KIND_WINDOWER] > count[XI_KIND_ASHITA])
		return XI_KIND_WINDOWER;
	if (count[XI_KIND_ASHITA] > count[XI_KIND_WINDOWER])
		return XI_KIND_ASHITA;
	return -1;
}

static char *read_file(const char *path, size_t *size)
{
	FILE *f = fopen(path, "rb");
	if (!f)
		return NULL;
	fseek(f, 0, SEEK_END);
	long n = ftell(f);
	fseek(f, 0, SEEK_SET);
	char *b = n >= 0 ? (char *)malloc((size_t)n + 1) : NULL;
	if (b && fread(b, 1, (size_t)n, f) != (size_t)n)
		free(b), b = NULL;
	fclose(f);
	if (b)
		b[n] = 0, *size = (size_t)n;
	return b;
}

/* Where an addon of a kind lives: <root>/addons/<name>/<name>.lua */
static int addon_file(int kind, const char *name, char *dir, size_t dn,
		      char *file, size_t fn)
{
	char raw[1200];
	snprintf(raw, sizeof raw, "%saddons/%s/%s.lua", xi_kind_root(kind),
		 name, name);
	xi_host_path(raw, file, fn);
	PlatStat st;
	if (!plat_stat(file, &st))
		return 0;
	snprintf(dir, dn, "%s", file);
	char *slash = strrchr(dir, '/');
	char *back = strrchr(dir, '\\');
	if (back && (!slash || back > slash))
		slash = back;
	if (slash)
		slash[1] = 0;
	return 1;
}

extern int luaopen_socket_core(lua_State *L);
extern int luaopen_mime_core(lua_State *L);
extern int luaopen_lfs(lua_State *L);
extern int luaopen_lsqlite3(lua_State *L);

#if !defined(_WIN32)
/*
 * os.clock as Windows' C runtime gives it: wall time, here counted from
 * the first addon state. Elsewhere C's clock() is the process's CPU time,
 * which runs several times slower than real time in a mostly idle game.
 * Addons that time actions with os.clock, such as LuAshitacast's midcast
 * delays, would wait far longer than they asked.
 */
static uint64_t g_clock_origin;

static int os_clock(lua_State *L)
{
	lua_pushnumber(L, (double)(rt_monotonic_ns() - g_clock_origin) / 1e9);
	return 1;
}

static void wall_os_clock(lua_State *L)
{
	if (!g_clock_origin)
		g_clock_origin = rt_monotonic_ns();
	lua_getglobal(L, "os");
	lua_pushcfunction(L, os_clock);
	lua_setfield(L, -2, "clock");
	lua_pop(L, 1);
}
#endif

static void preload(lua_State *L, const char *name, lua_CFunction f)
{
	lua_getglobal(L, "package");
	lua_getfield(L, -1, "preload");
	lua_pushcfunction(L, f);
	lua_setfield(L, -2, name);
	lua_pop(L, 2);
}

/*
 * Runs an embedded script (host/addons/lua/<name>.lua) with the nargs
 * arguments on the stack. Leaves nres results.
 */
static int run_embedded(Addon *a, const char *name, int nargs, int nres)
{
	size_t n;
	const char *src = xi_embedded(name, &n);
	char chunk[80];
	snprintf(chunk, sizeof chunk, "=[xi %s]", name);
	if (!src || luaL_loadbuffer(a->L, src, n, chunk)) {
		xi_addon_error(a, name,
			       src ? lua_tostring(a->L, -1) :
				     "missing embedded script");
		lua_settop(a->L, 0);
		return 0;
	}
	if (nargs)
		lua_insert(a->L, -1 - nargs);
	return call(a, nargs, nres, name);
}

static void addon_free(Addon *a)
{
	xi_gui_free_owned(a);
	if (a->L && !a->dead) {
		xi_gui_lua_forget_state(a->L);
		lua_close(a->L);
	}
	free(a);
}

static int
	g_builtin; /* xi_addon_load_builtin: the source is embedded (host/addons/lua/<name>.lua) */

int xi_addon_load(const char *name, int kind)
{
	if (!name || !*name || strchr(name, '/') || strchr(name, '\\') ||
	    strstr(name, "..")) {
		chatf("addon: bad name");
		return 0;
	}
	/*
	 * Ashita's and Windower's libraries assume today's client: its
	 * packets, resources and memory. So on older builds only the host's
	 * own built-in addons load (recomp/meta/features.json, addons).
	 */
	if (!FFXI_FEATURE_ADDONS && !g_builtin) {
		static int told;
		if (!told++) {
			xi_log("addons are off for build %s (recomp/meta/features.json): %s is not loaded, nor any after it",
			       FFXI_BUILD, name);
			chatf("addon: addons don't work with this client (build %s)",
			      FFXI_BUILD);
		}
		return 0;
	}
	if (xi_addon_find(name)) {
		chatf("addon: %s is already loaded", name);
		return 0;
	}
	if (g_naddons >= MAX_ADDONS) {
		chatf("addon: too many addons");
		return 0;
	}
	Addon *a = (Addon *)calloc(1, sizeof *a);
	snprintf(a->name, sizeof a->name, "%s", name);
	int found = 0;
	size_t size = 0;
	char *src = NULL;
	if (g_builtin) {
		const char *e = xi_embedded(name, &size);
		if (e && (src = (char *)malloc(size + 1)) != NULL) {
			memcpy(src, e, size);
			src[size] = 0;
			a->kind = XI_KIND_XI, found = 1;
			snprintf(a->dir, sizeof a->dir, "%s",
				 xi_kind_root(XI_KIND_XI));
			snprintf(a->file, sizeof a->file, "%s(built in %s)",
				 xi_kind_root(XI_KIND_XI), name);
		}
	}
	static const int ORDER[] = { XI_KIND_XI, XI_KIND_ASHITA,
				     XI_KIND_WINDOWER };
	for (unsigned i = 0; i < 3 && !found; ++i)
		if (kind < 0 || kind == ORDER[i])
			found = addon_file(ORDER[i], name, a->dir,
					   sizeof a->dir, a->file,
					   sizeof a->file) ?
					(a->kind = ORDER[i], 1) :
					0;
	if (!found) {
		chatf("addon: %s not found (looked in %saddons/, %saddons/, %saddons/)",
		      name, xi_kind_root(0), xi_kind_root(1), xi_kind_root(2));
		free(a);
		return 0;
	}
	if (!src)
		src = read_file(a->file, &size);
	if (!src) {
		chatf("addon: cannot read %s", a->file);
		free(a);
		return 0;
	}
	int detected = detect_kind(src, size);
	if (detected >= 0 && detected != a->kind) {
		xi_log("%s: in the %s folder but written for %s", name,
		       xi_kind_name[a->kind], xi_kind_name[detected]);
		a->kind = detected;
	}

	lua_State *L = luaL_newstate();
	if (!L) {
		free(src);
		free(a);
		return 0;
	}
	a->L = L;
	luaL_openlibs(L);
	lua_pushlightuserdata(L, &k_traceback);
	lua_pushcfunction(L, traceback);
	lua_rawset(L, LUA_REGISTRYINDEX);
#if !defined(_WIN32)
	wall_os_clock(L);
#endif
	preload(L, "socket.core", luaopen_socket_core);
	preload(L, "mime.core", luaopen_mime_core);
	preload(L, "lfs", luaopen_lfs);
	preload(L, "lsqlite3", luaopen_lsqlite3);
	preload(L, "sqlite3", luaopen_lsqlite3); /* Windower's name for it */
	g_addons[g_naddons++] =
		a; /* registered before it runs: its load code may raise events */

	/* xi.lua(native xi, addon info) returns the hooks. */
	xi_lua_open(L, a);
	lua_pushvalue(L, -1);
	lua_setglobal(L, "xi");
	lua_createtable(L, 0, 6);
	lua_pushstring(L, a->name);
	lua_setfield(L, -2, "name");
	lua_pushstring(L, a->dir);
	lua_setfield(L, -2, "path");
	lua_pushstring(L, a->file);
	lua_setfield(L, -2, "file");
	lua_pushstring(L, xi_kind_name[a->kind]);
	lua_setfield(L, -2, "kind");
	lua_pushstring(L, xi_kind_root(a->kind));
	lua_setfield(L, -2, "root");
	lua_pushstring(L, g_data_dir);
	lua_setfield(L, -2, "data_dir");
	int ok = run_embedded(a, "xi", 2, 1) && lua_istable(L, -1);

	if (ok) {
		a->hooks = luaL_ref(L, LUA_REGISTRYINDEX);
		cache_hook(L, a->hooks, "frame", &k_hook_frame);
		cache_hook(L, a->hooks, "raise", &k_hook_raise);
		cache_hook(L, a->hooks, "present", &k_hook_present);
		cache_hook(L, a->hooks, "postrender", &k_hook_postrender);
	}
	if (ok && a->kind != XI_KIND_XI) {
		lua_rawgeti(L, LUA_REGISTRYINDEX, a->hooks);
		ok = run_embedded(a, xi_kind_name[a->kind], 1, 0);
	}
	if (ok && !a->dead) {
		/* Snapshot .text before any addon code can patch it. */
		(void)xi_code_watched();
	}
	if (ok && !a->dead) {
		if (luaL_loadbuffer(L, src, size,
				    lua_pushfstring(L, "@%s", a->file))) {
			xi_addon_error(a, "load", lua_tostring(L, -1));
			ok = 0;
		} else {
			lua_remove(L, -2); /* the chunk name */
			ok = call(a, 0, 0, "load");
		}
	}
	free(src);
	if (ok && !a->dead && push_hook(a, "load"))
		ok = call(a, 0, 0, "load event");
	if (!ok || a->dead) {
		chatf("addon: %s failed to load", name);
		for (unsigned i = 0; i < g_naddons; ++i)
			if (g_addons[i] == a) {
				memmove(&g_addons[i], &g_addons[i + 1],
					(g_naddons - i - 1) * sizeof *g_addons);
				g_naddons--;
				break;
			}
		if (g_depth)
			a->unloading = 1,
			a->dead =
				a->dead; /* freed below regardless: nothing of it is running */
		addon_free(a);
		return 0;
	}
	xi_log("loaded %s (%s) from %s", a->name, xi_kind_name[a->kind],
	       a->file);
	chatf("addon: loaded %s (%s)", a->name, xi_kind_name[a->kind]);
	return 1;
}

int xi_addon_load_builtin(const char *name)
{
	g_builtin = 1;
	int ok = xi_addon_load(name, XI_KIND_XI);
	g_builtin = 0;
	return ok;
}

static void unload_now(Addon *a)
{
	if (!a->dead && a->L && push_hook(a, "unload"))
		call(a, 0, 0, "unload");
	for (unsigned i = 0; i < g_naddons; ++i)
		if (g_addons[i] == a) {
			memmove(&g_addons[i], &g_addons[i + 1],
				(g_naddons - i - 1) * sizeof *g_addons);
			g_naddons--;
			break;
		}
	xi_log("unloaded %s", a->name);
	chatf("addon: unloaded %s", a->name);
	addon_free(a);
}

void xi_addon_unload(Addon *a)
{
	if (!a || a->unloading)
		return;
	a->unloading = 1;
	if (g_depth) {
		g_pending_unloads = 1;
		return;
	}
	unload_now(a);
}

void xi_addon_reload(Addon *a)
{
	char name[64];
	int kind = a->kind;
	snprintf(name, sizeof name, "%s", a->name);
	if (g_depth) {
		/* Unload and load again later, from the frame. */
		a->unloading = 2;
		g_pending_unloads = 1;
		return;
	}
	unload_now(a);
	xi_addon_load(name, kind);
}

static void process_unloads(void)
{
	if (!g_pending_unloads || g_depth)
		return;
	g_pending_unloads = 0;
	for (unsigned i = 0; i < g_naddons;) {
		Addon *a = g_addons[i];
		if (a->unloading) {
			char name[64];
			int kind = a->kind, again = a->unloading == 2;
			snprintf(name, sizeof name, "%s", a->name);
			unload_now(a);
			if (again)
				xi_addon_load(name, kind);
			i = 0;
			continue;
		}
		++i;
	}
}

/* --- events --------------------------------------------------------------- */

static void push_event(lua_State *L, const XiEvent *e)
{
	lua_createtable(L, 0, 16);
	lua_pushstring(L, e->name);
	lua_setfield(L, -2, "name");
	lua_pushinteger(L, e->mode);
	lua_setfield(L, -2, "mode");
	lua_pushboolean(L, e->injected);
	lua_setfield(L, -2, "injected");
	lua_pushboolean(L, e->blocked);
	lua_setfield(L, -2, "blocked");
	if (e->data) {
		lua_pushlstring(L, (const char *)e->data, e->size);
		lua_setfield(L, -2, "data");
	}
	if (e->mod_cap) {
		lua_pushlstring(L, (const char *)e->mod, e->mod_size);
		lua_setfield(L, -2, "modified");
		lua_pushinteger(L, e->mode_mod);
		lua_setfield(L, -2, "mode_modified");
	}
	if (e->chunk) {
		lua_pushlstring(L, (const char *)e->chunk, e->chunk_size);
		lua_setfield(L, -2, "chunk");
	}
	lua_pushinteger(L, e->id);
	lua_setfield(L, -2, "id");
	lua_pushinteger(L, e->sequence);
	lua_setfield(L, -2, "sequence");
	if (e->msg || e->x || e->y || e->delta) {
		lua_pushinteger(L, e->msg);
		lua_setfield(L, -2, "message");
		lua_pushinteger(L, e->x);
		lua_setfield(L, -2, "x");
		lua_pushinteger(L, e->y);
		lua_setfield(L, -2, "y");
		lua_pushinteger(L, e->delta);
		lua_setfield(L, -2, "delta");
	}
	if (e->key || e->vk ||
	    e->down) /* a press of key 0 too (XInput's D-pad up) */
	{
		lua_pushinteger(L, e->key);
		lua_setfield(L, -2, "key");
		lua_pushinteger(L, e->vk);
		lua_setfield(L, -2, "vk");
		lua_pushinteger(L, e->flags);
		lua_setfield(L, -2, "flags");
		lua_pushboolean(L, e->down);
		lua_setfield(L, -2, "down");
	}
}

/* What the addon changed: blocked, the modified buffer, the mode. */
static void pull_event(lua_State *L, int t, XiEvent *e)
{
	lua_getfield(L, t, "blocked");
	if (lua_toboolean(L, -1))
		e->blocked = 1;
	lua_pop(L, 1);
	if (e->mod_cap) {
		size_t n;
		lua_getfield(L, t, "modified");
		const char *s = lua_tolstring(L, -1, &n);
		if (s && (n != e->mod_size || memcmp(s, e->mod, n))) {
			if (n > e->mod_cap) {
				xi_log_once(
					e->name,
					"%s: an addon made the %s longer than the buffer (%zu > %zu); cut",
					xi_current() ? xi_current()->name : "?",
					e->name, n, e->mod_cap);
				n = e->mod_cap;
			}
			memcpy(e->mod, s, n);
			e->mod_size = n;
		}
		lua_pop(L, 1);
		lua_getfield(L, t, "mode_modified");
		if (lua_isnumber(L, -1))
			e->mode_mod = (int)lua_tointeger(L, -1);
		lua_pop(L, 1);
	}
}

/*
 * Whether an addon has a handler for an event. native.listen keeps the
 * list.
 */
static int listens(const Addon *a, const char *name)
{
	if (a->listen_all)
		return 1;
	for (unsigned i = 0; i < a->nlisten; ++i)
		if (a->listen[i][0] == name[0] && !strcmp(a->listen[i], name))
			return 1;
	return 0;
}

int xi_any_listens(const char *name)
{
	for (unsigned int i = 0; i < g_naddons; ++i) {
		const Addon *a = g_addons[i];

		if (!a->dead && !a->unloading && listens(a, name))
			return 1;
	}
	return 0;
}

int xi_any_imgui_listener(void)
{
	for (unsigned int i = 0; i < g_naddons; ++i) {
		const Addon *a = g_addons[i];

		if (!a->dead && !a->unloading && listens(a, "__imgui") &&
		    listens(a, "present"))
			return 1;
	}
	return 0;
}

void xi_listen(Addon *a, const char *name, int on)
{
	unsigned i = 0;
	while (i < a->nlisten && strcmp(a->listen[i], name))
		++i;
	if (on && i == a->nlisten) {
		if (a->nlisten == sizeof a->listen / sizeof a->listen[0] ||
		    strlen(name) >= sizeof a->listen[0])
			a->listen_all = 1;
		else
			snprintf(a->listen[a->nlisten++], sizeof a->listen[0],
				 "%s", name);
	} else if (!on && i < a->nlisten)
		memmove(a->listen[i], a->listen[i + 1],
			(size_t)(--a->nlisten - i) * sizeof a->listen[0]);
}

void xi_raise_kind(XiEvent *e, int kind)
{
	if (!g_naddons)
		return;
	for (unsigned i = 0; i < g_naddons; ++i) {
		Addon *a = g_addons[i];
		if (a->dead || a->unloading || (kind >= 0 && a->kind != kind) ||
		    !listens(a, e->name))
			continue;
		lua_State *L = a->L;
		int top = lua_gettop(L);

		if (!push_hook_key(a, &k_hook_raise))
			continue;
		push_event(L, e);
		lua_pushvalue(L, -1);
		lua_insert(L, top + 1); /* the table kept under the call */
		int drawing = !strcmp(e->name, "present");
		if (drawing)
			xi_gui_addon_begin();
		int prof = xi_prof_active();
		const XiEvent *outer = prof ? xi_prof_event(e) : NULL;
		int ok = call(a, 1, 1, e->name);

		if (prof)
			xi_prof_event(outer);
		if (drawing)
			xi_gui_addon_end(a);
		if (ok) {
			if (lua_toboolean(L, -1))
				e->handled = 1;
			lua_pop(L, 1);
			pull_event(L, top + 1, e);
		}
		if (!a->dead)
			lua_settop(L, top);
	}
	process_unloads();
}

void xi_raise(XiEvent *e)
{
	xi_raise_kind(e, -1);
}

/* --- frame and lifetime --------------------------------------------------- */

static int g_started, g_shut;
int xi_headless;

static uint32_t (*g_fps_field)(void);
static void (*g_fps_request)(int divisor);

void xi_fps_write(uint32_t addr, const uint8_t *bytes, uint32_t n)
{
	uint32_t f = g_fps_field ? g_fps_field() : 0;
	if (f && addr <= f && f + 4 <= addr + n) {
		uint32_t v;
		memcpy(&v, bytes + (f - addr), 4);
		g_fps_request(v > 60 ? 60 : (int)v);
	}
}

void xi_fps_request(int divisor)
{
	if (g_fps_request)
		g_fps_request(divisor);
}

void addons_init(const AddonsSetup *s)
{
	g_fps_field = s->fps_field, g_fps_request = s->fps_request;
	snprintf(g_data_dir, sizeof g_data_dir, "%s",
		 s->data_dir ? s->data_dir : ".");
	with_slash(g_data_dir, sizeof g_data_dir);
	snprintf(g_game_dir, sizeof g_game_dir, "%s",
		 s->game_dir ? s->game_dir : ".");
	with_slash(g_game_dir, sizeof g_game_dir);
	for (int k = 0; k < XI_KINDS; ++k) {
		snprintf(g_kind_root[k], sizeof g_kind_root[k], "%s%s/",
			 g_data_dir, xi_kind_name[k]);
		char p[1200];
		snprintf(p, sizeof p, "%saddons", g_kind_root[k]);
		make_dirs(p);
		snprintf(p, sizeof p, "%sscripts", g_kind_root[k]);
		make_dirs(p);
	}
#if !defined(_MSC_VER)
	guard_install();
#endif
	extern void xi_res_setup(const char *game_dir,
				 const char *const *overlays, unsigned n);
	xi_res_setup(g_game_dir, s->dat_overlays, s->ndat_overlays);
	xi_hooks_init();
	xi_input_init();
	xi_gui_init();
	xi_log("data in %s", g_data_dir);
	/*
	 * The host's addresses go to Lua as numbers, and ffi.cast takes one
	 * below 4 GB for the game's. So host64 and its heap must lie above
	 * 4 GB. On Linux that needs a position-independent executable (#74).
	 */
	void *heap = malloc(16);
	if ((uintptr_t)&g_data_dir < 0x100000000ull ||
	    (heap && (uintptr_t)heap < 0x100000000ull))
		xi_log("host64's memory lies below 4 GB (%p, heap %p): addons take its pointers for the game's, and a "
		       "call through one (a Direct3D device's) faults. Build host64 position-independent",
		       (void *)&g_data_dir, heap);
	free(heap);
}

void addons_frame(void)
{
	if (g_shut)
		return;
	if (!g_started) {
		/*
		 * FFXI_CONTROL=<port> (1 for the default) opens the control
		 * port (lua/control.lua, tools/debug/xi_mcp.py).
		 */
		const char *c = getenv("FFXI_CONTROL");
		if (c && *c && strcmp(c, "0"))
			xi_addon_load_builtin("control");
	}
	g_started = 1;
	xi_prof_frame();
	xi_patch_watch();
	xi_cmd_frame();
	xi_manage_frame();
	xi_hooks_frame();
	for (unsigned i = 0; i < g_naddons; ++i) {
		Addon *a = g_addons[i];

		if (!a->dead && !a->unloading)
			call_hook_0(a, &k_hook_frame, "frame");
	}
	process_unloads();
	/*
	 * The drawing events, inside the overlay's frame: Ashita's
	 * d3d_present, Windower's prerender.
	 */
	uint32_t w = 0, h = 0;
	xi_ui_size(&w, &h);
	if (xi_headless && !w)
		w = 1920, h = 1080;
	if (w && h) {
		xi_gui_begin(w, h);
		xi_frame_draw("present");
		xi_gui_gamepad();
		xi_gui_end();
		xi_frame_draw("postrender");
	}
	xi_prof_frame_end();
}

float xi_ui_scale(void)
{
	return xi_headless ? 1.0f : modern_addon_scale();
}

void xi_ui_size(uint32_t *w, uint32_t *h)
{
	d3d8_backbuffer_size(w, h);
	float s = xi_ui_scale();
	if (*w && *h && s != 1.0f)
		*w = (uint32_t)lroundf((float)*w / s),
		*h = (uint32_t)lroundf((float)*h / s);
}

/* The frame's drawing events, inside the overlay's frame. */
void xi_frame_draw(const char *name)
{
	if (!g_naddons)
		return;
	int present = !strcmp(name, "present");
	void *key = present			? &k_hook_present :
		    !strcmp(name, "postrender") ? &k_hook_postrender :
						  NULL;
	if (!key) {
		XiEvent e;

		memset(&e, 0, sizeof(e));
		e.name = name;
		xi_raise(&e);
		return;
	}
	for (unsigned int i = 0; i < g_naddons; ++i) {
		Addon *a = g_addons[i];

		if (a->dead || a->unloading || !listens(a, name))
			continue;
		if (present)
			xi_gui_addon_begin();
		call_hook_0(a, key, name);
		if (present)
			xi_gui_addon_end(a);
	}
	process_unloads();
}

void addons_shutdown(void)
{
	if (g_shut)
		return;
	g_shut = 1;
	xi_log("shutting down: unloading %u addons", g_naddons);
	while (g_naddons)
		unload_now(g_addons[g_naddons - 1]);
	xi_gui_stop();
}
