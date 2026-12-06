/* Remote input + remote sleep for agents (shell commands press / analog / hold / release / wait / play / input /
 * suspend). BSD.
 *
 * [CTRL] Input goes through the controller driver's OWN emulation slots (sceCtrl_driver sceCtrlSetButtonEmulation /
 * sceCtrlSetAnalogEmulation, uOFW kd/ctrl): at every sample (vblank) the driver ORs the slot's user buttons into the
 * user buffer and its kernel buttons (HOME, NOTE, VOL, SCREEN too) into the kernel buffer, BEFORE the latches,
 * the button masks (sceCtrlSetButtonIntercept) and the button callbacks are worked out. So every reader sees the
 * injected input like a real press: Peek/Read Positive/Negative (also the *2 variants), Peek/ReadLatch, kernel
 * readers (the PSPURP HOME menu sees an injected HOME) and impose. No code patch, no syscall hook, no memory in
 * the game's partition (this file's state is in the link's kernel .bss; the input thread has a kernel stack and
 * only exists after the first input command). No Memory Stick I/O.
 * The two functions are found in sceController_Service's export table by their 6.60/6.61 NIDs (no import stub:
 * an unresolved import could stop the link from loading; a missing function only turns the commands off).
 * Slot 0 is ours (slots 1-3 belong to external pads). The driver keeps applying a slot's buttons while they are
 * set, so every press is ended explicitly (set 0); the counts we pass are only a backstop.
 *
 * [POWER] suspend [secs]: scePowerRequestSuspend (what a short slide of the POWER switch does) from a thread, after
 * the shell has answered. USB is off while the PSP sleeps, so the PC cannot wake it. With secs: EXPERIMENTAL, the
 * SYSCON alarm (sceSysconWriteAlarm(clock + secs), the hardware behind sceRtcSetAlarmTick, which Sony's power
 * service documents as "resume after a specific amount of time") is set first. */
#include <pspkernel.h>
#include <pspsdk.h>
#include <psploadcore.h>
#include <psppower.h>
#include <string.h>
#include <stdlib.h>
#include "link.h"

/* ---- kernel exports by NID (6.60/6.61) ---- */
void *link_find_export(const char *mod, const char *lib, unsigned nid) {
	SceModule *m = sceKernelFindModuleByName(mod);
	if (!m) return 0;
	unsigned char *ent = m->ent_top;
	for (int i = 0; i < m->ent_size; ) {
		struct { const char *name; unsigned short ver, attr; unsigned char len, vc; unsigned short sc; unsigned *tab; } *e = (void *)(ent + i);
		if (e->name && !strcmp(e->name, lib))
			for (int k = 0; k < e->sc; k++) if (e->tab[k] == nid) return (void *)e->tab[k + e->sc + e->vc];
		if (!e->len) break;
		i += e->len * 4;
	}
	return 0;
}
static int (*btn_emu)(unsigned slot, unsigned user, unsigned kernel, unsigned samples);
static int (*ana_emu)(unsigned slot, unsigned x, unsigned y, unsigned samples);
static int (*req_suspend)(void);
static int (*sys_read_clock)(int *clock);
static int (*sys_write_alarm)(int alarm);
static int resolved;
static void resolve_all(void) {
	if (resolved) return;
	resolved = 1;
	btn_emu = link_find_export("sceController_Service", "sceCtrl_driver", 0x5130DAE3);   /* sceCtrlSetButtonEmulation */
	ana_emu = link_find_export("sceController_Service", "sceCtrl_driver", 0xDB76878D);   /* sceCtrlSetAnalogEmulation */
	req_suspend = link_find_export("scePower_Service", "scePower_driver", 0x5C1333B7);   /* scePowerRequestSuspend */
	sys_read_clock = link_find_export("sceSYSCON_Driver", "sceSyscon_driver", 0xF436BB12);   /* sceSysconReadClock */
	sys_write_alarm = link_find_export("sceSYSCON_Driver", "sceSyscon_driver", 0x80711575);  /* sceSysconWriteAlarm */
	logf_("input: ButtonEmulation %08X AnalogEmulation %08X RequestSuspend %08X ReadClock %08X WriteAlarm %08X",
	      (unsigned)btn_emu, (unsigned)ana_emu, (unsigned)req_suspend, (unsigned)sys_read_clock, (unsigned)sys_write_alarm);
}

/* ---- buttons ---- */
#define USER_BUTTONS 0xF3F9u   /* SELECT START UP RIGHT DOWN LEFT L R TRIANGLE CIRCLE CROSS SQUARE */
#define SLOT 0
#define BACKSTOP 0x100000u     /* samples (~4.8 h at 60 Hz) */
static const struct { const char *n; unsigned m; } names[] = {
	{"select", 0x1}, {"start", 0x8}, {"up", 0x10}, {"right", 0x20}, {"down", 0x40}, {"left", 0x80},
	{"l", 0x100}, {"r", 0x200}, {"triangle", 0x1000}, {"circle", 0x2000}, {"o", 0x2000}, {"cross", 0x4000},
	{"x", 0x4000}, {"square", 0x8000}, {"home", 0x10000}, {"volup", 0x100000}, {"voldown", 0x200000},
	{"screen", 0x400000}, {"note", 0x800000},
};
/* "cross+r", "0x4200" or "4200" (hex) -> mask; 0xFFFFFFFF = unknown name */
static unsigned parse_buttons(const char *s) {
	if ((s[0] >= '0' && s[0] <= '9')) return strtoul(s, NULL, 16);
	unsigned m = 0;
	while (*s) {
		const char *e = strchr(s, '+');
		int l = e ? e - s : (int)strlen(s), k;
		for (k = 0; k < (int)(sizeof names / sizeof names[0]); k++)
			if ((int)strlen(names[k].n) == l && !strncmp(names[k].n, s, l)) { m |= names[k].m; break; }
		if (k == (int)(sizeof names / sizeof names[0])) return 0xFFFFFFFF;
		s = e ? e + 1 : s + l;
	}
	return m;
}

/* ---- queue of steps, run by one kernel thread ---- */
enum { S_PRESS = 1, S_WAIT, S_ANALOG, S_HOLD, S_RELEASE };
struct step { unsigned char kind; unsigned mask; unsigned hold, n, period; int x, y; };
#define QMAX 96
static struct step q[QMAX];
static volatile int q_head, q_tail;   /* head: next to run; tail: next free */
static SceUID q_sema = -1, q_lock = -1, q_thread = -1;
static volatile int q_gen, q_flush, q_busy, q_done;   /* q_gen bumps = stop the running step */
static volatile unsigned held, cur;          /* hold-mask and the running press */
static volatile int ana_on, ana_x = 128, ana_y = 128;
static int q_len(void) { return (q_tail - q_head + QMAX) % QMAX; }

static void apply(void) {
	unsigned b = held | cur;
	/* the emulation slot does not count as user activity: without a tick the PSP blanked the display (and could
	 * auto-sleep) in the middle of an injected run (HW 2026-12-04, STP with Cross every 1 s) */
	if (b || ana_on) scePowerTick(0);
	if (btn_emu) btn_emu(SLOT, b & USER_BUTTONS, b, b ? BACKSTOP : 0);
	if (ana_emu) ana_emu(SLOT, ana_on ? ana_x : 128, ana_on ? ana_y : 128, ana_on ? BACKSTOP : 0);
}
/* everything off (also from the power callback: only memory writes inside the driver) */
void remote_release_all(void) {
	cur = 0; held = 0; ana_on = 0;
	if (btn_emu) btn_emu(SLOT, 0, 0, 0);
	if (ana_emu) ana_emu(SLOT, 128, 128, 0);
}
/* stop + forget the queue (power callback, suspend): no locks taken here, the thread drops the queue */
void remote_abort(void) {
	q_flush = 1; q_gen++;
	remote_release_all();
	if (q_sema >= 0) sceKernelSignalSema(q_sema, 1);
}
static int g0;
/* sleep ms in 20 ms pieces; 0 when stopped */
static int nap(unsigned ms) {
	unsigned t0 = now_ms();
	while ((int)(now_ms() - t0) < (int)ms) {
		if (g0 != q_gen || link_quiet()) return 0;
		unsigned left = ms - (now_ms() - t0);
		sceKernelDelayThread((left > 20 ? 20 : left) * 1000);
	}
	return g0 == q_gen;
}
static void run_step(const struct step *s) {
	g0 = q_gen;
	switch (s->kind) {
	case S_PRESS:
		for (unsigned i = 0; i < s->n && g0 == q_gen; i++) {
			cur = s->mask; apply();
			int ok = nap(s->hold);
			cur = 0; apply();
			if (!ok) break;
			unsigned gap = s->period > s->hold ? s->period - s->hold : 0;
			if (gap < 50) gap = 50;   /* the release must be sampled (vblank = 16.7 ms) */
			if (!nap(gap)) break;
		}
		break;
	case S_WAIT: nap(s->hold); break;
	case S_ANALOG:
		ana_x = s->x; ana_y = s->y; ana_on = 1; apply();
		if (s->hold) { nap(s->hold); ana_on = 0; apply(); }
		break;
	case S_HOLD: held = s->mask; apply(); break;
	case S_RELEASE: remote_release_all(); break;
	}
}
static int input_thread(SceSize a, void *p) {
	(void)a; (void)p;
	for (;;) {
		sceKernelWaitSema(q_sema, 1, NULL);
		sceKernelWaitSema(q_lock, 1, NULL);
		if (q_flush) { q_head = q_tail; q_flush = 0; }
		if (q_head == q_tail) { sceKernelSignalSema(q_lock, 1); continue; }
		int taken = q_head;
		struct step s = q[taken];
		q_busy = 1;
		sceKernelSignalSema(q_lock, 1);
		run_step(&s);
		sceKernelWaitSema(q_lock, 1, NULL);
		if (q_head == taken && q_head != q_tail) q_head = (q_head + 1) % QMAX;   /* (unless a stop emptied it) */
		q_busy = 0; q_done++;
		sceKernelSignalSema(q_lock, 1);
	}
	return 0;
}
static int ensure_thread(void) {
	resolve_all();
	if (!btn_emu || !ana_emu) return -1;
	if (q_thread >= 0) return 0;
	q_sema = sceKernelCreateSema("PURPLinkInQ", 0, 0, QMAX, NULL);
	q_lock = sceKernelCreateSema("PURPLinkInL", 0, 1, 1, NULL);
	q_thread = sceKernelCreateThread("PURPLinkInput", input_thread, 0x12, 0x1000, 0, NULL);   /* kernel stack */
	if (q_thread >= 0) sceKernelStartThread(q_thread, 0, NULL);
	return q_thread >= 0 ? 0 : -1;
}
/* all or nothing; returns free slots left, -1 when full */
static int enqueue(const struct step *s, int n) {
	sceKernelWaitSema(q_lock, 1, NULL);
	if (QMAX - 1 - q_len() < n) { sceKernelSignalSema(q_lock, 1); return -1; }
	for (int i = 0; i < n; i++) { q[q_tail] = s[i]; q_tail = (q_tail + 1) % QMAX; }
	int left = QMAX - 1 - q_len();
	sceKernelSignalSema(q_lock, 1);
	sceKernelSignalSema(q_sema, n);
	return left;
}

/* ---- shell ---- */
static unsigned ms_arg(const char *s, unsigned def) { return s ? strtoul(s, NULL, 10) : def; }
static int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
/* compact play tokens (psplink-host/pspress.sh writes them): p<hex>/<hold>/<n>/<period>  w<ms>
 * a<x>/<y>/<ms> (ms 0 = keep)  h<hex> (hold; h0 = none)  r (release everything) */
static int parse_token(const char *t, struct step *s) {
	memset(s, 0, sizeof *s);
	char *e;
	switch (t[0]) {
	case 'p': s->kind = S_PRESS; s->mask = strtoul(t + 1, &e, 16);
		s->hold = *e == '/' ? strtoul(e + 1, &e, 10) : 100; s->n = *e == '/' ? strtoul(e + 1, &e, 10) : 1;
		s->period = *e == '/' ? strtoul(e + 1, &e, 10) : 0; break;
	case 'w': s->kind = S_WAIT; s->hold = strtoul(t + 1, &e, 10); break;
	case 'a': s->kind = S_ANALOG; s->x = clamp255(strtol(t + 1, &e, 10)); s->y = *e == '/' ? clamp255(strtol(e + 1, &e, 10)) : 128;
		s->hold = *e == '/' ? strtoul(e + 1, &e, 10) : 0; break;
	case 'h': s->kind = S_HOLD; s->mask = strtoul(t + 1, &e, 16); break;
	case 'r': s->kind = S_RELEASE; e = (char *)t + 1; break;
	default: return -1;
	}
	if (*e) return -1;
	if (s->kind == S_PRESS && (!s->mask || s->n == 0 || s->n > 10000)) return -1;
	if (s->kind == S_PRESS && s->hold < 34) s->hold = 34;   /* two samples */
	return 0;
}

/* press <buttons> [hold_ms] [count] [period_ms] | analog <x> <y> [ms] | hold <buttons|none> | release |
 * wait <ms> | play <token>... | input [stop]   (cmd = argv[0]) */
int remote_cmd(int argc, char **argv, void (*say)(const char *)) {
	char l[200];
	const char *c = argv[0];
	if (!strcmp(c, "input")) {
		if (argc > 1 && !strcmp(argv[1], "stop")) {
			if (q_lock >= 0) { sceKernelWaitSema(q_lock, 1, NULL); q_head = q_tail; q_gen++; sceKernelSignalSema(q_lock, 1); }
			remote_release_all();
			say("input: stopped, everything released");
			return 0;
		}
		resolve_all();
		fmt(l, sizeof l, "input: %s queued=%d running=%d done=%d held=%x analog=%s%d,%d emu=%s",
		    (q_busy || q_len()) ? "busy" : "idle", q_len(), q_busy, q_done, held, ana_on ? "" : "off ", ana_x, ana_y,
		    (btn_emu && ana_emu) ? "ok" : "MISSING");
		say(l);
		return 0;
	}
	if (ensure_thread() < 0) { say("input: sceCtrl emulation functions not found (not a 6.60/6.61 kernel?)"); return -1; }
	struct step s[16];
	int n = 0;
	if (!strcmp(c, "press")) {
		if (argc < 2) return -1;
		unsigned m = parse_buttons(argv[1]);
		if (m == 0xFFFFFFFF || !m) { fmt(l, sizeof l, "press: unknown button in '%s'", argv[1]); say(l); return -1; }
		char t[64];
		fmt(t, sizeof t, "p%x/%u/%u/%u", m, ms_arg(argc > 2 ? argv[2] : 0, 100), ms_arg(argc > 3 ? argv[3] : 0, 1), ms_arg(argc > 4 ? argv[4] : 0, 0));
		if (parse_token(t, &s[0]) < 0) { say("press: bad numbers"); return -1; }
		n = 1;
	} else if (!strcmp(c, "analog")) {
		if (argc < 3) return -1;
		s[0].kind = S_ANALOG; s[0].x = clamp255(strtol(argv[1], NULL, 10)); s[0].y = clamp255(strtol(argv[2], NULL, 10));
		s[0].hold = ms_arg(argc > 3 ? argv[3] : 0, 300); s[0].mask = 0; n = 1;
	} else if (!strcmp(c, "hold")) {
		if (argc < 2) return -1;
		unsigned m = !strcmp(argv[1], "none") ? 0 : parse_buttons(argv[1]);
		if (m == 0xFFFFFFFF) { say("hold: unknown button"); return -1; }
		memset(&s[0], 0, sizeof s[0]); s[0].kind = S_HOLD; s[0].mask = m; n = 1;
	} else if (!strcmp(c, "release")) {
		memset(&s[0], 0, sizeof s[0]); s[0].kind = S_RELEASE; n = 1;
	} else if (!strcmp(c, "wait")) {
		if (argc < 2) return -1;
		memset(&s[0], 0, sizeof s[0]); s[0].kind = S_WAIT; s[0].hold = ms_arg(argv[1], 0); n = 1;
	} else if (!strcmp(c, "play")) {
		for (int i = 1; i < argc && n < 16; i++)
			if (parse_token(argv[i], &s[n++]) < 0) { fmt(l, sizeof l, "play: bad step '%s'", argv[i]); say(l); return -1; }
	}
	if (!n) return -1;
	int left = enqueue(s, n);
	if (left < 0) { fmt(l, sizeof l, "input: queue full (%d queued), try again", q_len()); say(l); return -1; }
	fmt(l, sizeof l, "input: queued %d (%d waiting)", n, q_len());
	say(l);
	return 0;
}

void remote_stop(void) {
	remote_abort();
	if (q_thread >= 0) { sceKernelTerminateDeleteThread(q_thread); q_thread = -1; }
	if (q_sema >= 0) { sceKernelDeleteSema(q_sema); q_sema = -1; }
	if (q_lock >= 0) { sceKernelDeleteSema(q_lock); q_lock = -1; }
}

/* ---- [POWER] suspend ---- */
static volatile int sus_secs;
static int suspend_thread(SceSize a, void *p) {
	(void)a; (void)p;
	sceKernelDelayThread(400000);   /* pspsh gets its answer first */
	remote_abort();
	if (sus_secs > 0) {
		int clk = 0, r1 = sys_read_clock(&clk), r2 = r1 >= 0 ? sys_write_alarm(clk + sus_secs) : r1;
		logf_("suspend: syscon clock %d (%08X), alarm +%d s -> %08X (EXPERIMENTAL wake)", clk, r1, sus_secs, r2);
	}
	logf_("suspend: scePowerRequestSuspend");
	log_flush();
	int r = req_suspend();
	logf_("suspend: request returned %08X", r);
	sceKernelExitDeleteThread(0);
	return 0;
}
int remote_suspend(int secs, void (*say)(const char *)) {
	char l[160];
	resolve_all();
	if (!req_suspend) { say("suspend: scePowerRequestSuspend not found"); return -1; }
	if (secs > 0 && (!sys_read_clock || !sys_write_alarm)) { say("suspend: syscon alarm functions not found"); return -1; }
	sus_secs = secs;
	SceUID th = sceKernelCreateThread("PURPLinkSuspend", suspend_thread, 0x18, 0x1000, 0, NULL);
	if (th < 0 || sceKernelStartThread(th, 0, NULL) < 0) { say("suspend: no thread"); return -1; }
	if (secs > 0) fmt(l, sizeof l, "suspend: sleeping in 0.4 s; alarm in %d s (EXPERIMENTAL: if it doesn't wake, slide POWER)", secs);
	else fmt(l, sizeof l, "suspend: sleeping in 0.4 s. USB is off while it sleeps: wake it with the POWER switch");
	say(l);
	return 0;
}
