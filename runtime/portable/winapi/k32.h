/* KERNEL32 shims (k32.c). game_dir: the FINAL FANTASY XI folder (GetModuleFileNameA on the game
 * module answers <game_dir>\FFXiMain.dll, as retail does); exe_path: what the host process is
 * called, as the guest sees it. */
#pragma once

void k32_init(const char *game_dir, const char *exe_path);
/* A translated module mapped besides FFXiMain (FFXi.dll): GetModuleHandleA, GetModuleFileNameA
 * and GetProcAddress answer for it. */
void k32_add_module(const char *name, uint32_t base);
/* Files, directories, synchronisation, threads, time (k32_io.c). */
void k32_io_init(void);
/* The guest's SetThreadPriority requests so far, by level: IDLE(-15), -2, -1, NORMAL(0), 1, 2,
 * TIME_CRITICAL(15), other (for dsound_report's line; the levels are not applied) */
#define K32_PRIO_LEVELS 8
void k32_thread_priorities(uint32_t out[K32_PRIO_LEVELS]);
void k32_misc_init(void); /* k32_misc.c */

/* The registry (reg.c): .reg files in `reg export` format, loaded in order, then the overlay the
 * game's own changes are saved to (may be NULL: changes stay in memory). */
void reg_init(const char *const *files, unsigned nfiles, const char *overlay);
/* A .reg loaded after the overlay, so its values win over what the game saved (a launcher's settings). */
void reg_load_final(const char *path);
/* ole32 / OLEAUT32 (ole.c): COM plumbing, CoCreateInstance of the translated modules' classes. */
void ole_init(void);
/* A COM class a translated module serves (DllGetClassObject of the module mapped at module_base). */
void ole_register_class(const uint8_t clsid[16], uint32_t module_base);

/*
 * Time spent in ReadFile and the bytes it read, since the start. A frame
 * trace (host/frametrace.c) takes the difference each frame, so a frame
 * that grew while the game loaded files shows it.
 */
struct k32_reads {
	uint64_t ns, bytes;
};
extern struct k32_reads k32_reads;

/* A DWORD value by full path ("HKEY_LOCAL_MACHINE\SOFTWARE\..."), for the host; 1 if found. */
int reg_get_dword(const char *path, const char *name, uint32_t *out);
/* A string value, the same way (NUL-terminated, truncated to n). */
int reg_get_string(const char *path, const char *name, char *out, size_t n);
/* Sets a string value (REG_SZ), creating the key: what the host knows better than the imported file. */
void reg_set_string(const char *path, const char *name, const char *value);
/* Sets a DWORD value, the same way. */
void reg_set_dword(const char *path, const char *name, uint32_t value);
/* A DWORD the game reads in place of the value there, for this run only: never written to the overlay. */
void reg_override_dword(const char *path, const char *name, uint32_t value);
/* The values set so far written to the overlay file, as the game's own changes are: kept for the next run. */
void reg_flush(void);
