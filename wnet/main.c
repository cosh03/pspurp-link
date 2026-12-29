/* pspurp_wnet.prx: the WiFi side of pspurp-link (WIFI.md). User module the launcher starts when the cable is out
 * and link.ini says wifi=1. Joins the WLAN profile, connects to the PC relay (usbhostfs_pc -W) and moves frames
 * between the socket and the kernel link (pspurpLinkNetRx/Tx/Attach). Reconnects after errors with back-off.
 * Log: <dir>/wnet.log (state changes only). argv[1] = folder of link.ini (default ms0:/PSP/GAME/PSPURPLINK),
 * then optional "up=0x<addr>" (an int the launcher reads: 1 while a relay session is attached). */
#include <pspkernel.h>
#include <pspnet.h>
#include <pspnet_inet.h>
#include <pspnet_apctl.h>
#include <psputility.h>
#include <pspwlan.h>
#include <psprtc.h>
#include <psppower.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <string.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include "plw_auth.h"

PSP_MODULE_INFO("PSPURPWNet", 0, 1, 0);
PSP_HEAP_SIZE_KB(16);
void _exit(int st) { sceKernelExitDeleteThread(st); for (;;) ; }   /* newlib abort(): no crt0 in a PRX */

int pspurpLinkNetAttach(int on);
int pspurpLinkNetRx(int ep, const void *buf, int len);
int pspurpLinkNetTx(void *buf, int max, int timeout_us);

static char g_dir[128] = "ms0:/PSP/GAME/PSPURPLINK";
static char g_host[64] = "10.42.0.1";   /* tools/psp/hotspot */
static int g_port = 10150, g_profile = 1, g_debug;
static char g_card[17];
static uint8_t g_key[32];   /* wifi.key (written by the PSPURP app at sync): the relay and the PSP prove it to each other */
static int g_haskey;
static volatile int g_stop, g_sock = -1, g_txrun, g_rxpoll_hard;   /* hard: a receive timeout is an error (handshake) */
static volatile int g_reboot;   /* module_reboot_before: a LoadExec runs (the module manager is locked: no unload) */
static SceUID g_main = -1;
/* argv[2] "up=0x<addr>": an int in the launcher's memory, 1 while a relay session is attached to the link (the
 * launcher then lets its host0: users run: hello, status, remote input; USB has sceUsbGetState for that) */
static volatile int *g_up;
static void set_up(int on) { if (g_up) *g_up = on; }
/* argv "ph=0x<addr>": our phase for the launcher (1 inside sceUtilityLoadNetModule = the module manager is ours, a
 * sceKernelStopModule waits for it; 2 running; 3 tearing down; 4 the main thread ended without a stop request: the
 * launcher unloads and restarts us, 2026-12-19) */
static volatile int *g_ph;
static void set_ph(int ph) { if (g_ph) *g_ph = ph; }
static unsigned char g_rx[32768] __attribute__((aligned(64)));
static unsigned char g_tx[16384 + 4] __attribute__((aligned(64)));
static char g_last[160];

/* ---- sleep / wake (the POWER switch, a suspend request) ----
 * 2026-12-12 Slim, 20 MB WiFi push: the POWER slide froze the PSP for a moment but it never slept, the push died and
 * the link never said hello again (pspurp_link stopped its USB function driver under the live WiFi session: fixed
 * there), and with the WLAN joined scePowerRequestSuspend returned 0 but nothing slept (2026-12-11). So our own power
 * callback ends the session at the switch / suspend, the main thread takes the WLAN down (apctl disconnect, then the
 * net libraries too if still no sleep) and asks for the suspend again; after the wake it rejoins and reconnects (the
 * PC gets a fresh hello). The callback only sets flags and shuts the socket. From the first event until 1.5 s after
 * the wake nothing is written to the card: wlog lines wait in memory (a card write racing the suspend sequence left
 * a PSP blinking, never asleep: pspurp-menu main.c). */
#define PW_DOWN (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY | PSP_POWER_CB_POWER_SWITCH)
static volatile int g_pw;                       /* 1 from a suspend-side power event until the wake settled */
static volatile int g_pw_susp;                  /* a SUSPENDING / STANDBY event came: the system is on its way down */
static volatile unsigned g_pw_t, g_pw_wake_t;   /* ms of the first suspend-side event / of RESUME_COMPLETE */
static volatile unsigned g_pw_ev[8][2], g_pw_evn;   /* flags + ms of the sleep events, logged after the wake */
static SceUID g_pw_th = -1, g_pw_cb = -1;
static volatile int g_pw_slot = -1, g_pw_reg;
static char g_held[1200]; static int g_heldn, g_held_lost;
static unsigned ms_now(void) { return (unsigned)(sceKernelGetSystemTimeWide() / 1000); }

static void wlog(const char *fmt, ...)
{
	char l[150], p[160]; va_list ap; ScePspDateTime t;
	va_start(ap, fmt); vsnprintf(l, sizeof l, fmt, ap); va_end(ap);
	if (!g_debug && !strcmp(l, g_last)) return;   /* the same failure every retry: once */
	snprintf(g_last, sizeof g_last, "%s", l);
	sceRtcGetCurrentClockLocalTime(&t);
	char o[240]; int n = snprintf(o, sizeof o, "%02d:%02d:%02d %s\n", t.hour, t.minute, t.second, l);
	if (n >= (int)sizeof o) n = sizeof o - 1;
	if (g_pw) {   /* sleep under way: no card write, the line waits */
		if (g_heldn + n <= (int)sizeof g_held) { memcpy(g_held + g_heldn, o, n); g_heldn += n; } else g_held_lost++;
		return;
	}
	snprintf(p, sizeof p, "%s/wnet.log", g_dir);
	SceUID f = sceIoOpen(p, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0666);
	if (f >= 0) {
		if (g_heldn) { sceIoWrite(f, g_held, g_heldn); g_heldn = 0; }
		if (g_held_lost) { char x[64]; int m = snprintf(x, sizeof x, "(%d lines lost in the sleep)\n", g_held_lost); sceIoWrite(f, x, m); g_held_lost = 0; }
		sceIoWrite(f, o, n); sceIoClose(f);
	}
}

static int pw_cb(int unknown, int flags, void *arg)
{
	unsigned t = ms_now() | 1;
	if (!(flags & (PW_DOWN | PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE))) return 0;   /* battery level */
	unsigned i = g_pw_evn++;
	if (i < 8) { g_pw_ev[i][0] = flags; g_pw_ev[i][1] = t; }
	if ((flags & PW_DOWN) && !g_pw) {
		g_pw_wake_t = 0; g_pw_t = t; g_pw_susp = 0; g_pw = 1;
		set_up(0);   /* the launcher stops using host0: now */
		int s = g_sock; if (s >= 0) sceNetInetShutdown(s, 2);   /* wakes the rx loop, breaks a connect */
	}
	if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) g_pw_susp = 1;
	if ((flags & PSP_POWER_CB_RESUME_COMPLETE) && g_pw) g_pw_wake_t = t;
	return 0;
}
static int pw_thread(SceSize a, void *p)
{
	g_pw_cb = sceKernelCreateCallback("PURPWNetPower", pw_cb, NULL);
	int r = g_pw_cb >= 0 ? scePowerRegisterCallback(-1, g_pw_cb) : g_pw_cb;
	int slot = r;   /* -1 = any free slot: returns the slot */
	for (int s = 15; g_pw_cb >= 0 && r < 0 && s >= 0; s--) { r = scePowerRegisterCallback(s, g_pw_cb); slot = s; }
	g_pw_reg = r; g_pw_slot = r < 0 ? -1 : slot;
	for (;;) sceKernelSleepThreadCB();   /* the callback runs here */
	return 0;
}
/* module_stop / module_reboot_before: no callback may be left pointing into an unloaded module */
static void pw_stop(void)
{
	if (g_pw_slot >= 0) { scePowerUnregisterCallback(g_pw_slot); g_pw_slot = -1; }
	if (g_pw_th >= 0) { sceKernelTerminateDeleteThread(g_pw_th); g_pw_th = -1; }
	if (g_pw_cb >= 0) { sceKernelDeleteCallback(g_pw_cb); g_pw_cb = -1; }
}

static void read_cfg(void)
{
	char p[160], b[2048]; int n;
	snprintf(p, sizeof p, "%s/link.ini", g_dir);
	SceUID f = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (f >= 0) {
		n = sceIoRead(f, b, sizeof b - 1); sceIoClose(f); b[n > 0 ? n : 0] = 0;
		for (char *l = b; l && *l; ) {
			char *nl = strchr(l, '\n'); if (nl) *nl = 0;
			char *cr = strchr(l, '\r'); if (cr) *cr = 0;
			char *hs = strchr(l, ' '); if (hs && *l != '#') { char *c = strchr(l, '#'); if (c) *c = 0; while (hs > l && hs[-1] == ' ') *--hs = 0; }
			if (!strncmp(l, "wifi_host=", 10)) snprintf(g_host, sizeof g_host, "%s", l + 10);
			else if (!strncmp(l, "wifi_port=", 10)) g_port = atoi(l + 10);
			else if (!strncmp(l, "wifi_profile=", 13)) g_profile = atoi(l + 13);
			else if (!strncmp(l, "wifi_debug=", 11)) g_debug = atoi(l + 11);
			l = nl ? nl + 1 : NULL;
		}
	}
	g_haskey = 0;
	snprintf(p, sizeof p, "%s/wifi.key", g_dir);
	f = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (f >= 0) { n = sceIoRead(f, b, 80); sceIoClose(f); b[n > 0 ? n : 0] = 0; g_haskey = n >= 64 && plw_parse_key(b, g_key) == 0; }
	memset(b, 0, sizeof b);
	memset(g_card, 0, sizeof g_card);
	f = sceIoOpen("ms0:/PSP/PSPURP/card-id.txt", PSP_O_RDONLY, 0);
	if (f >= 0) { n = sceIoRead(f, g_card, 16); sceIoClose(f); for (int i = 0; i < 16; i++) if (g_card[i] == '\n' || g_card[i] == '\r' || g_card[i] == ' ' || g_card[i] == '\t') { memset(g_card + i, 0, 16 - i); break; } }
}

/* An idle session only waits in recv: when the hotspot goes away (laptop hotspot off/on, out of range) no FIN or RST
 * ever arrives, so the session looked alive forever and wnet never rejoined (Slim 2026-12-11 09:48: hotspot cycled,
 * PSP back only after a hand restart). Each 1 s receive tick checks that the WLAN still has its IP. */
static volatile int g_wlan_lost;
static int wlan_lost(void)
{
	int st = 0;
	if (sceNetApctlGetState(&st) < 0 || st == 4) return 0;
	if (!g_wlan_lost) wlog("wlan: connection lost (apctl state %d), ending the session to rejoin", st);
	g_wlan_lost = 1;
	return 1;
}

static int full(int s, void *b, int n, int wr)
{
	int d = 0;
	while (d < n && !g_stop && !g_pw) {
		int r = wr ? sceNetInetSend(s, (char *)b + d, n - d, 0) : sceNetInetRecv(s, (char *)b + d, n - d, 0);
		if (r < 0 && !wr && sceNetInetGetErrno() == 11 && !g_rxpoll_hard) {   /* EAGAIN: SO_RCVTIMEO tick, look at g_stop */
			if (wlan_lost()) return -1;
			continue;
		}
		if (r <= 0) return -1;
		d += r;
	}
	return g_stop || g_pw ? -1 : d;
}

static int g_txsock = -1;
static volatile int g_txwhy, g_txerr;   /* why the tx thread ended: 1 link detached, 2 send failed (errno) */
static int tx_thread(SceSize a, void *p)
{
	int s = g_txsock;
	while (!g_stop && g_txrun && !g_pw) {
		int n = pspurpLinkNetTx(g_tx + 4, sizeof g_tx - 4, 500000);
		if (n < 0) break;
		if (n == 0) continue;
		unsigned h = 0x81u << 24 | n;
		memcpy(g_tx, &h, 4);
		if (full(s, g_tx, n + 4, 1) < 0) { g_txwhy = 2; g_txerr = sceNetInetGetErrno(); break; }
	}
	if (!g_txwhy) g_txwhy = 1;   /* NetTx < 0: the link detached (watchdog, cable, Off) */
	g_txrun = 0;
	sceNetInetShutdown(s, 2);   /* wakes the rx loop */
	return 0;
}

/* WLAN up? state 4 = got an IP. Connect the profile when not. */
static int wlan_up(void)
{
	int st = 0;
	sceNetApctlGetState(&st);
	if (st == 4) return 1;
	if (st == 0) {
		int r = sceNetApctlConnect(g_profile);
		if (r < 0) { wlog("wlan: connect profile %d failed %08X (WLAN switch off?)", g_profile, r); return 0; }
	}
	for (int i = 0; i < 300 && !g_stop; i++) {   /* 30 s */
		if (g_pw) return 0;   /* sleep: the main loop takes the WLAN down */
		sceNetApctlGetState(&st);
		if (st == 4) { union SceNetApctlInfo in; memset(&in, 0, sizeof in); sceNetApctlGetInfo(PSP_NET_APCTL_INFO_IP, &in); wlog("wlan: profile %d up, ip %s", g_profile, in.ip); return 1; }
		if (st == 0 && i > 5) break;
		sceKernelDelayThread(100000);
	}
	wlog("wlan: profile %d did not come up (state %d)", g_profile, st);
	sceNetApctlDisconnect();
	return 0;
}

static unsigned parse_ip(const char *s)
{
	unsigned a[4] = {0}; int i = 0;
	for (; *s && i < 4; s++) { if (*s == '.') i++; else if (*s >= '0' && *s <= '9') a[i] = a[i] * 10 + (*s - '0'); }
	return a[0] | a[1] << 8 | a[2] << 16 | a[3] << 24;   /* network order in memory (little endian CPU) */
}

/* plw_auth.h: prove wifi.key to the relay and check that the relay knows it too, before any frame */
static int handshake(int s)
{
	struct { char m[4]; unsigned flags; char card[16]; uint8_t cn[16]; } pre;
	struct { char m[4]; uint8_t sn[16]; uint8_t mac[32]; } ch;
	uint8_t want[32], mac[32];
	static unsigned ctr;
	struct { u64 t; u64 tick; unsigned ctr, free; void *sp; } seed;   /* fresh per attempt: time, tick, counter */
	seed.t = sceKernelGetSystemTimeWide(); sceRtcGetCurrentTick(&seed.tick); seed.ctr = ++ctr;
	seed.free = sceKernelTotalFreeMemSize(); seed.sp = &seed;
	plw_sha h; uint8_t d[32];
	plw_sha_init(&h); plw_sha_add(&h, g_key, 32); plw_sha_add(&h, &seed, sizeof seed); plw_sha_end(&h, d);
	memcpy(pre.m, "PLW2", 4); pre.flags = 0; memcpy(pre.card, g_card, 16); memcpy(pre.cn, d, 16);
	if (full(s, &pre, sizeof pre, 1) < 0) return -1;
	if (full(s, ch.m, 4, 0) < 0) { wlog("auth: relay closed (old relay or not ours)"); return -1; }
	if (!memcmp(ch.m, "PLWK", 4)) { wlog("auth: the PC has no key for card %s: sync this PSP with PSPURP", g_card); return -1; }
	if (memcmp(ch.m, "PLWS", 4) || full(s, ch.sn, 48, 0) < 0) { wlog("auth: bad relay answer"); return -1; }
	plw_mac(g_key, "PLW2 relay", pre.cn, ch.sn, pre.card, want);
	if (!plw_eq(want, ch.mac, 32)) { wlog("auth: relay has a different key (wrong PC or old wifi.key), not linking"); return -1; }
	plw_mac(g_key, "PLW2 psp", ch.sn, pre.cn, pre.card, mac);
	if (full(s, mac, 32, 1) < 0) return -1;
	return 0;
}

static int session(void)
{
	g_wlan_lost = 0;
	int s = sceNetInetSocket(AF_INET, SOCK_STREAM, 0);
	if (s < 0) { wlog("socket failed %08X", s); return -1; }
	g_sock = s;   /* from here module_stop's shutdown breaks a hanging connect / handshake too */
	struct sockaddr_in sa; memset(&sa, 0, sizeof sa);
	sa.sin_len = sizeof sa; sa.sin_family = AF_INET; sa.sin_port = htons(g_port); sa.sin_addr.s_addr = parse_ip(g_host);
	if (sceNetInetConnect(s, (struct sockaddr *)&sa, sizeof sa) < 0) {
		wlog("connect %s:%d failed (errno %d): relay not running?", g_host, g_port, sceNetInetGetErrno());
		sceNetInetClose(s); g_sock = -1; return -1;
	}
	int one = 1; sceNetInetSetsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
	sceNetInetSetsockopt(s, SOL_SOCKET, SO_KEEPALIVE, &one, sizeof one);
	unsigned to = 5000000;   /* a silent peer must not hold the handshake; PSP inet: SO_RCVTIMEO = u32 microseconds */
	sceNetInetSetsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
	g_rxpoll_hard = 1;
	int hr = handshake(s);
	g_rxpoll_hard = 0;
	if (hr < 0) { sceNetInetClose(s); g_sock = -1; return -1; }
	/* session: 1 s receive ticks, so a stop never waits on a blocked recv (shutdown from another thread does not
	 * reliably wake it on the PSP; suspected in the 2026-12-10 Settings > Off hang) */
	to = 1000000; sceNetInetSetsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &to, sizeof to);
	int r = pspurpLinkNetAttach(1);
	if (r < 0) {
		wlog("link refused the WiFi attach %d (%s)", r, r == -4 ? "its USB is down for a sleep: retrying" : "cable link up / usb=0?");
		sceNetInetClose(s); g_sock = -1; return -1;
	}
	wlog("connected to %s:%d", g_host, g_port);
	set_up(1);
	g_txwhy = g_txerr = 0; g_txrun = 1;
	SceUID th = sceKernelCreateThread("PURPWNetTx", tx_thread, 0x18, 0x2000, PSP_THREAD_ATTR_USER, NULL);
	g_txsock = s;
	if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) g_txrun = 0;
	/* rx loop: frames -> link; frames bigger than g_rx go in 512-multiple pieces (keeps the short-packet mark) */
	const char *why = "tx ended";   /* recv: peer closed/error; link: NetRx refused (detached) */
	while (!g_stop && g_txrun && !g_pw) {
		unsigned h;
		if (full(s, &h, 4, 0) < 0) { why = g_pw ? "sleep" : g_wlan_lost ? "wlan lost" : "recv"; break; }
		int ep = h >> 24, len = h & 0xFFFFFF, off = 0;
		if (len == 0) { if (pspurpLinkNetRx(ep, g_rx, 0) < 0) { why = "link"; break; } continue; }
		while (off < len) {
			int n = len - off > (int)sizeof g_rx ? (int)sizeof g_rx : len - off;
			if (full(s, g_rx, n, 0) < 0) { why = g_pw ? "sleep" : "recv"; off = -1; break; }
			if (pspurpLinkNetRx(ep, g_rx, n) < 0) { why = "link"; off = -1; break; }
			off += n;
		}
		if (off < 0) break;
	}
	g_txrun = 0;
	set_up(0);   /* before the detach: no new host0: use from the launcher */
	wlog("end: rx loop left (%s, stop %d, errno %d, tx %d/%d), detaching", why, g_stop, sceNetInetGetErrno(), g_txwhy, g_txerr);   /* step lines: the 2026-12-10 Off crash left no trace */
	int ra = pspurpLinkNetAttach(0);
	wlog("end: detach %d, waiting tx", ra);
	sceNetInetShutdown(s, 2);
	if (th >= 0) { SceUInt t = 2000000; int rw = sceKernelWaitThreadEnd(th, &t); int rd = sceKernelDeleteThread(th); wlog("end: tx wait %08X del %08X", rw, rd); }
	sceNetInetClose(s); g_sock = -1;
	wlog("disconnected from %s:%d", g_host, g_port);
	return 0;
}

static volatile unsigned g_loading;   /* system time when sceUtilityLoadNetModule was entered, 0 = not in it */
static int load_watch(SceSize a, void *p)
{
	unsigned said = 0;
	while (g_loading) {
		unsigned s = (sceKernelGetSystemTimeLow() - g_loading) / 1000000;
		if (s >= 10 && s >= said * 2) {   /* 10, 20, 40 ... s */
			said = s;
			wlog("net modules: sceUtilityLoadNetModule not back after %u s (module manager held: WiFi Off / exit wait on it)", s);
		}
		sceKernelDelayThread(250000);
	}
	return 0;
}

/* sceNetInit + inet + apctl (at start, and again after pw_sleep had to terminate them) */
static int net_libs_init(const char *what)
{
	int r3 = sceNetInit(64 * 1024, 42, 4 * 1024, 42, 4 * 1024);
	int r4 = sceNetInetInit();
	int r5 = sceNetApctlInit(0x2000, 48);
	wlog("%s %08X inet %08X apctl %08X, mem free %d KB", what, r3, r4, r5, sceKernelTotalFreeMemSize() >> 10);
	return r3 < 0 || r4 < 0 || r5 < 0 ? -1 : 0;
}

/* The main thread's half of a sleep (see pw_cb): the session is over. WLAN down (a joined WLAN kept the system from
 * suspending), the suspend asked for again when none came (1.5 s), then the net libraries terminated too and asked
 * once more (+2.5 s); after the wake (+1.5 s, the link restarts its side at +1.2 s) or when still no sleep came (+6 s)
 * the access point control starts over and the main loop rejoins. < 0: the net libraries did not come back. */
static int pw_sleep(void)
{
	unsigned t0 = ms_now(), asked = 0, t_term = 0;
	int rd = sceNetApctlDisconnect(), rq1 = 0, rq2 = 0, termed = 0, slept = 0;
	while (!g_stop) {
		unsigned t = ms_now();
		if (g_pw_wake_t) { slept = 1; if ((int)(t - g_pw_wake_t) >= 1500) break; }
		else if (g_pw_susp) { if (t - t0 >= 30000) break; }   /* going down already: no second request (HW: SUSPENDING
		                                                         * 184 ms after the switch, asleep ~1.5 s later) */
		else if (!asked && t - t0 >= 1500) { asked = t | 1; rq1 = scePowerRequestSuspend(); }
		else if (asked && !termed && t - asked >= 2500) {
			sceNetApctlTerm(); sceNetInetTerm(); sceNetTerm(); termed = 1;
			t_term = t | 1; rq2 = scePowerRequestSuspend();
		}
		else if (termed && t - t_term >= 6000) break;
		sceKernelDelayThread(100000);
	}
	unsigned n = g_pw_evn, t_first = g_pw_t;
	g_pw = 0;   /* card writes again: the held lines go out first */
	for (unsigned i = 0; i < n && i < 8; i++)
		wlog("power: flags %08X at +%u ms", g_pw_ev[i][0], g_pw_ev[i][1] - t_first);
	g_pw_evn = 0;
	wlog("sleep: %s after %u ms (apctl disconnect %08X; suspend asked again: %s %08X; net libraries terminated: %s %08X), rejoining",
	     slept ? "woke" : "no sleep came", ms_now() - t_first, rd, asked ? "yes" : "no", rq1, termed ? "yes" : "no", rq2);
	if (termed) {
		for (int i = 0; i < 3 && !g_stop; i++) {
			if (net_libs_init("sleep: net re-init") == 0) return 0;
			sceNetApctlTerm(); sceNetInetTerm(); sceNetTerm();
			sceKernelDelayThread(2000000);
		}
		return g_stop ? 0 : -1;
	}
	/* the apctl state machine starts over (what the owner's Off/On toggle did after a sleep) */
	sceNetApctlTerm();
	int r = sceNetApctlInit(0x2000, 48);
	if (r < 0) wlog("sleep: apctl re-init failed %08X", r);
	return 0;
}

static int main_run(void);
/* every way out of the main loop that no stop asked for (no wifi.key, the net modules or libraries did not come up,
 * the net libraries lost after a sleep) says phase 4: before, the launcher saw a loaded wnet and never restarted it,
 * and a dev run stayed without WiFi until PSPURP restarted */
static int main_thread(SceSize a, void *p)
{
	main_run();
	set_up(0);
	if (!g_stop) { wlog("ended by itself: the launcher restarts wnet"); set_ph(4); }
	return 0;
}

static int main_run(void)
{
	read_cfg();
	g_last[0] = 0;
	wlog("start: host %s:%d profile %d card %s key %s", g_host, g_port, g_profile, g_card[0] ? g_card : "?", g_haskey ? "ok" : "missing");
	if (!g_haskey || !g_card[0]) { wlog("no %s/wifi.key or card id: sync this PSP with PSPURP once (cable or card reader)", g_dir); return 0; }
	/* every step logged with the free user memory: the 2026-12-10 Slim runs crashed somewhere in here */
	while (!g_stop && sceWlanGetSwitchState() == 0) { wlog("wlan: switch off, waiting"); sceKernelDelayThread(2000000); }
	if (g_stop) return 0;
	wlog("mem free %d KB (max block %d KB)", sceKernelTotalFreeMemSize() >> 10, sceKernelMaxFreeMemSize() >> 10);
	/* 2026-12-11 Slim (large-memory menu plugin boot): the load never came back, and the launcher's Off then waited on
	 * the module manager. A watchdog thread says so in wnet.log; nothing can cancel the call itself. */
	g_loading = sceKernelGetSystemTimeLow() | 1;
	set_ph(1);
	SceUID wd = sceKernelCreateThread("PURPWNetLd", load_watch, 0x20, 0x2000, PSP_THREAD_ATTR_USER, NULL);
	if (wd >= 0 && sceKernelStartThread(wd, 0, NULL) < 0) { sceKernelDeleteThread(wd); wd = -1; }
	int r1 = sceUtilityLoadNetModule(PSP_NET_MODULE_COMMON);
	int r2 = sceUtilityLoadNetModule(PSP_NET_MODULE_INET);
	unsigned ld_ms = (sceKernelGetSystemTimeLow() - g_loading) / 1000;
	g_loading = 0;
	set_ph(2);
	if (wd >= 0) { SceUInt t = 500000; sceKernelWaitThreadEnd(wd, &t); sceKernelDeleteThread(wd); }
	wlog("net modules %08X %08X (%u ms), mem free %d KB", r1, r2, ld_ms, sceKernelTotalFreeMemSize() >> 10);
	if (r1 < 0 || r2 < 0 || net_libs_init("net init") < 0) return 0;
	g_pw_th = sceKernelCreateThread("PURPWNetPw", pw_thread, 0x18, 0x1000, PSP_THREAD_ATTR_USER, NULL);
	if (g_pw_th >= 0 && sceKernelStartThread(g_pw_th, 0, NULL) < 0) { sceKernelDeleteThread(g_pw_th); g_pw_th = -1; }
	if (g_pw_th >= 0) { for (int i = 0; i < 20 && !g_pw_reg && g_pw_slot < 0; i++) sceKernelDelayThread(10000); }
	wlog("power: callback %08X (slot %d)", g_pw_th < 0 ? g_pw_th : g_pw_reg, g_pw_slot);
	int back = 2, fails = 0;
	while (!g_stop) {
		if (g_pw) {   /* POWER switch / suspend: WLAN down, wait for the wake, then rejoin from scratch */
			if (pw_sleep() < 0) break;
			back = 2; fails = 0;
			continue;
		}
		int up = wlan_up();
		if (up) fails = 0;
		else if (++fails % 20 == 0) {   /* ~1 min (20 x 3 s + scans) without the AP: start the access point control over (what the
		                                 * owner's Off/On toggle did), then keep scanning */
			wlog("wlan: %d scans without the AP, apctl re-init", fails);
			sceNetApctlDisconnect(); sceNetApctlTerm();
			int r = sceNetApctlInit(0x2000, 48);
			if (r < 0) wlog("wlan: apctl re-init failed %08X", r);
		}
		if (up) {
			int t0 = sceKernelGetSystemTimeLow();
			session();
			if ((int)(sceKernelGetSystemTimeLow() - t0) > 30000000) back = 2;   /* a session that lived: retry fast */
			if (g_wlan_lost) { sceNetApctlDisconnect(); up = 0; }   /* state back to 0: wlan_up joins again in 3 s */
		}
		/* no AP: scan again after 3 s. The Slim misses the hotspot in most scans (2026-12-10: 2-4 min to join with
		 * the 2..30 s back-off; the owner toggled the switch twice); the back-off is for the relay connect only */
		int w = up ? back : 3;
		for (int i = 0; i < w * 10 && !g_stop && !g_pw; i++) sceKernelDelayThread(100000);
		if (up && back < 30) back *= 2;
	}
	set_ph(3);
	wlog("stop: apctl disconnect");
	int rd = sceNetApctlDisconnect();
	int ra = sceNetApctlTerm(), ri = sceNetInetTerm(), rn = sceNetTerm();
	if (g_reboot) {   /* sceUtilityUnloadNetModule would wait for the module manager the LoadExec holds: the reboot frees them */
		wlog("reboot: net down (disconnect %08X term %08X %08X %08X), modules left to the LoadExec", rd, ra, ri, rn);
		return 0;
	}
	wlog("stop: net term done, unloading net modules");
	sceUtilityUnloadNetModule(PSP_NET_MODULE_INET); sceUtilityUnloadNetModule(PSP_NET_MODULE_COMMON);
	wlog("stopped");
	return 0;
}

int module_start(SceSize args, void *argp)
{
	if (args > 0) {   /* argv: module path, config folder, then optional key=value ("up=0x<addr>") */
		const char *a = argp; int l = strlen(a) + 1;
		if ((int)args > l && a[l]) snprintf(g_dir, sizeof g_dir, "%s", a + l);
		for (int o = l; (int)args > o; o += strlen(a + o) + 1) {
			if (!strncmp(a + o, "up=0x", 5)) {
				unsigned v = strtoul(a + o + 5, NULL, 16);
				if (!(v & 3) && v >= 0x08800000u && v < 0x0C000000u) g_up = (volatile int *)v;   /* user RAM only */
			}
			if (!strncmp(a + o, "ph=0x", 5)) {
				unsigned v = strtoul(a + o + 5, NULL, 16);
				if (!(v & 3) && v >= 0x08800000u && v < 0x0C000000u) g_ph = (volatile int *)v;
			}
		}
	}
	g_main = sceKernelCreateThread("PURPWNet", main_thread, 0x20, 0x4000, PSP_THREAD_ATTR_USER, NULL);
	if (g_main >= 0) sceKernelStartThread(g_main, 0, NULL);
	return 0;
}

/* Every LoadExec (sceKernelExitGame, the system HOME dialog's Quit, ARK's L+R+Start+Down / L+R+Select+Down exits,
 * ExitVSH, a game launch) calls module_reboot_before of each started user module first (uOFW loadexec runExec ->
 * sceKernelRebootBeforeForUser, which holds the module manager), and only then suspends all user threads and
 * reboots. Before, a quit that bypassed the launcher's own exit code rebooted with the WLAN joined, a socket open
 * and the link attached; that powered the Slim off (2026-12-10 18:15, 23:41) though not every time. Here the
 * session ends and the net libraries terminate like Settings > WiFi link Off, minus the module unload. */
static int reboot_thread(SceSize a, void *p)
{
	unsigned t0 = sceKernelGetSystemTimeLow();
	if (a == 0) wlog("reboot: LoadExec, stopping wnet (sock %d)", g_sock);
	else wlog("reboot: LoadExec while module_stop runs (sock %d), waiting for the main thread", g_sock);
	g_reboot = 1; g_stop = 1;
	set_up(0);
	pw_stop();
	int s = g_sock; if (s >= 0) sceNetInetShutdown(s, 2);
	SceUInt t = 3000000;
	int r = sceKernelWaitThreadEnd(g_main, &t);
	wlog("reboot: %s after %u ms", r >= 0 ? "stopped" : "still busy, rebooting anyway", (sceKernelGetSystemTimeLow() - t0) / 1000);
	return 0;
}

int module_reboot_before(SceSize args, void *argp)
{
	if (g_main < 0) return 0;   /* not started or already stopped */
	/* g_stop already set: module_stop runs (the menu's stop at the system HOME dialog, the launcher's Off) and the
	 * launcher has not unloaded us yet; g_reboot still keeps the main thread from waiting on the module manager */
	int busy = g_stop;
	/* own thread: the reboot-before thread gets a small default stack, wlog's vsnprintf wants more */
	SceUID th = sceKernelCreateThread("PURPWNetRb", reboot_thread, 0x18, 0x4000, PSP_THREAD_ATTR_USER, NULL);
	if (th < 0 || sceKernelStartThread(th, busy ? 4 : 0, busy ? &busy : NULL) < 0) { g_reboot = 1; g_stop = 1; set_up(0); pw_stop(); return 0; }
	SceUInt t = 3500000;
	sceKernelWaitThreadEnd(th, &t);
	sceKernelDeleteThread(th);
	return 0;
}

/* Stop without a deadlock: sceKernelStopModule holds the module manager while module_stop runs, and our teardown
 * (sceUtilityUnloadNetModule) needs it, so waiting here for the main thread hung the launcher, and unloading after a
 * short wait ran into freed code (2026-12-10 Slim: Settings > WiFi link Off froze / shut down the PSP).
 * So: ask the threads to stop and return at once; 1 = "still busy, stay loaded" until the main thread has left
 * the net libraries; the launcher calls sceKernelStopModule again (every 100-200 ms) until it gets 0, then unloads. */
int module_stop(SceSize args, void *argp)
{
	if (!g_stop) wlog("stop: requested (sock %d)", g_sock);
	g_stop = 1;
	set_up(0);
	pw_stop();
	int s = g_sock; if (s >= 0) sceNetInetShutdown(s, 2);
	if (g_main >= 0) {
		SceUInt t = 1000;
		if (sceKernelWaitThreadEnd(g_main, &t) < 0) return 1;
		sceKernelDeleteThread(g_main); g_main = -1;
	}
	return 0;
}
