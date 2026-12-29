/* F4 crash capture. BSD. exception_asm.S (PSPLink, unchanged) saves the registers of the faulting thread into a
 * free g_psplinkContext slot, switches that thread to kernel mode and calls psplinkTrap() on it. We record the
 * context, wake the report thread and keep the faulting thread asleep (halted, like PSPLink). The report
 * ("Exception - ..." / "EPC - 0x" / "ra:0x" / "TextAddr: 0x", what psplink-host/crash-decode.py reads) goes to
 * the pspsh shell, the PC's stdout, host0:/crash/crash-<ms>.txt, link.log; the 16 KB above $sp goes to
 * host0:/crash/stack-<ms>.bin (or <bootdir>/crash-stack.bin when no PC is linked). */
#include <pspkernel.h>
#include <pspsdk.h>
#include <string.h>
#include "link.h"
int sceKernelRegisterDefaultExceptionHandler(void *func);
int sceKernelReleaseDefaultExceptionHandler(void *func);

typedef struct {
	unsigned frame[6];
	unsigned r[32];
	unsigned status, lo, hi, badvaddr, cause, epc;
	float fpr[32];
	unsigned fsr, fir, frame_ptr, unused;
	unsigned cop0[15];
	unsigned prid, type;
	int pad;
	float vfpu[128];
} RegBlock;   /* PSPLink PsplinkRegBlock: the layout exception_asm.S writes */
struct PsplinkContext {
	int valid;
	struct PsplinkContext *pNext;
	RegBlock regs;
	SceUID thid;
	unsigned drcntl;
	int cont, error;
};
#define NCTX 4
struct PsplinkContext g_psplinkContext[NCTX] __attribute__((aligned(16)));
extern int _psplinkExType;
void psplinkDefaultExHandler(void);

static volatile struct PsplinkContext *g_last;
static volatile int g_count, g_pending;
static SceUID g_evf = -1;
static int registered;
int exc_count(void) { return g_count; }

/* runs on the faulting thread (kernel mode, interrupts enabled below) */
struct PsplinkContext *psplinkTrap(struct PsplinkContext *ctx) {
	if (sceKernelIsIntrContext()) for (;;) {}   /* PSPLink does the same: cannot report from an interrupt */
	ctx->thid = sceKernelGetThreadId();
	asm volatile("mfc0 $v0, $12\n ori $v0, $v0, 1\n mtc0 $v0, $12\n nop\n" ::: "v0");
	g_last = ctx;
	g_count++;
	g_pending = 1;
	sceKernelSetEventFlag(g_evf, 1);
	for (;;) sceKernelSleepThread();   /* halted; `reset` recovers */
	return ctx;
}

static const char *cause_txt[32] = {
	"Interrupt", "TLB modification", "TLB load/inst fetch", "TLB store", "Address load/inst fetch",
	"Address store", "Bus error (instr)", "Bus error (data)", "Syscall", "Breakpoint", "Reserved instruction",
	"Coprocessor unusable", "Arithmetic overflow", "Unknown 13", "Unknown 14", "FPU Exception"};
static const char *rn[32] = {"zr","at","v0","v1","a0","a1","a2","a3","t0","t1","t2","t3","t4","t5","t6","t7",
	"s0","s1","s2","s3","s4","s5","s6","s7","t8","t9","k0","k1","gp","sp","fp","ra"};

static int mod_at(unsigned addr, SceKernelModuleInfo *mi) {
	SceUID ids[128]; int n = 0;
	if (sceKernelGetModuleIdList(ids, sizeof ids, &n) < 0) return -1;
	for (int i = 0; i < n && i < 128; i++) {
		memset(mi, 0, sizeof *mi); mi->size = sizeof *mi;
		if (sceKernelQueryModuleInfo(ids[i], mi) < 0) continue;
		if (addr >= mi->text_addr && addr < mi->text_addr + mi->text_size) return ids[i];
	}
	return -1;
}

static char rep[2048];
static int replen;
static void rep_add(const char *l) {
	int n = strlen(l);
	if (replen + n + 2 < (int)sizeof rep) { memcpy(rep + replen, l, n); replen += n; rep[replen++] = '\n'; rep[replen] = 0; }
}
static void build(void) {
	volatile struct PsplinkContext *c = g_last;
	RegBlock *r = (RegBlock *)&c->regs;
	char l[200];
	replen = 0; rep[0] = 0;
	unsigned code = (r->cause >> 2) & 31;
	fmt(l, sizeof l, "Exception - %s", code < 16 ? cause_txt[code] : "Unknown"); rep_add(l);
	SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
	sceKernelReferThreadStatus(c->thid, &ti);
	fmt(l, sizeof l, "Thread ID - 0x%08X", c->thid); rep_add(l);
	fmt(l, sizeof l, "Th Name   - %s", ti.name); rep_add(l);
	SceKernelModuleInfo mi;
	int mid = mod_at(r->epc, &mi);
	if (mid < 0) mid = mod_at(r->r[31], &mi);
	if (mid >= 0) {
		fmt(l, sizeof l, "Module ID - 0x%08X", mid); rep_add(l);
		fmt(l, sizeof l, "Mod Name  - %s", mi.name); rep_add(l);
		fmt(l, sizeof l, "TextAddr: 0x%08X - TextSize: 0x%08X", mi.text_addr, mi.text_size); rep_add(l);
	}
	fmt(l, sizeof l, "EPC       - 0x%08X", r->epc); rep_add(l);
	fmt(l, sizeof l, "Cause     - 0x%08X", r->cause); rep_add(l);
	fmt(l, sizeof l, "Status    - 0x%08X", r->status); rep_add(l);
	fmt(l, sizeof l, "BadVAddr  - 0x%08X", r->badvaddr); rep_add(l);
	for (int i = 0; i < 32; i += 4) {
		fmt(l, sizeof l, "%s:0x%08X %s:0x%08X %s:0x%08X %s:0x%08X", rn[i], r->r[i], rn[i+1], r->r[i+1], rn[i+2], r->r[i+2], rn[i+3], r->r[i+3]);
		rep_add(l);
	}
}

static int readable(unsigned a, unsigned n) {
	unsigned p = a & 0x1FFFFFFF;   /* strip cache / kernel bits */
	return (p >= 0x08000000 && p + n <= 0x0C000000) || (p >= 0x00010000 && p + n <= 0x00014000);
}
static void save_stack(unsigned t) {
	volatile struct PsplinkContext *c = g_last;
	unsigned sp = c->regs.r[29] & ~3u, n = 0x4000;
	while (n && !readable(sp, n)) n -= 0x100;
	char p[160], l[200];
	int linked = usb_connected();
	if (linked) { sceIoMkdir("host0:/crash", 0777); fmt(p, sizeof p, "host0:/crash/stack-%u.bin", t); }
	else fmt(p, sizeof p, "%scrash-stack.bin", g_bootdir);
	SceUID fd = n ? sceIoOpen(p, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777) : -1;
	int w = fd >= 0 ? sceIoWrite(fd, (void *)sp, n) : fd;
	if (fd >= 0) sceIoClose(fd);
	fmt(l, sizeof l, "Stack dump - %s (%d bytes from sp 0x%08X)", p, w, sp);
	rep_add(l);
	rep_add("Thread halted (pspurp-link); handed on to the PSPURP menu (back to the launcher) when it runs, else `reset` restarts the link, `exit` the PSPURP launcher");
	if (linked) {
		fmt(p, sizeof p, "host0:/crash/crash-%u.txt", t);
		fd = sceIoOpen(p, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
		if (fd >= 0) { sceIoWrite(fd, rep, replen); sceIoClose(fd); }
	}
}

static void out_sh(const char *l) { sh("%s\n", l); }

/* After the report the crash goes on to the PSPURP menu plugin (library PspurpCrash, as the card lock in cardio.c):
 * it logs it to menu.log and LoadExecs the launcher (pspurp-return=crash), or halts in the launcher / without one.
 * Our handler is registered after the menu's and so comes first in the system's chain; without this hand-on a
 * game crash in developer mode stayed halted on its screen. Only the first crash of a boot is handed on. No menu
 * plugin (PSPLink-only boot): the thread stays halted for `reset` / `exit` as before. */
void *sctrlHENFindFunction(const char *modname, const char *libname, u32 nid);
static void hand_on(int count) {
	if (count != 1) return;
	int (*ret)(const unsigned *, int, const char *) =
		(int (*)(const unsigned *, int, const char *))sctrlHENFindFunction("pspurp_menu", "PspurpCrash", 0x39739F30);
	if (!ret) { logf_("crash: no pspurp_menu crash return: thread halted"); log_flush(); return; }
	volatile struct PsplinkContext *c = g_last;
	unsigned r[6] = { (unsigned)c->thid, c->regs.cause, c->regs.epc, c->regs.r[31], c->regs.badvaddr, c->regs.r[29] };
	int rc = ret(r, 6, "pspurp-link");
	logf_("crash: handed to pspurp_menu (%d)%s", rc, rc == 0 ? ": it returns to the launcher or halts" : "");
	if (usb_connected()) sh("crash: handed to pspurp_menu (%d)\n", rc);
	log_flush();
}
void exc_print(void (*out)(const char *line)) {
	if (!g_count) { out("No exception occurred"); return; }
	char *s = rep;
	while (*s) {
		char *e = strchr(s, '\n');
		if (e) *e = 0;
		out(s);
		if (!e) break;
		*e = '\n';
		s = e + 1;
	}
}
static int report_thread(SceSize a, void *p) {
	(void)a; (void)p;
	for (;;) {
		u32 bits;
		sceKernelWaitEventFlag(g_evf, 1, PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, &bits, NULL);
		if (!g_pending) continue;
		g_pending = 0;
		unsigned t = now_ms();
		build();
		save_stack(t);
		logf_("crash #%d:\n%s", g_count, rep);
		if (usb_connected()) {
			usbAsyncWrite(2 /* ASYNC_STDOUT */, rep, replen);
			exc_print(out_sh);
		}
		log_flush();
		hand_on(g_count);
	}
	return 0;
}

void exc_init(void) {
	memset(g_psplinkContext, 0, sizeof g_psplinkContext);
	for (int i = 0; i < NCTX - 1; i++) g_psplinkContext[i].pNext = &g_psplinkContext[i + 1];
	g_evf = sceKernelCreateEventFlag("PURPLinkExc", 0, 0, NULL);
	SceUID th = sceKernelCreateThread("PURPLinkCrash", report_thread, 0x10, 0x4000, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
	int r = sceKernelRegisterDefaultExceptionHandler((void *)psplinkDefaultExHandler);   /* [EXC] */
	registered = r >= 0;
	logf_("crash: default exception handler registered: %08X", r);
}
void exc_release(void) {
	if (registered) sceKernelReleaseDefaultExceptionHandler((void *)psplinkDefaultExHandler);   /* [EXC] */
}
