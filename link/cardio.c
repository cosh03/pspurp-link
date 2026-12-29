/* Memory Stick write guard for pspurp-link (2026-12-05, "lost free space" hunt; the full story is in pspurp-menu
 * src/cardio.c). Every card write call of the link (linked with --wrap: xfer, shell, logs, crash files) goes
 * through here: never below CARDIO_USER_FLOOR_KB free user / CARDIO_KERNEL_FLOOR_KB free kernel memory, and under
 * the PSPURP card lock that the menu plugin exports (library PspurpCard, found with sctrlHENFindFunction; shared
 * with the launcher), else a local one. Held for one call at a time, never across idle time. The menu holds it
 * while it is open and through a sleep: our writes then wait (xfer: up to CARDIO_WAIT_MS per call). */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspiofilemgr.h>
#include <pspsysmem_kernel.h>
#include "link.h"

void *sctrlHENFindFunction(const char *modname, const char *libname, u32 nid);

#define CARDIO_USER_FLOOR_KB 1024
#define CARDIO_KERNEL_FLOOR_KB 64
#define CARDIO_WAIT_MS 30000
#define CARDIO_ERR_MEM 0x80020190u
#define CARDIO_ERR_BUSY 0x80010010u

static int (*g_lock)(int ms);
static void (*g_unlock)(void);
static unsigned g_look_t;
static SceUID lsema = -1;
static volatile SceUID lowner;
static int ldepth, gtaken;
volatile unsigned cardio_refused_mem, cardio_refused_busy;

static void find_menu(void) {
	if (g_lock) return;
	unsigned t = now_ms();
	if (g_look_t && t - g_look_t < 2000) return;   /* looked a moment ago: not loaded (yet) */
	g_look_t = t | 1;
	int (*l)(int) = (int (*)(int))sctrlHENFindFunction("pspurp_menu", "PspurpCard", 0xECEBE5EA);
	void (*u)(void) = (void (*)(void))sctrlHENFindFunction("pspurp_menu", "PspurpCard", 0xE660E958);
	if (l && u) { g_unlock = u; g_lock = l; }
}
int cardio_shared(void) { find_menu(); return g_lock != 0; }

void cardio_init(void) { if (lsema < 0) lsema = sceKernelCreateSema("PURPLinkCard", 0, 1, 1, NULL); find_menu(); }

int cardio_lock(int ms) {
	SceUID me = sceKernelGetThreadId();
	if (lowner == me) { ldepth++; return 1; }
	if (lsema >= 0) {
		int r;
		if (ms == 0) r = sceKernelPollSema(lsema, 1);
		else if (ms < 0) r = sceKernelWaitSema(lsema, 1, NULL);
		else { SceUInt to = ms * 1000; r = sceKernelWaitSema(lsema, 1, &to); }
		if (r < 0) return 0;
	}
	lowner = me; ldepth = 1; gtaken = 0;
	find_menu();
	if (g_lock) {
		if (!g_lock(ms)) { lowner = 0; ldepth = 0; if (lsema >= 0) sceKernelSignalSema(lsema, 1); return 0; }
		gtaken = 1;
	}
	return 1;
}
void cardio_unlock(void) {
	if (lowner != sceKernelGetThreadId() || ldepth <= 0) return;
	if (--ldepth) return;
	if (gtaken && g_unlock) g_unlock();
	gtaken = 0;
	lowner = 0;
	if (lsema >= 0) sceKernelSignalSema(lsema, 1);
}

unsigned cardio_user_free_kb(void) { return sceKernelPartitionTotalFreeMemSize(2) / 1024; }
unsigned cardio_kernel_free_kb(void) { return sceKernelPartitionTotalFreeMemSize(1) / 1024; }
static int mem_ok(void) { return cardio_user_free_kb() >= CARDIO_USER_FLOOR_KB && cardio_kernel_free_kb() >= CARDIO_KERNEL_FLOOR_KB; }

SceUID __real_sceIoOpen(const char *file, int flags, SceMode mode);
int __real_sceIoClose(SceUID fd);
int __real_sceIoWrite(SceUID fd, const void *data, SceSize size);
int __real_sceIoRemove(const char *file);
int __real_sceIoRename(const char *oldname, const char *newname);
int __real_sceIoMkdir(const char *dir, SceMode mode);
int __real_sceIoRmdir(const char *path);

static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int starts(const char *p, const char *w) { while (*w) if (lc(*p++) != *w++) return 0; return 1; }
static int is_card(const char *p) {
	return p && !starts(p, "host") && !starts(p, "flash") && !starts(p, "disc") && !starts(p, "umd") && !starts(p, "tty");
}
#define NFD 16
static volatile SceUID wfd[NFD];
static void fd_add(SceUID fd) { for (int i = 0; i < NFD; i++) if (!wfd[i]) { wfd[i] = fd; return; } }
static int fd_has(SceUID fd) { if (fd <= 0) return 0; for (int i = 0; i < NFD; i++) if (wfd[i] == fd) return 1; return 0; }
static void fd_del(SceUID fd) { for (int i = 0; i < NFD; i++) if (wfd[i] == fd) wfd[i] = 0; }

int cardio_wait_ms = CARDIO_WAIT_MS;   /* xfer in a game: shorter (the game / its HOME menu may hold the lock long) */
/* low memory: how long a write waits for it to come back before the refusal. In the launcher the free memory dips
 * for moments (WiFi: the net stack's buffers; the HOME menu overlay): a 136 KB push failed 80020190 2 of 5 times on
 * the Slim (2026-12-11). xfer sets 2 s for its sessions in the launcher; in a game a shortage lasts: no wait. */
int cardio_mem_wait_ms;   /* 0 outside xfer sessions: old behaviour for logs, shell, crash files */
unsigned cardio_refused_user_kb, cardio_refused_kernel_kb, cardio_mem_waited;   /* free memory at the last refusal */
static int begin(void) {
	if (!mem_ok()) {
		for (int w = 0; w < cardio_mem_wait_ms && !mem_ok(); w += 50) sceKernelDelayThread(50000);
		if (!mem_ok()) {
			cardio_refused_mem++; cardio_refused_user_kb = cardio_user_free_kb(); cardio_refused_kernel_kb = cardio_kernel_free_kb();
			return (int)CARDIO_ERR_MEM;
		}
		cardio_mem_waited++;
	}
	if (!cardio_lock(cardio_wait_ms)) { cardio_refused_busy++; return (int)CARDIO_ERR_BUSY; }
	return 0;
}
/* xfer's async writes (sceIoWriteAsync, not wrapped): the same guard, held until sceIoWaitAsync; then cardio_unlock */
int cardio_begin(void) { return begin(); }

SceUID __wrap_sceIoOpen(const char *file, int flags, SceMode mode) {
	if (!is_card(file) || !(flags & (PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC | PSP_O_APPEND)))
		return __real_sceIoOpen(file, flags, mode);
	int e = begin();
	if (e) return e;
	SceUID fd = __real_sceIoOpen(file, flags, mode);
	if (fd > 0) fd_add(fd);
	cardio_unlock();
	return fd;
}
int __wrap_sceIoWrite(SceUID fd, const void *data, SceSize size) {
	if (!fd_has(fd)) return __real_sceIoWrite(fd, data, size);
	int e = begin();
	if (e) return e;
	int r = __real_sceIoWrite(fd, data, size);
	cardio_unlock();
	return r;
}
int __wrap_sceIoClose(SceUID fd) {
	if (!fd_has(fd)) return __real_sceIoClose(fd);
	int got = cardio_lock(CARDIO_WAIT_MS);   /* a close must happen: done even without the lock */
	int r = __real_sceIoClose(fd);
	fd_del(fd);
	if (got) cardio_unlock();
	return r;
}
#define GUARD1(call) do { if (!is_card(a)) return call; int e = begin(); if (e) return e; int r = call; cardio_unlock(); return r; } while (0)
int __wrap_sceIoRemove(const char *a) { GUARD1(__real_sceIoRemove(a)); }
int __wrap_sceIoRename(const char *a, const char *b) { GUARD1(__real_sceIoRename(a, b)); }
int __wrap_sceIoMkdir(const char *a, SceMode m) { GUARD1(__real_sceIoMkdir(a, m)); }
int __wrap_sceIoRmdir(const char *a) { GUARD1(__real_sceIoRmdir(a)); }
