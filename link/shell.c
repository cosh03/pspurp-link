/* F2 shell: PSPLink's pspsh wire format on async channel 0 (argv NUL-separated, 0x01 ends a command; answers
 * framed 0xFF <code> text 0xFE: 0xFD success, 0xFC error, 0xFB cwd). Only the commands PSPURP tooling uses. BSD. */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspsysmem_kernel.h>
#include <string.h>
#include <stdlib.h>
#include "link.h"
#include "usbhostfs.h"
#include "usbasync.h"
#include "pspurp_home.h"

static struct AsyncEndpoint g_endp;

void sh_raw(const void *d, int n) { if (usb_connected()) usbAsyncWrite(ASYNC_SHELL, d, n); }
void sh(const char *f, ...) {
	char a[1024], b[1100];
	va_list ap; va_start(ap, f); int n = vfmt(a, sizeof a, f, ap); va_end(ap);
	int m = 0;
	b[m++] = (char)0xFF;   /* pspsh shows only framed text: 0xFF <text> 0xFE (PSPLink SHELL_PRINT) */
	for (int i = 0; i < n && m < (int)sizeof b - 3; i++) { if (a[i] == '\n') b[m++] = '\r'; b[m++] = a[i]; }
	b[m++] = (char)0xFE;
	sh_raw(b, m);
}
static void frame(int code, const char *f, unsigned v) {
	char a[200]; int n = 0;
	a[n++] = (char)0xFF; a[n++] = (char)code;
	n += fmt(a + n, sizeof a - n - 1, f, v);
	a[n++] = (char)0xFE;
	sh_raw(a, n);
}
static void cwd_frame(void) {
	char a[200]; int n = 0;
	a[n++] = (char)0xFF; a[n++] = (char)0xFB;
	n += fmt(a + n, sizeof a - n - 1, "%s", g_cwd);
	a[n++] = (char)0xFE;
	sh_raw(a, n);
}
static void out_line(const char *l) { sh("%s\n", l); }

static void resolve(const char *in, char *out, int n) {
	if (strchr(in, ':')) { strncpy(out, in, n - 1); out[n - 1] = 0; return; }
	int l = strlen(g_cwd);
	if (in[0] == '/') { const char *c = strchr(g_cwd, ':'); int d = c ? c - g_cwd + 1 : 0; fmt(out, n, "%.*s%s", d, g_cwd, in); return; }
	fmt(out, n, "%s%s%s", g_cwd, (l && g_cwd[l - 1] == '/') ? "" : "/", in);
}
static unsigned num(const char *s) { return strtoul(s, NULL, 0); }

#define OK 0
#define ERR 1
static int c_ld(int argc, char **argv) {
	char path[200], args[600]; int n;
	resolve(argv[1], path, sizeof path);
	n = strlen(path) + 1; memcpy(args, path, n);
	for (int i = 2; i < argc; i++) { int l = strlen(argv[i]) + 1; if (n + l > (int)sizeof args) break; memcpy(args + n, argv[i], l); n += l; }
	SceUID id = sceKernelLoadModule(path, 0, NULL);
	int st = 0, r = id;
	if (id >= 0) r = sceKernelStartModule(id, n, args, &st, NULL);
	if (r < 0) { sh("Failed to Load/Start module '%s' Error: 0x%08X\n", path, r); return ERR; }
	SceKernelModuleInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
	sceKernelQueryModuleInfo(id, &mi);
	sh("Load/Start %s UID: 0x%08X Name: %s\n", path, id, mi.name);
	logf_("shell: ld %s -> UID %08X (%s)", path, id, mi.name);
	return OK;
}
static int c_modlist(int argc, char **argv) {
	(void)argc; (void)argv;
	SceUID ids[128]; int n = 0;
	sceKernelGetModuleIdList(ids, sizeof ids, &n);
	for (int i = 0; i < n && i < 128; i++) {
		SceKernelModuleInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
		if (sceKernelQueryModuleInfo(ids[i], &mi) >= 0) sh("UID: 0x%08X Attr: %04X - Name: %s\n", ids[i], mi.attribute, mi.name);
	}
	return OK;
}
static int c_modinfo(int argc, char **argv) {
	(void)argc;
	SceUID id = num(argv[1]);
	if (argv[1][0] == '@' || !(argv[1][0] >= '0' && argv[1][0] <= '9')) {
		SceModule *m = sceKernelFindModuleByName(argv[1][0] == '@' ? argv[1] + 1 : argv[1]);
		id = m ? m->modid : -1;
	}
	SceKernelModuleInfo mi; memset(&mi, 0, sizeof mi); mi.size = sizeof mi;
	int r = sceKernelQueryModuleInfo(id, &mi);
	if (r < 0) { sh("Could not query module 0x%08X (%08X)\n", id, r); return ERR; }
	sh("UID: 0x%08X Attr: 0x%04X - Name: %s\nEntry: 0x%08X - GP: 0x%08X - TextAddr: 0x%08X\nTextSize: 0x%08X - DataSize: 0x%08X - BssSize: 0x%08X\n",
	   id, mi.attribute, mi.name, mi.entry_addr, mi.gp_value, mi.text_addr, mi.text_size, mi.data_size, mi.bss_size);
	return OK;
}
static int c_meminfo(int argc, char **argv) {
	(void)argc; (void)argv;
	for (int p = 1; p <= 5; p++) {
		int t = sceKernelPartitionTotalFreeMemSize(p), m = sceKernelPartitionMaxFreeMemSize(p);
		if (t >= 0) sh("Partition %d: Free %d (%d KB), Max free block %d\n", p, t, t / 1024, m);
	}
	return OK;
}
static int c_thlist(int argc, char **argv) {
	(void)argc; (void)argv;
	SceUID ids[128]; int n = 0;
	sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, 128, &n);
	for (int i = 0; i < n && i < 128; i++) {
		SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
		if (sceKernelReferThreadStatus(ids[i], &ti) >= 0)
			sh("UID: 0x%08X - Name: %s - Attr %08X - Status %d - Pri %d - Entry 0x%08X\n", ids[i], ti.name, ti.attr, ti.status, ti.currentPriority, (unsigned)ti.entry);
	}
	return OK;
}
static int c_exprint(int argc, char **argv) { (void)argc; (void)argv; exc_print(out_line); return OK; }
static int c_exlist(int argc, char **argv) { (void)argc; (void)argv; sh("Exceptions: %d\n", exc_count()); if (exc_count()) exc_print(out_line); return OK; }
static int c_memprot(int argc, char **argv) { (void)argc; (void)argv; sh("pspurp-link: no memory protection (savemem reads RAM directly)\n"); return OK; }
static int c_savemem(int argc, char **argv) {
	(void)argc;
	unsigned a = num(argv[1]), n = num(argv[2]);
	unsigned p = a & 0x1FFFFFFF;
	if (!((p >= 0x08000000 && p + n <= 0x0C000000) || (p >= 0x00010000 && p + n <= 0x00014000) || (p >= 0x04000000 && p + n <= 0x04200000))) {
		sh("savemem: 0x%08X+%u not in RAM/VRAM/scratchpad\n", a, n); return ERR;
	}
	char path[200]; resolve(argv[3], path, sizeof path);
	SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) { sh("savemem: open %s %08X\n", path, fd); return ERR; }
	int w = sceIoWrite(fd, (void *)a, n);
	sceIoClose(fd);
	sh("Saved %d bytes to %s\n", w, path);
	return w == (int)n ? OK : ERR;
}
static int c_cd(int argc, char **argv) {
	char p[200];
	if (argc < 2) { cwd_frame(); return OK; }
	if (!strcmp(argv[1], ".")) { cwd_frame(); return OK; }
	resolve(argv[1], p, sizeof p);
	SceUID d = sceIoDopen(p);
	if (d < 0) { sh("cd: %s: %08X\n", p, d); return ERR; }
	sceIoDclose(d);
	int l = strlen(p);
	if (l && p[l - 1] != '/' && l < (int)sizeof p - 1) { p[l] = '/'; p[l + 1] = 0; }
	strncpy(g_cwd, p, sizeof g_cwd - 1);
	cwd_frame();
	return OK;
}
static int c_pwd(int argc, char **argv) { (void)argc; (void)argv; sh("%s\n", g_cwd); return OK; }
static int c_ls(int argc, char **argv) {
	char p[200];
	resolve(argc > 1 ? argv[1] : ".", p, sizeof p);
	if (argc < 2) strncpy(p, g_cwd, sizeof p - 1);
	SceUID d = sceIoDopen(p);
	if (d < 0) { sh("ls: %s: %08X\n", p, d); return ERR; }
	SceIoDirent e;
	for (;;) {
		memset(&e, 0, sizeof e);
		if (sceIoDread(d, &e) <= 0) break;
		sh("%s %10u %s\n", FIO_S_ISDIR(e.d_stat.st_mode) ? "d" : "-", (unsigned)e.d_stat.st_size, e.d_name);
	}
	sceIoDclose(d);
	return OK;
}
static char cpbuf[64 * 1024] __attribute__((aligned(64)));
static int c_cp(int argc, char **argv) {
	(void)argc;
	char s[200], d[200];
	resolve(argv[1], s, sizeof s); resolve(argv[2], d, sizeof d);
	SceUID in = sceIoOpen(s, PSP_O_RDONLY, 0);
	if (in < 0) { sh("cp: %s: %08X\n", s, in); return ERR; }
	SceUID out = sceIoOpen(d, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (out < 0) { sceIoClose(in); sh("cp: %s: %08X\n", d, out); return ERR; }
	int tot = 0, r, w = 0;
	unsigned t0 = now_ms();
	while ((r = sceIoRead(in, cpbuf, sizeof cpbuf)) > 0) { w = sceIoWrite(out, cpbuf, r); if (w != r) break; tot += r; }
	sceIoClose(in); sceIoClose(out);
	sh("cp %s -> %s: %d bytes in %u ms\n", s, d, tot, now_ms() - t0);
	return (r < 0 || w < 0) ? ERR : OK;
}
static int c_rm(int argc, char **argv) { (void)argc; char p[200]; resolve(argv[1], p, sizeof p); int r = sceIoRemove(p); if (r < 0) sh("rm: %s: %08X\n", p, r); return r < 0 ? ERR : OK; }
static int c_rmdir(int argc, char **argv) { (void)argc; char p[200]; resolve(argv[1], p, sizeof p); int r = sceIoRmdir(p); if (r < 0) sh("rmdir: %s: %08X\n", p, r); return r < 0 ? ERR : OK; }
static int c_mkdir(int argc, char **argv) { (void)argc; char p[200]; resolve(argv[1], p, sizeof p); int r = sceIoMkdir(p, 0777); if (r < 0) sh("mkdir: %s: %08X\n", p, r); return r < 0 ? ERR : OK; }
static int c_rename(int argc, char **argv) {
	(void)argc;
	char a[200], b[200];
	resolve(argv[1], a, sizeof a); resolve(argv[2], b, sizeof b);
	int r = sceIoRename(a, b);
	if (r < 0) sh("rename: %s -> %s: %08X\n", a, b, r);
	return r < 0 ? ERR : OK;
}

/* cpr / rmr: whole trees on the PSP side (sync-over-the-link measurements; one pspsh round trip) */
static int copy_file(const char *s, const char *d, int *bytes) {
	SceUID in = sceIoOpen(s, PSP_O_RDONLY, 0);
	if (in < 0) return in;
	SceUID out = sceIoOpen(d, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (out < 0) { sceIoClose(in); return out; }
	int r, w = 0;
	while ((r = sceIoRead(in, cpbuf, sizeof cpbuf)) > 0) { w = sceIoWrite(out, cpbuf, r); if (w != r) break; *bytes += r; }
	sceIoClose(in); sceIoClose(out);
	return (r < 0) ? r : (w < 0 ? w : 0);
}
static int tree(const char *s, const char *d, int del, int *files, int *bytes) {
	SceUID dd = sceIoDopen(s);
	if (dd < 0) return dd;
	if (!del) sceIoMkdir(d, 0777);
	static SceIoDirent e;
	int err = 0;
	for (;;) {
		memset(&e, 0, sizeof e);
		if (sceIoDread(dd, &e) <= 0) break;
		if (!strcmp(e.d_name, ".") || !strcmp(e.d_name, "..")) continue;
		char a[256], b[256];
		fmt(a, sizeof a, "%s/%s", s, e.d_name);
		fmt(b, sizeof b, "%s/%s", d, e.d_name);
		int r;
		if (FIO_S_ISDIR(e.d_stat.st_mode)) r = tree(a, b, del, files, bytes);
		else { r = del ? sceIoRemove(a) : copy_file(a, b, bytes); (*files)++; }
		if (r < 0 && !err) { err = r; sh("%s %s: %08X\n", del ? "rm" : "cp", a, r); }
	}
	sceIoDclose(dd);
	if (del) { int r = sceIoRmdir(s); if (r < 0 && !err) err = r; }
	return err;
}
static int c_cpr(int argc, char **argv) {
	(void)argc;
	char s[200], d[200]; int files = 0, bytes = 0;
	resolve(argv[1], s, sizeof s); resolve(argv[2], d, sizeof d);
	unsigned t0 = now_ms();
	int r = tree(s, d, 0, &files, &bytes);
	unsigned t1 = now_ms();
	int sy = sceIoSync(link_root(), 0);
	unsigned t2 = now_ms();
	sh("cpr %s -> %s: %d files, %d bytes, copy %u ms + sync %u ms (%08X), %d KB/s\n", s, d, files, bytes, t1 - t0, t2 - t1, sy,
	   (t2 - t0) ? (int)((unsigned)bytes / (t2 - t0) * 1000 / 1024) : 0);
	return r < 0 ? ERR : OK;
}
static int c_rmr(int argc, char **argv) {
	(void)argc;
	char s[200]; int files = 0, bytes = 0;
	resolve(argv[1], s, sizeof s);
	if (!strncmp(s, "ms0:/PSP/", 9) || !strcmp(s, "ms0:/PSP") || !strcmp(s, "ms0:/") || !strcmp(s, "ms0:")) { sh("rmr: refusing %s\n", s); return ERR; }
	int r = tree(s, s, 1, &files, &bytes);
	sh("rmr %s: %d files removed (%08X)\n", s, files, r);
	return r < 0 ? ERR : OK;
}
/* the launcher: <home>/EBOOT.PBP (pspurp_home.h: ms0:/PSP/GAME/PSPURP, or the CAT_ folder in ms0:/PSP/PSPURP/home.txt) */
static char *launcher_path(char *b) {
	pspurp_home_get(link_root(), b, PSPURP_HOME_MAX);
	strcat(b, "/EBOOT.PBP");
	return b;
}
static int c_exit(int argc, char **argv) {
	(void)argc; (void)argv;
	static char l[PSPURP_HOME_MAX + 16];
	char *av[2] = { launcher_path(l), "pspurp-return=dev" };
	sh("Exiting to the PSPURP launcher (%s)\n", l);
	link_loadexec(l, 2, av);
	return OK;
}
static int c_reset(int argc, char **argv) {
	/* The plain link (bootstrap EBOOT) never starts pspurp_wnet: a `reset` over WiFi left the PSP with no link
	 * at all until a power cycle (Slim, 2026-12-11). Over WiFi it restarts the PSPURP launcher instead, which
	 * brings the WiFi link back; `reset` over the cable is unchanged. */
	if (link_via_net()) {
		sh("reset over WiFi: the plain link has no WiFi (the PSP would be unreachable), restarting the launcher instead\n");
		return c_exit(argc, argv);
	}
	char *av[2] = { g_bootfile, g_cwd };
	sh("Resetting pspurp-link (%s)\n", g_bootfile);
	link_loadexec(g_bootfile, 2, av);
	return OK;
}
static int c_exec(int argc, char **argv) {
	char p[200];
	resolve(argv[1], p, sizeof p);
	char *av[8]; int n = 0;
	av[n++] = p;
	for (int i = 2; i < argc && n < 8; i++) av[n++] = argv[i];
	sh("LoadExec %s\n", p);
	link_loadexec(p, n, av);
	return OK;
}
/* scrshot path [pri] [force]: the displayed frame -> 24-bit BMP (shot.sh). Tear-free: right after a vblank the
 * displayed buffer is copied in one go (cached reads, a few ms, raised priority) into a temporary RAM block, then
 * the top address is read again; if the game flipped meanwhile (the copied buffer may be redrawn) it retries, up to
 * 8 times. The BMP is then written from RAM. Before (2026-12-06) VRAM was read 8 rows per USB write while the game
 * kept flipping/drawing: half-redrawn captures. Block: kernel partition first, user partition only if >= 1.5 MB
 * stays free (no partition 4/5: PSPLink's 512 KB partition-4 buffer hung the ME during movies); no block -> the old
 * direct strip read ("may tear" in the reply). Refused while sceMpeg is loaded unless the last argument is "force". */
int sceDisplay_driver_5B5AEFAD(int pri, void **topaddr, int *bufferwidth, int *pixelformat, int *sync);
void *link_find_export(const char *mod, const char *lib, unsigned nid);   /* remote.c */
static unsigned char shotrows[8 * 480 * 3];
#define SHOT_USER_LEFT_KB 1536
static int c_scrshot(int argc, char **argv) {
	int force = !strcmp(argv[argc - 1], "force");
	int pri = (argc > 2 && !force) ? (int)num(argv[2]) : 2;
	if (!force && (sceKernelFindModuleByName("sceMpeg_library") || sceKernelFindModuleByName("sceMpegbase_Driver"))) {
		sh("scrshot: a movie decoder (sceMpeg) is loaded: refusing (add 'force' to take it anyway)\n"); return ERR;
	}
	void *top = NULL; int bw = 0, pf = 0, sy = 0;
	if (sceDisplay_driver_5B5AEFAD(pri, &top, &bw, &pf, &sy) < 0 || !top || bw <= 0 || bw > 1024) { sh("scrshot: no frame buffer\n"); return ERR; }
	int bpp = pf == 3 ? 4 : 2, rowb = 480 * bpp, sz = rowb * 272;
	/* temporary RAM block for the whole frame */
	SceUID blk = -1; unsigned char *buf = NULL;
	for (int i = 0; i < 2 && blk < 0; i++) {
		int p = i + 1;
		if (p == 2 && sceKernelPartitionTotalFreeMemSize(2) - (sz + 64) < SHOT_USER_LEFT_KB * 1024) continue;
		if (sceKernelPartitionMaxFreeMemSize(p) < sz + 64) continue;
		blk = sceKernelAllocPartitionMemory(p, "PURPShot", PSP_SMEM_High, sz + 64, NULL);
		if (blk >= 0) buf = (unsigned char *)(((unsigned)sceKernelGetBlockHeadAddr(blk) + 63) & ~63u);
	}
	int tries = 0, ok = 0, vbl = 0; unsigned us = 0;
	/* user-library NIDs (stable; sceDisplay_driver NIDs are randomized on 6.60: a wrong import = no link) */
	int (*wait_vblank)(void) = link_find_export("sceDisplay_Service", "sceDisplay", 0x984C27E7);   /* WaitVblankStart */
	unsigned (*get_vcount)(void) = link_find_export("sceDisplay_Service", "sceDisplay", 0x9C6EAAD7);   /* GetVcount */
	if (!wait_vblank || !get_vcount) { if (blk >= 0) sceKernelFreePartitionMemory(blk); blk = -1; buf = NULL; }
	int copied = 0;
	if (buf) {
		/* no new kernel imports (the import table stays the HW-proven one): priority via ThreadManForUser */
		int (*chpri)(SceUID, int) = link_find_export("sceThreadManager", "ThreadManForUser", 0x71BC9871);
		SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
		int oldpri = sceKernelReferThreadStatus(sceKernelGetThreadId(), &ti) >= 0 ? ti.currentPriority : 0;
		if (chpri && oldpri) chpri(0, 8);
		for (tries = 1; tries <= 8 && !ok; tries++) {
			wait_vblank();
			void *t1 = NULL; int bw1 = 0, pf1 = 0, sy1 = 0;
			if (sceDisplay_driver_5B5AEFAD(pri, &t1, &bw1, &pf1, &sy1) < 0 || !t1 || bw1 <= 0 || bw1 > 1024 || pf1 != pf) continue;
			unsigned vc = get_vcount(), t0 = sceKernelGetSystemTimeLow();
			const unsigned char *src = (const unsigned char *)(((unsigned)t1 & 0x1FFFFFFF) | 0x80000000);
			unsigned span = (unsigned)271 * bw1 * bpp + rowb;
			sceKernelDcacheWritebackInvalidateRange((void *)src, span);   /* game's dirty lines out; then cached line fills */
			for (int y = 0; y < 272; y++) memcpy(buf + y * rowb, src + (unsigned)y * bw1 * bpp, rowb);
			us = sceKernelGetSystemTimeLow() - t0; copied = 1;
			sceKernelDcacheWritebackInvalidateRange((void *)src, span);   /* drop our lines: nobody may read them stale later */
			void *t2 = NULL; int bw2 = 0, pf2 = 0, sy2 = 0;
			sceDisplay_driver_5B5AEFAD(pri, &t2, &bw2, &pf2, &sy2);
			vbl = (int)(get_vcount() - vc);
			if (t2 == t1 && pf2 == pf) { ok = 1; top = t1; bw = bw1; }
		}
		tries--;
		if (chpri && oldpri) chpri(0, oldpri);
		if (!copied) { sceKernelFreePartitionMemory(blk); blk = -1; buf = NULL; }   /* format kept changing */
	}
	unsigned a = (unsigned)top;
	a = (a & 0x80000000) ? (a | 0xA0000000) : (a | 0x40000000);   /* uncached (direct mode) */
	const unsigned char *base = buf ? buf : (const unsigned char *)a;
	int stride = buf ? rowb : bw * bpp;
	char path[200]; resolve(argv[1], path, sizeof path);
	SceUID fd = sceIoOpen(path, PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC, 0777);
	if (fd < 0) { if (blk >= 0) sceKernelFreePartitionMemory(blk); sh("scrshot: open %s %08X\n", path, fd); return ERR; }
	unsigned char h[54]; memset(h, 0, sizeof h);
	unsigned img = 480 * 272 * 3, fsz = img + 54;
	h[0] = 'B'; h[1] = 'M';
	memcpy(h + 2, &fsz, 4); h[10] = 54; h[14] = 40;
	unsigned w = 480, ht = 272; memcpy(h + 18, &w, 4); memcpy(h + 22, &ht, 4);
	h[26] = 1; h[28] = 24; memcpy(h + 34, &img, 4);
	sceIoWrite(fd, h, sizeof h);
	int rows = 0;
	for (int y = 271; y >= 0; y--) {   /* BMP: bottom row first */
		unsigned char *o = shotrows + rows * 480 * 3;
		const unsigned char *row = base + (unsigned)y * stride;
		for (int x = 0; x < 480; x++, o += 3) {
			unsigned r, g, b;
			if (pf == 3) { const unsigned char *p = row + x * 4; r = p[0]; g = p[1]; b = p[2]; }
			else {
				unsigned v = ((const unsigned short *)row)[x];
				if (pf == 0) { r = (v & 0x1F) << 3; g = ((v >> 5) & 0x3F) << 2; b = ((v >> 11) & 0x1F) << 3; }
				else if (pf == 1) { r = (v & 0x1F) << 3; g = ((v >> 5) & 0x1F) << 3; b = ((v >> 10) & 0x1F) << 3; }
				else { r = (v & 0xF) << 4; g = ((v >> 4) & 0xF) << 4; b = ((v >> 8) & 0xF) << 4; }
			}
			o[0] = b; o[1] = g; o[2] = r;
		}
		if (++rows == 8 || y == 0) { sceIoWrite(fd, shotrows, rows * 480 * 3); rows = 0; }
	}
	sceIoClose(fd);
	if (blk >= 0) sceKernelFreePartitionMemory(blk);
	if (!buf) sh("scrshot: %s (format %d, width %d, direct (no %d KB block or no vblank wait), may tear)\n", path, pf, bw, sz / 1024);
	else sh("scrshot: %s (format %d, width %d, copy %u us, try %d, vblanks %d%s)\n", path, pf, bw, us, tries, vbl,
	        ok ? "" : ", may tear: flipped during every copy");
	return OK;
}
static int c_link(int argc, char **argv) { (void)argc; (void)argv; link_status(out_line); return OK; }
/* clock                                   -> utc=<unix> tz=<min> dst=<0|1>
 * clock set <unix|-> [tz_min|-] [dst|-] [manual]  (- = keep; launcher only; clock_sync=0 needs manual) */
static int c_clock(int argc, char **argv) {
	if (argc >= 3 && !strcmp(argv[1], "set")) {
		int force = !strcmp(argv[argc - 1], "manual");
		int n = force ? argc - 1 : argc;
		unsigned long long u = strcmp(argv[2], "-") ? strtoul(argv[2], NULL, 10) : 0;
		int tz = (n > 3 && strcmp(argv[3], "-")) ? (int)strtol(argv[3], NULL, 10) : CLOCK_KEEP;
		int dst = (n > 4 && strcmp(argv[4], "-")) ? (int)strtol(argv[4], NULL, 10) : -1;
		int r = link_clock_set(u, tz, dst, force);
		if (r < 0) { sh("clock set: %08X\n", r); return ERR; }
	}
	unsigned long long u; int tz, dst;
	int r = link_clock_get(&u, &tz, &dst);
	if (r < 0) { sh("clock: %08X\n", r); return ERR; }
	sh("utc=%u tz=%d dst=%d\n", (unsigned)u, tz, dst);
	return OK;
}
static int c_xfer(int argc, char **argv) { (void)argc; (void)argv; xfer_status(out_line); return OK; }
static int c_input(int argc, char **argv) { return remote_cmd(argc, argv, out_line) < 0 ? ERR : OK; }
static int c_suspend(int argc, char **argv) { return remote_suspend(argc > 1 ? (int)num(argv[1]) : 0, out_line) < 0 ? ERR : OK; }
static int c_help(int argc, char **argv);

static const struct { const char *name, *syn; int min; int (*f)(int, char **); const char *help; } cmds[] = {
	{"ldstart", "ld", 1, c_ld, "path [args]  load + start a PRX (argv[0] = path)"},
	{"modexec", "exec", 1, c_exec, "eboot [args]  LoadExec an EBOOT (argv[0] = path)"},
	{"modlist", "ml", 0, c_modlist, "list modules"},
	{"modinfo", "mi", 1, c_modinfo, "uid|name  module info (TextAddr)"},
	{"meminfo", "mf", 0, c_meminfo, "free memory per partition"},
	{"thlist", "tl", 0, c_thlist, "list threads"},
	{"exprint", "ep", 0, c_exprint, "last crash report"},
	{"exlist", "exl", 0, c_exlist, "crash count + last report"},
	{"savemem", "sm", 3, c_savemem, "addr size path  save RAM to a file"},
	{"memprot", NULL, 1, c_memprot, "on|off (accepted, no effect)"},
	{"cd", NULL, 0, c_cd, "dir"}, {"pwd", NULL, 0, c_pwd, ""}, {"ls", "dir", 0, c_ls, "[dir]"},
	{"cp", NULL, 2, c_cp, "src dst"}, {"cpr", NULL, 2, c_cpr, "srcdir dstdir  copy a tree (+ sync, timing)"},
	{"rmr", NULL, 1, c_rmr, "dir  delete a tree (not under ms0:/PSP)"}, {"rm", "del", 1, c_rm, "file"}, {"rmdir", "rd", 1, c_rmdir, "dir"},
	{"mkdir", "md", 1, c_mkdir, "dir"}, {"rename", "mv", 2, c_rename, "old new"},
	{"reset", "r", 0, c_reset, "restart the plain link (bootstrap EBOOT): clean user memory (over WiFi: the launcher)"},
	{"exit", "launcher", 0, c_exit, "LoadExec the PSPURP launcher"},
	{"link", "version", 0, c_link, "pspurp-link flags + state"},
	{"scrshot", "ss", 1, c_scrshot, "host0:/x.bmp [pri] [force]  screenshot (BMP; refused during movies unless force)"},
	{"clock", NULL, 0, c_clock, "[set <unix|-> [tz_min|-] [dst|-] [manual]]  PSP clock (UTC) + XMB time zone"},
	{"xfer", NULL, 0, c_xfer, "batch transfer engine: last session stats"},
	{"press", NULL, 1, c_input, "buttons [hold_ms=100] [count=1] [period_ms]  inject a press (cross+r, home, 0x4000); queued"},
	{"analog", NULL, 2, c_input, "x y [ms=300]  analog stick 0-255 (128 = centre); ms 0 = keep until release"},
	{"hold", NULL, 1, c_input, "buttons|none  keep buttons down under the following steps"},
	{"release", NULL, 0, c_input, "release held buttons + stick"},
	{"wait", NULL, 1, c_input, "ms  pause the input queue"},
	{"play", NULL, 1, c_input, "token...  p<hex>/<hold>/<n>/<period> w<ms> a<x>/<y>/<ms> h<hex> r  (pspress.sh)"},
	{"input", NULL, 0, c_input, "[stop]  input queue state / stop + release everything"},
	{"suspend", "sleep", 0, c_suspend, "[secs]  sleep like the POWER switch (wake = POWER switch; secs = EXPERIMENTAL syscon alarm)"},
	{"help", "?", 0, c_help, ""},
};
#define NCMD (int)(sizeof cmds / sizeof cmds[0])
static int c_help(int argc, char **argv) {
	(void)argc; (void)argv;
	for (int i = 0; i < NCMD; i++) sh("%-8s %-8s %s\n", cmds[i].name, cmds[i].syn ? cmds[i].syn : "", cmds[i].help);
	return OK;
}

/* the commands that write files (cp/mv/rm/... and the dumps): one Memory Stick writer at a time in the link */
static int writes_card(int (*f)(int, char **)) {
	return f == c_cp || f == c_cpr || f == c_rmr || f == c_rm || f == c_rmdir || f == c_mkdir || f == c_rename ||
	       f == c_savemem || f == c_scrshot;
}

static int read_cmd(unsigned char *cli, char **argv, int max_cli, int max_arg) {
	int pos = 0, argc = 0;
	unsigned char *start = cli;
	for (;;) {
		if (usbAsyncRead(ASYNC_SHELL, &cli[pos], 1) < 1) { sceKernelDelayThread(50000); continue; }
		if (cli[pos] == 1) { cli[pos] = 0; break; }
		if (pos < max_cli - 1) {
			if (cli[pos] == 0 && argc < max_arg) { argv[argc++] = (char *)start; start = &cli[pos + 1]; }
			pos++;
		}
	}
	return argc;
}

int usbAsyncRegister(unsigned int chan, struct AsyncEndpoint *endp);
int usbAsyncRead(unsigned int chan, unsigned char *data, int len);
int usbWaitForConnect(void);

void shell_start(void) {
	static unsigned char cli[2048];
	char *argv[16];
	usbAsyncRegister(ASYNC_SHELL, &g_endp);
	usbWaitForConnect();
	logf_("shell: PC connected");
	cwd_frame();
	frame(0xFD, "0x%08X", 0);
	for (;;) {
		int argc = read_cmd(cli, argv, sizeof cli, 16);
		if (argc <= 0) continue;
		int i, r = ERR;
		for (i = 0; i < NCMD; i++) if (!strcmp(argv[0], cmds[i].name) || (cmds[i].syn && !strcmp(argv[0], cmds[i].syn))) break;
		if (i == NCMD) sh("Unknown command %s (pspurp-link: `help`)\n", argv[0]);
		else if (argc - 1 < cmds[i].min) sh("%s: needs %d argument(s): %s\n", cmds[i].name, cmds[i].min, cmds[i].help);
		else if (writes_card(cmds[i].f)) {   /* never next to an xfer write (see link_io_lock) */
			if (!link_io_lock(5000)) sh("%s: the Memory Stick is busy (transfer running), try again\n", cmds[i].name);
			else { r = cmds[i].f(argc, argv); link_io_unlock(); }
		} else r = cmds[i].f(argc, argv);
		frame(r == OK ? 0xFD : 0xFC, "0x%08X", 0);
	}
}
