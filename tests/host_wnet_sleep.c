/* host test: pspurp_wnet's sleep / wake handling (wnet/main.c pw_cb, pw_sleep, wlog holding, pw_stop) with the PSP
 * calls stubbed (tests/stub) and a clock that moves only in sceKernelDelayThread.
 * Regression (Slim 2026-12-12): a POWER slide during a 20 MB WiFi push did not sleep (a joined WLAN keeps the system
 * from suspending), the push died and the link never said hello again. Now: the session ends at the switch, the WLAN
 * goes down, the suspend is asked for again (and once more with the net libraries terminated), and after the wake
 * the WLAN state starts over; nothing is written to the card from the switch until 1.5 s after the wake. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#define _exit wnet_exit_   /* wnet defines _exit for newlib */
#include "../wnet/main.c"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

/* ---- fake PSP ---- */
static unsigned long long clk_us = 5000000;
static struct { unsigned long long at; int flags; } ev[16]; static int nev;
static void at_ms(unsigned ms, int flags) { ev[nev].at = clk_us + ms * 1000ULL; ev[nev].flags = flags; nev++; }
static void run_events(void) {
	for (int i = 0; i < nev; i++) if (ev[i].flags && ev[i].at <= clk_us) { int f = ev[i].flags; ev[i].flags = 0; pw_cb(0, f, NULL); }
}
static int mode;   /* 0: the system sleeps by itself; 1: only after the net libraries are down; 2: never */
static int n_req, n_disc, n_apterm, n_apinit, n_netterm, n_netinit, n_shut, last_shut, n_unreg, last_unreg, netinit_rc;
static int card_writes, writes_in_pw, net_up_libs = 1;
static char logbuf[8192]; static int logn;
unsigned long long wake_at;

int sceKernelDelayThread(SceUInt us) { clk_us += us; run_events(); return 0; }
unsigned sceKernelGetSystemTimeLow(void) { return (unsigned)clk_us; }
u64 sceKernelGetSystemTimeWide(void) { return clk_us; }
int scePowerRequestSuspend(void) {
	n_req++;
	if (mode == 1 && !net_up_libs) { at_ms(100, PSP_POWER_CB_SUSPENDING); at_ms(250, PSP_POWER_CB_RESUMING); at_ms(300, PSP_POWER_CB_RESUME_COMPLETE); }
	return 0;
}
int sceNetApctlDisconnect(void) { n_disc++; return 0; }
int sceNetApctlTerm(void) { n_apterm++; return 0; }
int sceNetApctlInit(int a, int b) { n_apinit++; return 0; }
int sceNetTerm(void) { n_netterm++; net_up_libs = 0; return 0; }
int sceNetInit(int a, int b, int c, int d, int e) { n_netinit++; if (netinit_rc < 0) return netinit_rc; net_up_libs = 1; return 0; }
int sceNetInetTerm(void) { return 0; }
int sceNetInetInit(void) { return 0; }
int sceNetInetShutdown(int s, int h) { n_shut++; last_shut = s; return 0; }
int sceNetInetRecv(int s, void *b, int n, int f) { memset(b, 1, n); return n; }
int sceNetInetSend(int s, const void *b, int n, int f) { return n; }
int sceNetInetGetErrno(void) { return 0; }
int scePowerUnregisterCallback(int slot) { n_unreg++; last_unreg = slot; return 0; }
SceUID sceIoOpen(const char *p, int fl, SceMode m) { return strstr(p, "wnet.log") ? 7 : -1; }
int sceIoWrite(SceUID fd, const void *d, SceSize n) {
	if (fd != 7) return -1;
	card_writes++; if (g_pw) writes_in_pw++;
	if (logn + (int)n < (int)sizeof logbuf) { memcpy(logbuf + logn, d, n); logn += n; logbuf[logn] = 0; }
	return n;
}
int sceIoClose(SceUID fd) { return 0; }
int sceIoRead(SceUID fd, void *b, SceSize n) { return -1; }
int sceRtcGetCurrentClockLocalTime(ScePspDateTime *t) { memset(t, 0, sizeof *t); return 0; }
/* not reached in these paths */
SceUID sceKernelCreateThread(const char *n, SceKernelThreadEntry f, int p, int s, SceUInt a, void *o) { return -1; }
int sceKernelStartThread(SceUID t, SceSize a, void *p) { return -1; }
int sceKernelWaitThreadEnd(SceUID t, SceUInt *to) { return 0; }
int sceKernelDeleteThread(SceUID t) { return 0; }
int sceKernelTerminateDeleteThread(SceUID t) { return 0; }
int sceKernelExitDeleteThread(int s) { return 0; }
int sceKernelSleepThreadCB(void) { return 0; }
SceUID sceKernelCreateCallback(const char *n, SceKernelCallbackFunction f, void *a) { return 11; }
int sceKernelDeleteCallback(SceUID c) { return 0; }
int sceKernelTotalFreeMemSize(void) { return 1 << 20; }
int sceKernelMaxFreeMemSize(void) { return 1 << 20; }
int sceRtcGetCurrentTick(u64 *t) { *t = 0; return 0; }
int sceUtilityLoadNetModule(int m) { return 0; }
int sceUtilityUnloadNetModule(int m) { return 0; }
int sceWlanGetSwitchState(void) { return 1; }
int sceNetInetSocket(int a, int b, int c) { return 9; }
int sceNetInetConnect(int s, const struct sockaddr *a, int l) { return -1; }
int sceNetInetSetsockopt(int s, int a, int b, const void *c, int d) { return 0; }
int sceNetInetClose(int s) { return 0; }
int sceNetApctlConnect(int p) { return 0; }
int sceNetApctlGetState(int *st) { *st = 4; return 0; }
int sceNetApctlGetInfo(int c, union SceNetApctlInfo *i) { return 0; }
int scePowerRegisterCallback(int slot, SceUID cb) { return 5; }
int pspurpLinkNetAttach(int on) { return 0; }
int pspurpLinkNetRx(int ep, const void *buf, int len) { return len; }
int pspurpLinkNetTx(void *buf, int max, int timeout_us) { return -1; }

static void reset(int m) {
	mode = m; nev = 0; n_req = n_disc = n_apterm = n_apinit = n_netterm = n_netinit = n_shut = 0; netinit_rc = 0;
	card_writes = writes_in_pw = 0; logn = 0; logbuf[0] = 0; net_up_libs = 1; g_last[0] = 0;
}
static int up_word;

int main(void)
{
	g_up = &up_word;

	/* battery level callbacks are not sleeps */
	reset(0);
	pw_cb(0, 0x000000CE, NULL);
	CHECK(!g_pw && g_pw_evn == 0, "battery event ignored");

	/* A: POWER switch during a session, the system sleeps by itself */
	reset(0);
	up_word = 1; g_sock = 9;
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	CHECK(g_pw == 1, "switch -> g_pw");
	CHECK(up_word == 0, "launcher told: link down");
	CHECK(n_shut == 1 && last_shut == 9, "socket shut at the switch");
	{ unsigned char b[8]; CHECK(full(9, b, 8, 0) == -1, "full() gives up while a sleep runs"); }
	wlog("end: rx loop left (sleep)");
	CHECK(card_writes == 0, "no card write while the sleep runs");
	g_sock = -1;
	at_ms(300, PSP_POWER_CB_SUSPENDING); at_ms(320, PSP_POWER_CB_RESUMING); at_ms(400, PSP_POWER_CB_RESUME_COMPLETE);
	unsigned long long t0 = clk_us;
	CHECK(pw_sleep() == 0, "A returns 0");
	CHECK(clk_us - t0 >= 1900000 && clk_us - t0 < 2100000, "A: back 1.5 s after the wake (%llu ms)", (clk_us - t0) / 1000);
	CHECK(n_disc == 1 && n_req == 0 && n_netterm == 0, "A: WLAN down, no extra request (%d %d %d)", n_disc, n_req, n_netterm);
	CHECK(n_apterm == 1 && n_apinit == 1, "A: apctl starts over after the wake");
	CHECK(!g_pw && writes_in_pw == 0, "A: card quiet during the sleep");
	char *h = strstr(logbuf, "end: rx loop left (sleep)"), *w = strstr(logbuf, "sleep: woke");
	CHECK(h && w && h < w, "A: held line written first, then the summary:\n%s", logbuf);
	CHECK(strstr(logbuf, "power: flags 80000000 at +0 ms") && strstr(logbuf, "power: flags 00040000 at +400 ms"), "A: events logged:\n%s", logbuf);

	/* A2: HW order (Slim 2026-12-12): SUSPENDING 184 ms after the switch, the thread still runs ~2 s before the
	 * system stops it: no second suspend request into a suspend that is under way */
	reset(0);
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	at_ms(184, PSP_POWER_CB_SUSPENDING); at_ms(2200, PSP_POWER_CB_RESUMING); at_ms(2490, PSP_POWER_CB_RESUME_COMPLETE);
	CHECK(pw_sleep() == 0 && n_req == 0 && n_netterm == 0, "A2: no request during a suspend (%d %d)", n_req, n_netterm);
	CHECK(strstr(logbuf, "sleep: woke"), "A2 log:\n%s", logbuf);
	/* a suspend that starts but never completes: back after 30 s, not forever */
	reset(2);
	pw_cb(0, PSP_POWER_CB_SUSPENDING, NULL);
	t0 = clk_us;
	CHECK(pw_sleep() == 0 && n_req == 0 && clk_us - t0 >= 30000000 && clk_us - t0 < 31000000, "A3: gives up after 30 s (%llu ms)", (clk_us - t0) / 1000);

	/* B: the WLAN keeps the system awake until the net libraries are down */
	reset(1);
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	t0 = clk_us;
	CHECK(pw_sleep() == 0, "B returns 0");
	CHECK(n_req == 2 && n_netterm == 1, "B: asked twice, net libraries down (%d %d)", n_req, n_netterm);
	CHECK(n_netinit == 1 && net_up_libs, "B: net libraries back after the wake");
	CHECK(strstr(logbuf, "sleep: woke") && strstr(logbuf, "net libraries terminated: yes"), "B log:\n%s", logbuf);
	CHECK(clk_us - t0 < 7000000, "B: done in %llu ms", (clk_us - t0) / 1000);

	/* C: no sleep ever comes (switch nudged, or something else refuses): back to normal, nothing left held */
	reset(2);
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	t0 = clk_us;
	CHECK(pw_sleep() == 0, "C returns 0");
	CHECK(!g_pw && strstr(logbuf, "no sleep came"), "C log:\n%s", logbuf);
	CHECK(clk_us - t0 >= 9900000 && clk_us - t0 < 10500000, "C: gives up after ~10 s (%llu ms)", (clk_us - t0) / 1000);
	CHECK(n_netinit == 1, "C: net libraries re-initialised");

	/* D: the net libraries do not come back: < 0 after 3 tries (main thread ends instead of spinning) */
	reset(2); netinit_rc = -5;
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	CHECK(pw_sleep() == -1 && n_netinit == 3, "D: gives up after 3 re-inits (%d)", n_netinit);

	/* E: a stop during the wait ends it at once */
	reset(2);
	pw_cb(0, PSP_POWER_CB_POWER_SWITCH, NULL);
	g_stop = 1;
	CHECK(pw_sleep() == 0 && !g_pw, "E: stop ends the wait");
	g_stop = 0;

	/* F: module_stop / LoadExec leave no callback into unloaded code */
	g_pw_slot = 5; g_main = -1;
	CHECK(module_stop(0, NULL) == 0 && n_unreg == 1 && last_unreg == 5 && g_pw_slot == -1, "F: module_stop unregisters slot 5");
	g_stop = 0; g_pw_slot = 6; g_main = -1;
	module_reboot_before(0, NULL);   /* g_main < 0: nothing to stop */
	pw_stop();
	CHECK(n_unreg == 2 && last_unreg == 6, "F: pw_stop idempotent path");

	/* G: the main thread ends by itself (here: no wifi.key) -> phase 4, so the launcher restarts wnet (2026-12-19:
	 * a wnet that had ended stayed loaded and the dev run had no WiFi until PSPURP restarted); a stop -> no 4 */
	{
		static int ph;
		g_ph = &ph; g_stop = 0; ph = 2; up_word = 1; reset(0);
		main_thread(0, NULL);
		CHECK(ph == 4 && up_word == 0, "G: ended by itself -> phase 4, link down (ph %d up %d)", ph, up_word);
		CHECK(strstr(logbuf, "ended by itself") != NULL, "G: logged");
		ph = 2; g_stop = 1;
		main_thread(0, NULL);
		CHECK(ph != 4, "G: a requested stop is not 'ended' (ph %d)", ph);
		g_stop = 0; g_ph = NULL;
	}

	printf(fails ? "host_wnet_sleep: %d FAILED\n" : "host_wnet_sleep: ok\n", fails);
	return fails != 0;
}
