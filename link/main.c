/* pspurp-link main: flags, log, USB bring-up, power callback, tty. BSD.
 *
 * Everything that touches power, the USB bus, exception vectors or kernel memory is marked with one of
 *   [USB]     sceUsbStart / sceUsbStop / sceUsbActivate / sceUsbDeactivate / sceUsbbd(Un)Register
 *   [POWER]   scePowerRegisterCallback and what runs inside the callback
 *   [EXC]     sceKernelRegisterDefaultExceptionHandler (exc.c)
 *   [KPATCH]  writes into another module's code/data (only the psplink_* bisect flags, all off by default)
 *   [LOADEXEC] sceKernelLoadExecVSHMs2 (shell reset / exit / exec)
 *   [CTRL]    sceCtrl's emulation slot 0 + scePowerRequestSuspend, on shell commands only (remote.c)
 * Nothing else: no syscall hooks, no sceKernelExitGame hook, no debugger hardware, no profiler, no
 * Kprintf/putchar changes (unless psplink_kprintf=1). */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspusb.h>
#include <psppower.h>
#include <pspumd.h>
#include <psploadexec_kernel.h>
#include <pspsysclib.h>
#include <pspthreadman_kernel.h>
#include <pspmodulemgr_kernel.h>
#include <psploadcore.h>
#include <pspstdio.h>
#include <pspiofilemgr_kernel.h>
#include <string.h>
#include <stdlib.h>
#include "link.h"
#include "usbhostfs.h"

PSP_MODULE_INFO("PSPURPLink", 0x1000, 1, 0);

#ifndef LINK_DEF_USB
#define LINK_DEF_USB 1
#endif
#ifndef LINK_DEF_SHELL
#define LINK_DEF_SHELL 1
#endif
#ifndef LINK_DEF_TTY
#define LINK_DEF_TTY 1
#endif
#ifndef LINK_DEF_CRASH
#define LINK_DEF_CRASH 1
#endif
#ifndef LINK_DEF_POWERCB
#define LINK_DEF_POWERCB 1
#endif

struct link_cfg g_cfg = { LINK_DEF_USB, LINK_DEF_SHELL, LINK_DEF_TTY, LINK_DEF_CRASH, LINK_DEF_POWERCB, 0, 0, 0 };
char g_bootfile[128] = "ms0:/PSP/GAME/PSPURPLINK/EBOOT.PBP";
char g_bootdir[128] = "ms0:/PSP/GAME/PSPURPLINK/";
const char *link_root(void) {
	char c = g_bootfile[0] | 0x20;
	return c == 'e' && (g_bootfile[1] | 0x20) == 'f' && g_bootfile[2] == '0' && g_bootfile[3] == ':' ? "ef0:" : "ms0:";
}
void link_dev(char *p) {
	if (p && (p[0] | 0x20) == 'm' && (p[1] | 0x20) == 's' && p[2] == '0' && p[3] == ':' && link_root()[0] == 'e')
		{ p[0] = 'e'; p[1] = 'f'; }
}
char g_cwd[128] = "host0:/";
static int g_pspurp;              /* argv[2] == "pspurp": loaded by the launcher / menu plugin */
int g_user;                       /* argv[3] == "user": the everyday link (see main_thread) */
static int u_shell, u_tty, u_crash;   /* link.ini user_shell= / user_tty= / user_crash=: extras in user mode */

int pspurpLinkVersion(void) { return 0x0001; }   /* exported: a 2nd load fails with 0x8002013B (lib exists) */

/* ---- formatting (sysclib prnt; no libc in a kernel module) ---- */
struct bctx { char *p; int n, len; };
static void bcb(void *vc, int ch) {
	struct bctx *c = vc;
	if (ch == 0x200 || ch == 0x201) return;
	if (c->len < c->n - 1) c->p[c->len++] = (char)ch;
	c->p[c->len] = 0;
}
int vfmt(char *buf, int n, const char *f, va_list ap) {
	struct bctx c = { buf, n, 0 };
	buf[0] = 0;
	prnt(bcb, &c, f, ap);
	return c.len;
}
int fmt(char *buf, int n, const char *f, ...) {
	va_list ap; va_start(ap, f); int r = vfmt(buf, n, f, ap); va_end(ap); return r;
}
unsigned now_ms(void) { return sceKernelGetSystemTimeLow() / 1000; }   /* wraps after 71 min: only differences are used */

/* ---- log: <bootdir>/link.log, open + append + close per flush; nothing written while suspended ---- */
static char logbuf[6144];
static int loglen;
static SceUID logsema = -1;
static volatile int pw_quiet;     /* [POWER] between suspend and 1.2 s after resume: no file / USB writes */
int link_quiet(void) { return pw_quiet; }
int g_xfer = 1;
extern int g_tun_req_kb;                   /* xfer engine (link.ini xfer=0 turns it off) */
static void log_path(char *p, int n, const char *name) { fmt(p, n, "%s%s", g_bootdir, name); }
/* One writer at a time: the PSP's FAT driver is not safe for two handles on one file (HW 2026-12-04,
 * fattest: 3 threads open/APPEND/close on one file lost 23% of the lines and leaked clusters; with
 * a rename between them: ghost directory entries, a cross-linked directory, another file's cluster freed). The
 * main, power, crash, xfer and shell threads all log, so the buffer AND the file go through logsema, with a
 * timeout: a line that can't get it in 200 ms is dropped, a flush that can't get it in 1 s keeps the buffer for
 * the next one; nothing is ever written unlocked. link.log is capped (LOG_MAX): over it, link.log.old. */
#define LOG_MAX (256 * 1024)
static int log_size = -1;   /* link.log as written (-1: not looked up yet); under logsema */
static int log_lock(unsigned ms) {
	if (logsema < 0) return 1;
	SceUInt to = ms * 1000;
	return sceKernelWaitSema(logsema, 1, &to) >= 0;
}
static void log_unlock(void) { if (logsema >= 0) sceKernelSignalSema(logsema, 1); }
static void log_rotate_locked(int limit) {   /* caller holds logsema (or runs before any other thread) */
	char p[160], o[160];
	SceIoStat st;
	log_path(p, sizeof p, "link.log");
	log_path(o, sizeof o, "link.log.old");
	if (sceIoGetstat(p, &st) < 0) { log_size = 0; return; }
	log_size = (int)st.st_size;
	if (log_size <= limit) return;
	sceIoRemove(o);
	if (sceIoRename(p, o) < 0) sceIoRemove(p);
	log_size = 0;
}
void log_flush(void) {
	if (pw_quiet || !loglen) return;
	if (!log_lock(1000)) return;
	if (pw_quiet || !loglen) { log_unlock(); return; }
	if (!cardio_lock(1000)) { log_unlock(); return; }   /* the card is busy (menu open, a write): the lines wait */
	char p[160];
	if (log_size < 0 || log_size + loglen > LOG_MAX) log_rotate_locked(LOG_MAX - loglen);
	log_path(p, sizeof p, "link.log");
	SceUID fd = sceIoOpen(p, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_APPEND, 0777);
	if (fd >= 0) { if (sceIoWrite(fd, logbuf, loglen) > 0) log_size += loglen; sceIoClose(fd); }
	loglen = 0;
	cardio_unlock();
	log_unlock();
}
/* link.log only (never the USB stdout channel: no extra USB traffic next to a transfer) */
void logc_(const char *f, ...) {
	char line[300];
	int n = fmt(line, sizeof line, "[%u.%03u] ", now_ms() / 1000, now_ms() % 1000);
	va_list ap; va_start(ap, f); n += vfmt(line + n, sizeof line - n - 1, f, ap); va_end(ap);
	line[n++] = '\n'; line[n] = 0;
	if (log_lock(200)) {
		if (loglen + n < (int)sizeof logbuf) { memcpy(logbuf + loglen, line, n); loglen += n; }
		log_unlock();
	}
}
void logf_(const char *f, ...) {
	char line[300];
	int n = fmt(line, sizeof line, "[%u.%03u] ", now_ms() / 1000, now_ms() % 1000);
	va_list ap; va_start(ap, f); n += vfmt(line + n, sizeof line - n - 1, f, ap); va_end(ap);
	line[n++] = '\n'; line[n] = 0;
	if (log_lock(200)) {
		if (loglen + n < (int)sizeof logbuf) { memcpy(logbuf + loglen, line, n); loglen += n; }
		log_unlock();
	}
	if (!pw_quiet && g_cfg.usb && usb_connected()) {
		usbAsyncWrite(ASYNC_STDOUT, "[link] ", 7);
		usbAsyncWrite(ASYNC_STDOUT, line + 0, n);
	}
}

/* Memory Stick writes inside the link (xfer writer, shell file commands): one at a time, so two of them can
 * never have the same file open for writing, and a cut-off PUT is never closed / removed while the writer is
 * still inside a write (see link.h). */
static SceUID iosema = -1;
int link_io_lock(unsigned ms) {
	if (iosema < 0) return 1;
	SceUInt to = ms * 1000;
	return sceKernelWaitSema(iosema, 1, ms ? &to : NULL) >= 0;
}
void link_io_unlock(void) { if (iosema >= 0) sceKernelSignalSema(iosema, 1); }

/* ---- config: <bootdir>/link.ini, "key=0|1" lines ---- */
static void cfg_load(void) {
	char p[160], buf[1024];
	log_path(p, sizeof p, "link.ini");
	SceUID fd = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (fd < 0) return;
	int n = sceIoRead(fd, buf, sizeof buf - 1);
	sceIoClose(fd);
	if (n <= 0) return;
	buf[n] = 0;
	static const struct { const char *k; int *v; } keys[] = {
		{"usb", &g_cfg.usb}, {"shell", &g_cfg.shell}, {"tty", &g_cfg.tty}, {"crash", &g_cfg.crash},
		{"powercb", &g_cfg.powercb}, {"psplink_kprintf", &g_cfg.psplink_kprintf},
		{"psplink_excpatch", &g_cfg.psplink_excpatch}, {"psplink_umd", &g_cfg.psplink_umd},
		{"xfer", &g_xfer}, {"user_shell", &u_shell}, {"user_tty", &u_tty}, {"user_crash", &u_crash},
	};
	for (char *l = buf; l && *l; ) {
		char *nl = strchr(l, '\n');
		if (nl) *nl = 0;
		while (*l == ' ' || *l == '\t') l++;
		if (*l != '#')
			for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
				int kl = strlen(keys[i].k);
				if (!strncmp(l, keys[i].k, kl) && l[kl] == '=') *keys[i].v = (l[kl + 1] == '1');
			}
		if (*l != '#') {   /* numbers: xfer engine */
			static const struct { const char *k; int *v; } nkeys[] = { {"xfer_chunk", &g_xfer_chunk_kb}, {"xfer_bufs", &g_xfer_bufs}, {"xfer_req", &g_tun_req_kb}, {"xfer_trace", &g_xfer_trace} };
			for (unsigned i = 0; i < sizeof nkeys / sizeof nkeys[0]; i++) {
				int kl = strlen(nkeys[i].k);
				if (!strncmp(l, nkeys[i].k, kl) && l[kl] == '=') *nkeys[i].v = strtoul(l + kl + 1, NULL, 10);
			}
		}
		l = nl ? nl + 1 : 0;
	}
}

/* ---- [USB] our link on the bus ---- */
static volatile int usb_on;
int link_usb_up(char *out, int n) {
	int a = sceUsbStart(PSP_USBBUS_DRIVERNAME, 0, 0);      /* [USB] bus driver (0x80243001 = already started) */
	int b = sceUsbStart(HOSTFSDRIVER_NAME, 0, 0);          /* [USB] our function driver (usb_hostfs.c start_func) */
	int c = sceUsbActivate(HOSTFSDRIVER_PID);              /* [USB] PID 0x1C9 on the bus: the PC sees 054c:01c9 */
	usb_on = 1;
	link_net_release();                                    /* pspurp_wnet may attach again (its event flags exist) */
	if (out) fmt(out, n, "bus start %08X, hostfs start %08X, activate %08X, state %03X", a, b, c, sceUsbGetState());
	return c;
}
int link_usb_down(char *out, int n) {
	int w = link_net_hold();   /* WiFi session cut before stop_func deletes what it runs on (net_xport.c) */
	int s = sceUsbGetState();
	int a = (s & PSP_USB_ACTIVATED) ? sceUsbDeactivate(HOSTFSDRIVER_PID) : 0;   /* [USB] */
	int b = sceUsbStop(HOSTFSDRIVER_NAME, 0, 0);                                 /* [USB] usb_hostfs.c stop_func */
	int c = sceUsbStop(PSP_USBBUS_DRIVERNAME, 0, 0);                             /* [USB] bus driver */
	usb_on = 0;
	if (out) fmt(out, n, "state %03X: deactivate %08X, hostfs stop %08X, bus stop %08X%s", s, a, b, c, w ? ", wifi session cut" : "");
	return b;
}

/* ---- [POWER] suspend / resume ---- */
static SceUID pw_cb = -1;
static int pw_slot = -1;
static volatile int pw_flags, pw_down, pw_susp, pw_events;
static volatile unsigned pw_resume_t, pw_switch_t;
static char pw_stop_txt[120];
static int power_cb(int unknown, int flags, void *arg) {
	(void)unknown; (void)arg;
	pw_flags = flags;
	pw_events++;
	if (!(flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY | PSP_POWER_CB_POWER_SWITCH | PSP_POWER_CB_RESUMING | PSP_POWER_CB_RESUME_COMPLETE)))
		logf_("power: callback flags %08X (event %d)", flags, pw_events);
	if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY | PSP_POWER_CB_POWER_SWITCH)) {
		if (flags & (PSP_POWER_CB_SUSPENDING | PSP_POWER_CB_STANDBY)) pw_susp = 1;
		if (!pw_down) {
			/* observable before anything stops: the line goes to the PC (stdout channel, still linked) and is
			 * appended to link.log now (open + write + close, as the launcher does in its callback) */
			char l[120];
			fmt(l, sizeof l, "power: callback flags %08X (suspend side, events %d): stopping usb (state %03X)", flags, pw_events, sceUsbGetState());
			logf_("%s", l);   /* -> PC while pw_quiet is 0 */
			log_flush();
			remote_abort();   /* injected input off before the sleep */
			pw_quiet = 1;   /* no log file / USB writes from now on */
			pw_switch_t = now_ms() | 1;
			pw_down = 1;
			if (g_cfg.usb && usb_on) link_usb_down(pw_stop_txt, sizeof pw_stop_txt);   /* [USB] inside [POWER] */
			else fmt(pw_stop_txt, sizeof pw_stop_txt, "usb %s: nothing stopped", g_cfg.usb ? "already down" : "off");
		}
		pw_quiet = 1;
		logf_("power: callback flags %08X (suspend side): %s", flags, pw_stop_txt);
	}
	if (flags & PSP_POWER_CB_RESUMING) logf_("power: callback flags %08X (resuming)", flags);
	if (flags & PSP_POWER_CB_RESUME_COMPLETE) {
		pw_susp = 0;
		pw_resume_t = now_ms() | 1;
		logf_("power: callback flags %08X (resume complete): USB back at +1.2 s", flags);
	}
	return 0;
}
static int power_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	pw_cb = sceKernelCreateCallback("PURPLinkPower", power_cb, NULL);
	int r = pw_cb >= 0 ? scePowerRegisterCallback(-1, pw_cb) : pw_cb;   /* [POWER] */
	pw_slot = r;
	for (int slot = 15; pw_cb >= 0 && r < 0 && slot >= 0; slot--) { r = scePowerRegisterCallback(slot, pw_cb); pw_slot = slot; }
	if (r < 0) pw_slot = -1;
	logf_("power: callback registered: %08X (slot %d)", r, pw_slot);
	log_flush();
	for (;;) {
		sceKernelDelayThreadCB(100000);   /* CB: the power callback runs in this thread */
		unsigned t = now_ms();
		if (pw_resume_t && t - pw_resume_t >= 1200) {
			char b[160] = "usb off";
			pw_resume_t = 0;
			if (g_cfg.usb && pw_down) link_usb_up(b, sizeof b);   /* [USB] */
			pw_down = 0;
			pw_quiet = 0;
			logf_("power: resumed: link restarted: %s", b);
			log_flush();
		}
		/* the switch moved but no suspend followed within 10 s: everything back */
		if (pw_down && !pw_susp && !pw_resume_t && pw_switch_t && t - pw_switch_t >= 10000) {
			char b[160] = "usb off";
			if (g_cfg.usb) link_usb_up(b, sizeof b);   /* [USB] */
			pw_down = 0; pw_quiet = 0; pw_switch_t = 0;
			logf_("power: switch without a sleep: link restarted: %s", b);
			log_flush();
		}
		if (!pw_quiet && loglen) log_flush();
	}
	return 0;
}

/* ---- F3 tty: stdout/stderr of every program -> the PC (PSPLink stdio.c without its sceIoClose hook /
 * IoFileMgrForKernel patch). An io driver "tty" + sceIoReopen of the standard fds; no kernel patches. ---- */
static SceUID tty_sema = -1;
static int tty_open(PspIoDrvFileArg *arg, char *file, int mode, SceMode mask) {
	(void)file; (void)mode; (void)mask;
	return (arg->fs_num <= 2) ? 0 : SCE_KERNEL_ERROR_NOFILE;
}
static int tty_ok(PspIoDrvArg *arg) { (void)arg; return 0; }
static int tty_read(PspIoDrvFileArg *arg, char *data, int len) { (void)arg; (void)data; (void)len; return 0; }
static int tty_write(PspIoDrvFileArg *arg, const char *data, int len) {
	if (pw_quiet || !usb_connected()) return len;
	sceKernelWaitSema(tty_sema, 1, 0);
	usbAsyncWrite(arg->fs_num == 2 ? ASYNC_STDERR : ASYNC_STDOUT, data, len);
	sceKernelSignalSema(tty_sema, 1);
	return len;
}
static PspIoDrvFuncs tty_funcs = { .IoInit = tty_ok, .IoExit = tty_ok, .IoOpen = tty_open, .IoRead = tty_read, .IoWrite = tty_write };
static PspIoDrv tty_driver = { "tty", 0x10, 0x800, "TTY", &tty_funcs };
extern int sceKernelStdin(void);
static void tty_init(void) {
	sceIoDelDrv("tty");
	int a = sceIoAddDrv(&tty_driver);
	tty_sema = sceKernelCreateSema("PURPLinkTty", 0, 1, 1, NULL);
	int b = sceIoReopen("tty0:", PSP_O_RDONLY, 0777, sceKernelStdin());
	int c = sceKernelStdoutReopen("tty1:", PSP_O_WRONLY, 0777);
	int d = sceKernelStderrReopen("tty2:", PSP_O_WRONLY, 0777);
	logf_("tty: driver %08X, stdin %08X, stdout %08X, stderr %08X", a, b, c, d);
}

/* ---- PSPLink extras, only for bisecting (all off by default) ---- */
#define DEBUG_REG_KPRINTF_ENABLE 0x00001000
extern int sceKernelRemoveByDebugSection;
static unsigned *debug_register(void) {   /* PSPLink util.c get_debug_register: sysmem's debug flag word */
	unsigned *d = (unsigned *)(0x80000000 | (((unsigned)&sceKernelRemoveByDebugSection & 0x03FFFFFF) << 2));
	return (unsigned *)(((d[0] & 0xFFFF) << 16) + (short)(d[2] & 0xFFFF));
}
static int dummy_exc(void) { return 0; }
struct SceLibraryEntryTable;
static void psplink_extras(void) {
	if (g_cfg.psplink_kprintf) {
		sceKernelRegisterDebugPutchar(NULL);                 /* [KPATCH] like PSPLink main.c */
		unsigned *r = debug_register();
		unsigned before = *r;
		*r |= DEBUG_REG_KPRINTF_ENABLE;                       /* [KPATCH] sysmem debug flags (enable_kprintf(1)) */
		logf_("psplink extra: kprintf: putchar NULL, debug reg %08X: %08X -> %08X", (unsigned)r, before, *r);
	}
	if (g_cfg.psplink_excpatch) {
		/* [KPATCH] PSPLink psplinkPatchException: the export of RegisterDefaultExceptionHandler -> a dummy */
		SceModule *m = sceKernelFindModuleByName("sceExceptionManager");
		unsigned *hit = 0;
		if (m) {
			unsigned char *ent = m->ent_top;
			for (int i = 0; i < m->ent_size; ) {
				struct { const char *name; unsigned short ver, attr; unsigned char len, vc; unsigned short sc; unsigned *tab; } *e = (void *)(ent + i);
				if (e->name && !strcmp(e->name, "ExceptionManagerForKernel")) {
					for (int k = 0; k < e->sc; k++) if (e->tab[k] == 0x565C0B0E) hit = &e->tab[k + e->sc + e->vc];
					break;
				}
				if (!e->len) break;
				i += e->len * 4;
			}
		}
		if (hit) {
			int intc = pspSdkDisableInterrupts();
			*hit = (unsigned)dummy_exc;
			sceKernelDcacheWritebackInvalidateRange(hit, 4);
			sceKernelIcacheInvalidateRange(hit, 4);
			pspSdkEnableInterrupts(intc);
		}
		logf_("psplink extra: exception export patch %s", hit ? "done" : "NOT FOUND");
	}
	if (g_cfg.psplink_umd) logf_("psplink extra: sceUmdActivate %08X", sceUmdActivate(1, "disc0:"));
}

/* ---- [LOADEXEC] ---- */
static struct { char eboot[160]; char args[400]; int n; } le;
static int loadexec_thread(SceSize a, void *p) {
	(void)a; (void)p;
	sceKernelDelayThread(300000);   /* pspsh gets its answer first */
	char b[160] = "usb off";
	if (g_xfer) xfer_stop();                     /* no xfer thread may outlive the USB stop */
	if (g_cfg.usb) link_usb_down(b, sizeof b);   /* [USB] a clean stop before the kernel reboots */
	logf_("loadexec %s (%d arg bytes): %s", le.eboot, le.n, b);
	log_flush();
	struct SceKernelLoadExecVSHParam prm;
	memset(&prm, 0, sizeof prm);
	prm.size = sizeof prm;
	prm.args = le.n;
	prm.argp = le.args;
	prm.key = "game";
	/* no sceKernelSuspendAllUserThreads() here: LoadExec suspends them itself, after every user module's
	 * module_reboot_before. Suspended first, the net libraries' (and pspurp_wnet's) reboot-before waited on their
	 * own suspended threads: the shell's `exit` over WiFi froze the Slim in the launcher (2026-12-11 09:07, no
	 * 'reboot:' line in wnet.log, power switch needed) */
	int r = sceKernelLoadExecVSHMs2(le.eboot, &prm);   /* [LOADEXEC] */
	logf_("loadexec failed %08X", r);
	if (g_cfg.usb) link_usb_up(b, sizeof b);
	log_flush();
	return 0;
}
void link_loadexec(const char *eboot, int argc, char **argv) {
	strncpy(le.eboot, eboot, sizeof le.eboot - 1);
	le.n = 0;
	for (int i = 0; i < argc; i++) {
		int l = strlen(argv[i]) + 1;
		if (le.n + l > (int)sizeof le.args) break;
		memcpy(le.args + le.n, argv[i], l);
		le.n += l;
	}
	SceUID th = sceKernelCreateThread("PURPLinkExec", loadexec_thread, 8, 0x2000, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
}

void link_status(void (*out)(const char *line)) {
	char l[200];
	fmt(l, sizeof l, "pspurp-link %s  boot %s  cwd %s  loaded by %s  mode %s", LINK_VERSION, g_bootfile, g_cwd, g_pspurp ? "launcher/menu" : "bootstrap", g_user ? "user" : "dev");
	out(l);
	fmt(l, sizeof l, "flags: usb=%d shell=%d tty=%d crash=%d powercb=%d psplink_kprintf=%d psplink_excpatch=%d psplink_umd=%d",
	    g_cfg.usb, g_cfg.shell, g_cfg.tty, g_cfg.crash, g_cfg.powercb, g_cfg.psplink_kprintf, g_cfg.psplink_excpatch, g_cfg.psplink_umd);
	out(l);
	fmt(l, sizeof l, "usb state %03X, power slot %d, events %d, last flags %08X, crashes %d", sceUsbGetState(), pw_slot, pw_events, pw_flags, exc_count());
	out(l);
}

/* ---- start ---- */
static char argbuf[512];
static int argn;
static int main_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	char *argv[8]; int argc = 0;
	for (int i = 0; i < argn && argc < 8; i += strlen(argbuf + i) + 1) argv[argc++] = argbuf + i;
	if (argc > 0 && strchr(argv[0], '/')) {
		strncpy(g_bootfile, argv[0], sizeof g_bootfile - 1);
		strncpy(g_bootdir, argv[0], sizeof g_bootdir - 1);
		*(strrchr(g_bootdir, '/') + 1) = 0;
	}
	if (argc > 1 && argv[1][0]) strncpy(g_cwd, argv[1], sizeof g_cwd - 1);
	g_pspurp = argc > 2 && !strcmp(argv[2], "pspurp");
	logsema = sceKernelCreateSema("PURPLinkLog", 0, 1, 1, NULL);
	iosema = sceKernelCreateSema("PURPLinkIO", 0, 1, 1, NULL);
	cardio_init();
	log_rotate_locked(65536);   /* link.log over 64 KB -> link.log.old (no other thread yet) */
	cfg_load();
	/* argv[3]: "user" = the everyday link the launcher / menu load for everyone while the cable is in: host0: +
	 * its own power callback; shell, tty and crash capture only when link.ini says user_<flag>=1, the PSPLink
	 * bisect extras never. "dev" (developer mode) or nothing (bootstrap EBOOT) = link.ini as it is. */
	g_user = argc > 3 && !strcmp(argv[3], "user");
	if (g_user) {
		g_cfg.shell = u_shell; g_cfg.tty = u_tty; g_cfg.crash = u_crash;
		g_cfg.psplink_kprintf = g_cfg.psplink_excpatch = g_cfg.psplink_umd = 0;
	}
	logf_("---- pspurp-link %s start: boot %s, loaded by %s, mode %s", LINK_VERSION, g_bootfile,
	      g_pspurp ? "launcher/menu" : "bootstrap", g_user ? "user" : argc > 3 ? argv[3] : "dev");
	logf_("card: write lock %s; free user %u KB, kernel %u KB", cardio_shared() ? "shared with the menu plugin" : "local (no menu plugin)",
	      cardio_user_free_kb(), cardio_kernel_free_kb());
	logf_("flags: usb=%d shell=%d tty=%d crash=%d powercb=%d psplink_kprintf=%d psplink_excpatch=%d psplink_umd=%d",
	      g_cfg.usb, g_cfg.shell, g_cfg.tty, g_cfg.crash, g_cfg.powercb, g_cfg.psplink_kprintf, g_cfg.psplink_excpatch, g_cfg.psplink_umd);
	if (g_cfg.usb) {
		int r = link_usb_register();   /* [USB] driver known to the bus driver, hardware untouched */
		char b[160];
		link_usb_up(b, sizeof b);      /* [USB] */
		logf_("usb: register %08X, %s", r, b);
	} else logf_("usb: off (no USB driver, no host0:)");
	if (g_cfg.tty && g_cfg.usb) tty_init();
	if (g_cfg.crash) exc_init();       /* [EXC] */
	psplink_extras();
	if (g_cfg.powercb) {
		SceUID th = sceKernelCreateThread("PURPLinkPower", power_thread, 0x11, 0x2000, 0, NULL);
		if (th >= 0) sceKernelStartThread(th, 0, NULL);
	} else logf_("power: no callback (powercb=0): nobody in the link stops USB at suspend");
	for (int i = 3; i < argc; i++) {
		if (!strncmp(argv[i], "busy=", 5)) xfer_set_busy(argv[i] + 5);   /* the running game's folder */
		if (!strncmp(argv[i], "status=0x", 9)) {   /* the launcher's progress struct (xfer_status.h) */
			unsigned a = 0;
			for (const char *c = argv[i] + 9; *c; c++) a = a * 16 + (unsigned)(*c <= '9' ? *c - '0' : (*c | 32) - 'a' + 10);
			xfer_set_status(a);
		}
	}
	if (g_cfg.usb && g_xfer) xfer_start();   /* batch transfer engine (tunnel), also in user mode */
	log_flush();
	if (g_cfg.shell && g_cfg.usb) shell_start();   /* never returns */
	sceKernelExitDeleteThread(0);
	return 0;
}

int module_start(SceSize args, void *argp) {
	argn = args < sizeof argbuf ? (int)args : (int)sizeof argbuf - 1;
	if (argp && argn) memcpy(argbuf, argp, argn);
	argbuf[argn] = 0;
	SceUID th = sceKernelCreateThread("PURPLink", main_thread, 0x10, 0x4000, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
	return 0;
}

int module_stop(SceSize args, void *argp) {
	(void)args; (void)argp;
	if (g_xfer) xfer_stop();
	remote_stop();
	if (pw_slot >= 0) scePowerUnregisterCallback(pw_slot);   /* [POWER] */
	if (g_cfg.usb) { link_usb_down(0, 0); link_usb_unregister(); }   /* [USB] */
	if (g_cfg.crash) exc_release();   /* [EXC] */
	return 0;
}
