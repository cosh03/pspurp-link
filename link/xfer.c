/* pspurp-link xfer engine: fast, safe batch file transfer over the usbhostfs tunnel. BSD.
 *
 * The PC tool connects to usbhostfs_pc's tunnel port (10008); the relay wakes us on async channel 4. Then the
 * receiver thread pulls the PC's byte stream with big TUN_RECV requests into a ring of aligned buffers while
 * the writer thread parses it and writes ms0: (USB and memory stick overlap). Replies are batched back with
 * TUN_SEND. Wire format: see XFER.md (all little endian). Every PUT lands in <path>.part, is CRC32-checked,
 * then renamed over <path>: an unplug / sleep / crash leaves only .part files (resumable by offset). */
#include <pspkernel.h>
#include <pspsdk.h>
#include <pspsysmem_kernel.h>
#include <pspiofilemgr.h>
#include <string.h>
#include "link.h"
#include "usbhostfs.h"
#include "usbasync.h"
#include "xfer_status.h"
#include "pspurp_home.h"

int tun_recv(void *buf, int maxlen, int timeout_ms, unsigned *gen);
int tun_send(const void *data, int len, unsigned gen);
int usbAsyncRegister(unsigned int chan, struct AsyncEndpoint *endp);
int usbAsyncReadWithTimeout(unsigned int chan, unsigned char *data, int len, int timeout);
void usbAsyncFlush(unsigned int chan);

#define XF_MAGIC   0x31465850u   /* "PXF1" */
#define XF_VERSION 5   /* 2: HELLO carries card space; STATFS; PF_KEEP. 3: BATCH (totals for the PSP's progress window).
                        * 4: streamed batches: SBEGIN (journal = verify list) + PF_DIRECT + SCOMMIT, RECOVER, HELLO flag 2
                        * 5: PF_IFOK (a file written only when no file of the batch failed before it) */

enum { T_HELLO = 1, T_PUT, T_DELETE, T_MKDIR, T_RENAME, T_MANIFEST, T_STAT, T_GET, T_SYNC, T_CLEAN, T_BYE, T_PING, T_CLOCK, T_STATFS, T_BATCH,
       T_SBEGIN, T_SCOMMIT, T_RECOVER };
enum { R_HELLO = 0x81, R_RESULT, R_ENTRY, R_DONE, R_DATA, R_CLOCK, R_STATFS };
/* PUT flags */
#define PF_CRC      0x01   /* crc field is valid: verify */
#define PF_MTIME    0x02   /* set the file's mtime */
#define PF_NOPART   0x04   /* write straight to path (caller stages the whole folder itself) */
#define PF_READBACK 0x08   /* re-read the file from the card and check the CRC again */
#define PF_SYNC     0x10   /* sceIoSync after this file */
#define PF_NEW      0x20   /* the PC knows <path> does not exist: skip removing it before the rename */
#define PF_KEEP     0x40   /* keep a partial file when the session ends mid-file (resume); default: delete it */
#define PF_DIRECT   0x80   /* v4, with PF_NEW + PF_MTIME, inside a journaled batch: write the final name (no .part, no rename) */
#define PF_IFOK     0x100  /* v5: skip this file (XE_SKIP, data read and dropped) when a PUT since the last SBEGIN / BATCH
                            * failed: e.g. a game's final manifest after its files, in the same stream */
/* the batch journal (v4): the PC's verify list, written before the batch's first file. Entries: u64 size, u32 crc,
 * u32 mtime, u16 flags (JF_*), u16 path length, path. A file written straight to its final name only counts as
 * complete once its mtime is set (the last step), so after a crash / power loss the next SBEGIN or RECOVER removes
 * every listed direct file whose size or mtime is wrong (and every listed .part), then the journal. */
#define JF_DIRECT   0x01
#define JF_KEEP     0x02   /* the PC resumes this file: keep its .part */
static const char *jnl_path(void) {
	static char b[48];
	strcpy(b, link_root());
	strcat(b, "/PSP/PSPURP/xfer-journal.bin");
	return b;
}
#define JNL_PATH    jnl_path()
#define JNL_MAX     (4 * 1024 * 1024)
#define JE_HDR      20
/* DELETE / MANIFEST flags */
#define DF_RECURSIVE 0x01
#define MF_RECURSIVE 0x01
#define MF_HASH      0x02
#define RF_OVERWRITE 0x01

/* our status codes (PSP kernel errors pass through as they are) */
#define XE_PATH     0x8F580001   /* path not allowed (not ms0:/ef0:, "..", too long) */
#define XE_BUSY     0x8F580002   /* inside the running game's folder */
#define XE_CRC      0x8F580003   /* CRC mismatch: file removed */
#define XE_SIZE     0x8F580004   /* short data */
#define XE_RESUME   0x8F580005   /* .part size != offset */
#define XE_PROTO    0x8F580006   /* bad message */
#define XE_ABORT    0x8F580007   /* session ended mid-file (.part kept) */
#define XE_ROOT     0x8F580008   /* recursive delete too close to the root */
#define XE_XDIR     0x8F58000C   /* rename across folders (the FAT driver would rename in place) */
#define XE_RANGE    0x8F580009
#define XE_SKIP     0x8F58000D   /* PF_IFOK: an earlier file of the batch failed, this one was not written */
static int g_batch_err;          /* a PUT failed since the last SBEGIN / BATCH (PF_IFOK) */
/* the card guard refused a write (lock busy / low memory, cardio.c): in a game every following PUT of the batch fails
 * the same way at once (HW F2 2026-12-10: in Winter's Night a small push got no answer for 60 s: 30 s lock waits) */
static int g_card_refused;
extern int cardio_wait_ms, cardio_mem_wait_ms;
extern unsigned cardio_refused_user_kb, cardio_refused_kernel_kb, cardio_mem_waited;

struct xhdr { unsigned magic; unsigned short type, flags; unsigned seq, plen; } __attribute__((packed));

/* ---- settings (link.ini: xfer_chunk=<KB>, xfer_bufs=<n>, xfer_trace=<0|1|2>) ---- */
int g_xfer_chunk_kb = 256, g_xfer_bufs = 3;
#ifndef XFER_TRACE_DEFAULT
#define XFER_TRACE_DEFAULT 0
#endif
int g_xfer_trace = XFER_TRACE_DEFAULT;
/* step trace for hardware hunts: TR(...) = a link.log line; at level 2 flushed to the card before the step runs, so the
 * last line on the card after a crash / reset names the step that never finished */
#define TR(...) do { if (g_xfer_trace) { logc_("xt " __VA_ARGS__); if (g_xfer_trace > 1) log_flush(); } } while (0)

/* ---- busy path: the running game's folder (set by the menu plugin / link argv[3]) ---- */
static char g_busy[224];
int pspurpLinkSetBusyPath(const char *p) {   /* exported; "" clears */
	int k1 = psplinkSetK1(0);
	if (!p) g_busy[0] = 0; else { strncpy(g_busy, p, sizeof g_busy - 1); g_busy[sizeof g_busy - 1] = 0; }
	psplinkSetK1(k1);
	return 0;
}
void xfer_set_busy(const char *p) { strncpy(g_busy, p, sizeof g_busy - 1); }

/* ---- progress for the PSP's screen (xfer_status.h): the launcher's struct, address from argv "status=" ---- */
static struct xfer_status *xs;
void xfer_set_status(unsigned addr) {
	/* user RAM (the launcher) or kernel RAM (the menu plugin) only; anything else is ignored */
	unsigned a = addr & 0x3FFFFFFF;
	if ((addr & 3) || a < 0x08000000 || a + sizeof *xs > 0x0A000000) return;
	xs = (struct xfer_status *)addr;
	memset(xs, 0, sizeof *xs);
	xs->magic = XS_MAGIC;
}
static void xs_begin(void) { if (xs) xs->seq++; }
static void xs_end(void) { if (xs) { xs->t_update = now_ms(); xs->seq++; } }
static void xs_new_batch(unsigned files, unsigned long long bytes, const char *label, int ln) {
	if (!xs) return;
	xs_begin();
	xs->batch++; xs->state = XS_ACTIVE; xs->files = files; xs->file_no = 0; xs->bytes = bytes; xs->done = 0;
	xs->fsize = xs->fdone = 0; xs->err = 0; xs->path[0] = 0; xs->t_start = now_ms();
	if (ln > (int)sizeof xs->label - 1) ln = sizeof xs->label - 1;
	if (ln < 0) ln = 0;
	memcpy(xs->label, label, ln); xs->label[ln] = 0;
	xs_end();
}
static int in_launcher(void) { return sceKernelFindModuleByName("PSPURPLauncher") != NULL; }

/* ---- CRC32 (zlib polynomial), slice-by-4 ---- */
static unsigned crct[4][256];
static void crc_init(void) {
	for (unsigned i = 0; i < 256; i++) {
		unsigned c = i;
		for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
		crct[0][i] = c;
	}
	for (unsigned i = 0; i < 256; i++)
		for (int t = 1; t < 4; t++) crct[t][i] = (crct[t - 1][i] >> 8) ^ crct[0][crct[t - 1][i] & 0xFF];
}
static unsigned crc_upd(unsigned crc, const unsigned char *p, unsigned n) {
	crc = ~crc;
	while (n && ((unsigned)p & 3)) { crc = crct[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8); n--; }
	while (n >= 4) {
		crc ^= *(const unsigned *)p; p += 4; n -= 4;
		crc = crct[3][crc & 0xFF] ^ crct[2][(crc >> 8) & 0xFF] ^ crct[1][(crc >> 16) & 0xFF] ^ crct[0][crc >> 24];
	}
	while (n--) crc = crct[0][(crc ^ *p++) & 0xFF] ^ (crc >> 8);
	return ~crc;
}

/* ---- time: unix seconds <-> ScePspDateTime (fields taken as UTC both ways) ---- */
static void unix_to_dt(unsigned t, ScePspDateTime *d) {
	unsigned s = t % 86400; int z = (int)(t / 86400) + 719468;
	int era = z / 146097, doe = z - era * 146097;
	int yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	int y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	int dd = doy - (153 * mp + 2) / 5 + 1, mm = mp < 10 ? mp + 3 : mp - 9;
	memset(d, 0, sizeof *d);
	d->year = y + (mm <= 2); d->month = mm; d->day = dd;
	d->hour = s / 3600; d->minute = s / 60 % 60; d->second = s % 60;
}
static unsigned dt_to_unix(const ScePspDateTime *d) {
	int y = d->year, m = d->month, dd = d->day;
	if (y < 1970 || m < 1 || m > 12) return 0;
	y -= m <= 2;
	int era = y / 400, yoe = y - era * 400, doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + dd - 1;
	int doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return (unsigned)(era * 146097 + doe - 719468) * 86400u + d->hour * 3600 + d->minute * 60 + d->second;
}

/* ---- paths ---- */
static int lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }
static int has_prefix_ci(const char *s, const char *p) {
	while (*p) { if (lc(*s) != lc(*p)) return 0; s++; p++; }
	return 1;
}
/* inside dir (or dir itself) */
static int under(const char *path, const char *dir) {
	int n = strlen(dir);
	while (n && dir[n - 1] == '/') n--;
	for (int i = 0; i < n; i++) if (lc(path[i]) != lc(dir[i])) return 0;
	return path[n] == 0 || path[n] == '/';
}
static int path_ok(char *p) {
	link_dev(p);   /* the PC names ms0:; on a PSP Go's internal storage that is ef0: */
	int n = strlen(p);
	if (n < 6 || n > 230) return 0;
	if (!has_prefix_ci(p, "ms0:/") && !has_prefix_ci(p, "ef0:/")) return 0;
	for (const char *s = p + 4; *s; s++) {
		if (s[0] == '/' && s[1] == '.' && s[2] == '.' && (s[3] == '/' || !s[3])) return 0;
		if (s[0] == '/' && s[1] == '/') return 0;
		if ((unsigned char)*s < 0x20 || *s == '\\') return 0;
	}
	return 1;
}
/* PSPURP's games folder: <home>/games. home = ms0:/PSP/GAME/PSPURP, or the folder in ms0:/PSP/PSPURP/home.txt when
 * PSPURP sits in a CAT_ category folder (pspurp_home.h); read when needed, the PC may move it. b: PSPURP_HOME_MAX + 8 */
static char *games_dir(char *b) {
	pspurp_home_get(link_root(), b, PSPURP_HOME_MAX);
	strcat(b, "/games");
	return b;
}
/* writes (put / delete / rename / mkdir) into the running game's folder are refused */
static int busy(const char *p) {
	if (g_busy[0]) return under(p, g_busy);
	if (!in_launcher()) { char g[PSPURP_HOME_MAX + 8]; return under(p, games_dir(g)); }   /* in a game we don't know: every game folder is off limits */
	return 0;
}
static int ncomp(const char *p) {   /* path components after the device: ms0:/PSP/GAME = 2 */
	int n = 0; const char *s = strchr(p, ':'); if (!s) return 0;
	for (s++; *s; s++) if (*s == '/' && s[1] && s[1] != '/') n++;
	return n;
}
/* recursive delete: not the top levels, not PSPURP's own folders */
static int protected_dir(const char *p) {
	char home[PSPURP_HOME_MAX + 8], games[PSPURP_HOME_MAX + 8];
	pspurp_home_get(link_root(), home, PSPURP_HOME_MAX);
	char k0[24] = "ms0:/PSP/GAME/PSPURP", k1[28] = "ms0:/PSP/GAME/PSPURPLINK", k2[24] = "ms0:/PSP/GAME/PSPLINK",
	     k3[32] = "ms0:/PSP/GAME/PSPURP/games", k4[20] = "ms0:/PSP/PSPURP";
	link_dev(k0); link_dev(k1); link_dev(k2); link_dev(k3); link_dev(k4);
	const char *keep[] = { k0, k1, k2, k3, k4, home, games_dir(games) };
	int n = ncomp(p);
	if (n < 2 || (under(p, "ms0:/PSP") && n < 3) || (under(p, "ef0:/PSP") && n < 3)) return 1;
	for (unsigned i = 0; i < sizeof keep / sizeof keep[0]; i++) {
		int l = strlen(keep[i]), m = strlen(p);
		while (m && p[m - 1] == '/') m--;
		if (m == l && under(p, keep[i])) return 1;
	}
	return 0;
}
static void mkdirs(const char *path, int include_last) {
	char b[256]; int n = strlen(path);
	if (n >= (int)sizeof b) return;
	memcpy(b, path, n + 1);
	char *c = strchr(b, ':'); if (!c) return;
	for (char *s = c + 2; *s; s++) if (*s == '/') { *s = 0; sceIoMkdir(b, 0777); *s = '/'; }
	if (include_last) sceIoMkdir(b, 0777);
}

/* ---- statistics (shell `xfer`) ---- */
struct xstat { int last_recv; unsigned sessions, files, direct, recovered, bytes, errors, ms, t_open, t_write, t_close, t_rename, t_meta, t_wait_usb, t_wait_w, recvs; int last_err; char err_path[96];
	unsigned n_dirs, us_dopen, us_dread, us_dclose, n_flush, us_flush; };   /* listings (MANIFEST) and answer flushes, microseconds */
static struct xstat st_last, st;

/* ---- session ---- */
static unsigned char *bufs[8];
/* file data is gathered into one aligned buffer and written in WBUF pieces: the memory stick driver is ~3x
 * slower on unaligned / split writes (40 KB files: 200 ms vs 70 ms per file, HW 2026-12-03) */
#define WBUF_MAX (128 * 1024)
#define GAME_USER_MAX (96 * 1024)   /* xfer buffers a game's user partition may lend (see alloc_bufs) */
static int WBUF = WBUF_MAX;
static unsigned char *wbuf;
static int wfill;
static void wflush(void);
static int nbufs, chunk;
static SceUID mem_blocks[3] = { -1, -1, -1 };
/* a second gather buffer (when memory allows): a file bigger than one piece is written with sceIoWriteAsync while the
 * next piece is copied + CRC'd (the CPU work and the card write overlap; before, they ran one after the other and the
 * copy + CRC took ~25 % of a big file's time). Card lock + link IO lock stay held while a write is in flight. */
static unsigned char *wbuf2;
static int w_pend;          /* bytes of the async write in flight (0 = none) */
static SceUID sem_free = -1, sem_full = -1;
static SceUID xfer_th, writer_th;
static int q_idx[8], q_len[8], q_head, q_tail;     /* full queue (receiver -> writer) */
static int f_idx[8], f_head, f_tail;               /* free queue (writer -> receiver) */
static volatile int g_stop;
static unsigned g_gen;
static unsigned char scratch[32 * 1024] __attribute__((aligned(64)));   /* hashing, readback, GET */

static void free_bufs(void);
#define XFER_USER_LEFT_KB 1536
/* the writer thread's stack (see writer_create). Only from the main kernel partition when that keeps cardio's floor:
 * over WiFi the net modules (and then the link's ring) left partition 1 ~94 KB free, and a 32 KB stack there put it
 * at 62 KB, under cardio's 64 KB kernel floor: every card write of the session was refused 80020190 (Slim
 * 2026-12-11, 890 KB push, link.log "last at free user 1567 KB, kernel 62 KB"). */
#define WRITER_STACK 0x8000
/* kernel memory xfer may take: never below cardio's floor (64 KB) + the writer's stack when it is a kernel one + slack,
 * else its own buffers make every write of the session fail */
#define XFER_KERNEL_LEFT_KB (64 + WRITER_STACK / 1024 + 16)
static void *alloc_aligned(int part, int size, int slot) {
	if (part == 1 && cardio_kernel_free_kb() < (unsigned)((size + 64) / 1024 + XFER_KERNEL_LEFT_KB)) return NULL;
	SceUID id = sceKernelAllocPartitionMemory(part, "PURPXfer", PSP_SMEM_High, size + 64, NULL);
	if (id < 0) return NULL;
	mem_blocks[slot] = id;
	return (void *)(((unsigned)sceKernelGetBlockHeadAddr(id) + 63) & ~63u);
}
static int alloc_bufs(void) {
	int want_chunk = g_xfer_chunk_kb * 1024, want_n = g_xfer_bufs;
	if (want_chunk < 32 * 1024) want_chunk = 32 * 1024;
	if (want_chunk > TUN_MAX_RECV) want_chunk = TUN_MAX_RECV;
	if (want_n < 2) want_n = 2;
	if (want_n > 6) want_n = 6;   /* queue rings hold 8: all buffers + the end marker */
	int launcher = in_launcher();
	/* in the launcher: user memory first. In a game: kernel memory only, smaller pieces; the game's user partition
	 * lends at most GAME_USER_MAX in all (2 x 32 KB + a 32 KB write buffer). HW 2026-12-04: the PC app's idle session
	 * held 3 x 256 KB + 128 KB = 897 KB of the GAME's user memory for the whole run (the kernel partition had no
	 * room), which left STP with ~2.3 MB free, and the Memory Stick driver corrupts the card near 1 MB. */
	int parts[2] = { launcher ? 2 : 1, launcher ? 1 : 2 };
	for (int c = want_chunk; c >= 32 * 1024; c /= 2) {
		for (int pi = 0; pi < 2; pi++) {
			int n = want_n, wb = WBUF_MAX;
			if (!launcher && parts[pi] == 2) {
				if (c > 32 * 1024) continue;
				n = 2; wb = 32 * 1024;
				if ((c + 64) * n + wb > GAME_USER_MAX + 256) continue;
			}
			/* the launcher's user memory: never below XFER_USER_LEFT_KB left (with the HOME menu's overlay on top
			 * it went near the card-breaking ~1 MB; cardio.c) */
			if (parts[pi] == 2 && launcher && cardio_user_free_kb() < (unsigned)(((c + 64) * n + WBUF_MAX) / 1024 + XFER_USER_LEFT_KB)) continue;
			unsigned char *m = alloc_aligned(parts[pi], (c + 64) * n, 0);
			if (!m) continue;
			chunk = c; nbufs = n;
			for (int i = 0; i < nbufs; i++) bufs[i] = m + i * (c + 64);   /* +64: cache-line slack */
			/* the write gather buffer: its own block, so it does not shrink the receive buffers; in a game never
			 * the full size from user memory */
			WBUF = wb;
			wbuf = alloc_aligned(parts[pi], WBUF, 1);
			if (!wbuf && (launcher || parts[1 - pi] == 1)) wbuf = alloc_aligned(parts[1 - pi], WBUF, 1);
			if (!wbuf && !launcher) { WBUF = 32 * 1024; wbuf = alloc_aligned(2, WBUF, 1); }
			if (!wbuf) { free_bufs(); continue; }
			wbuf2 = NULL; w_pend = 0;
			if (!launcher) wbuf2 = alloc_aligned(1, WBUF, 2);   /* a game's user memory: never */
			else if (cardio_user_free_kb() >= (unsigned)(WBUF / 1024 + XFER_USER_LEFT_KB)) wbuf2 = alloc_aligned(2, WBUF, 2);
			if (!wbuf2 && launcher) wbuf2 = alloc_aligned(1, WBUF, 2);
			if (!launcher) logf_("xfer: buffers %dK x %d (partition %d) + write %dK%s", c / 1024, n, parts[pi], WBUF / 1024, wbuf2 ? " x2" : "");
			return 0;
		}
		if (!launcher && c <= 128 * 1024 && want_n > 2) want_n = 2;
	}
	return -1;
}
static void free_bufs(void) {
	for (int i = 0; i < 3; i++) if (mem_blocks[i] >= 0) { sceKernelFreePartitionMemory(mem_blocks[i]); mem_blocks[i] = -1; }
	nbufs = 0; wbuf2 = NULL;
}

/* ---- output (PSP -> PC), batched ---- */
static unsigned char obuf[8192] __attribute__((aligned(64)));
static int olen, o_dead;
static unsigned o_last;   /* last flush (ms) */
static void o_flush(void) {
	o_last = now_ms();
	if (!olen || o_dead) { olen = 0; return; }
	unsigned t0 = sceKernelGetSystemTimeLow();
	int r = tun_send(obuf, olen, g_gen);
	st.us_flush += sceKernelGetSystemTimeLow() - t0; st.n_flush++;
	if (r != olen) { o_dead = 1; g_stop = 1; }
	olen = 0;
}
static void o_msg(int type, unsigned seq, const void *a, int na, const void *b, int nb) {
	struct xhdr h = { XF_MAGIC, type, 0, seq, na + nb };
	if (olen + (int)sizeof h + na + nb > (int)sizeof obuf) o_flush();
	memcpy(obuf + olen, &h, sizeof h); olen += sizeof h;
	if (na) { memcpy(obuf + olen, a, na); olen += na; }
	if (nb) { memcpy(obuf + olen, b, nb); olen += nb; }
}
struct rresult { int status; unsigned crc; unsigned long long bytes; unsigned ms; } __attribute__((packed));
static void o_result(unsigned seq, int status, unsigned crc, unsigned long long bytes, unsigned ms, const char *path) {
	struct rresult r = { status, crc, bytes, ms };
	o_msg(R_RESULT, seq, &r, sizeof r, path, path ? strlen(path) : 0);
	if (status < 0) {
		st.errors++; st.last_err = status;
		if (path) { strncpy(st.err_path, path, sizeof st.err_path - 1); st.err_path[sizeof st.err_path - 1] = 0; }
	}
}
struct rentry { int status; unsigned mode; unsigned long long size; unsigned mtime, crc; } __attribute__((packed));
static void o_entry(unsigned seq, int status, int isdir, unsigned long long size, unsigned mtime, unsigned crc, const char *name) {
	struct rentry e = { status, isdir ? 1u : 0u, size, mtime, crc };
	o_msg(R_ENTRY, seq, &e, sizeof e, name, strlen(name));
}

/* ---- file helpers ---- */
static int file_crc(SceUID fd, unsigned long long n, unsigned *crc) {
	unsigned c = 0;
	while (n) {
		int k = n > sizeof scratch ? (int)sizeof scratch : (int)n;
		int r = sceIoRead(fd, scratch, k);
		if (r <= 0) return r < 0 ? r : XE_SIZE;
		c = crc_upd(c, scratch, r); n -= r;
	}
	*crc = c;
	return 0;
}
static int path_crc(const char *p, unsigned *crc, unsigned long long *size) {
	SceUID fd = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (fd < 0) return fd;
	unsigned c = 0; unsigned long long n = 0; int r;
	while ((r = sceIoRead(fd, scratch, sizeof scratch)) > 0) { c = crc_upd(c, scratch, r); n += r; }
	sceIoClose(fd);
	if (r < 0) return r;
	*crc = c; if (size) *size = n;
	return 0;
}

/* ---- PUT state ---- */
static struct {
	int active;              /* data phase */
	SceUID fd;
	unsigned long long left, size, done;
	unsigned crc, want_crc, mtime, seq, flags, t0;
	int err;                 /* != 0: discard the rest of the data, report err */
	int jnl;                 /* this "file" is the batch journal (SBEGIN's verify list) */
	int async;               /* the fd's async thread got the writer's priority (first sceIoWriteAsync) */
	char path[240], part[248];
} put;
/* v4 journal state. g_jnl_active: this session wrote a journal, PF_DIRECT is allowed. g_jnl_clean: the journal on the
 * card (if any) holds no half-written file: every file since this module loaded ended in put_finish or put_abort
 * (0 at load = unknown, e.g. after a crash or power loss: the next SBEGIN / RECOVER checks it entry by entry) */
static int g_jnl_active, g_jnl_clean;

/* the file being written (.part, or the final name with PF_NOPART) */
static const char *put_tmp(void) { return (put.flags & PF_NOPART) ? put.path : put.part; }
/* session ended mid-file (cancel, link lost, sleep, LoadExec): close it and delete it, so no half file holds
 * card space; with PF_KEEP the PC wants to resume it by offset later */
static void wwait(void);
static void put_abort(void) {
	wwait();
	if (!put.active) return;
	if (put.fd >= 0) { if (put.flags & PF_KEEP) wflush(); sceIoClose(put.fd); }
	if (!(put.flags & PF_KEEP) && put.path[0]) sceIoRemove(put_tmp());
	put.active = 0; put.fd = -1;
}
static void put_finish(void) {
	unsigned t;
	wflush();
	int status = put.err;
	if (put.jnl) {   /* the journal is on the card (synced) before the batch's first file: only then direct writes */
		TR("sbegin %u journal close (%u of %u bytes, err %08X)", put.seq, (unsigned)put.done, (unsigned)put.size, (unsigned)status);
		if (put.fd >= 0) { int r = sceIoClose(put.fd); put.fd = -1; if (r < 0 && !status) status = r; }
		if (!status && put.done != put.size) status = XE_SIZE;
		if (!status && put.size) { TR("sbegin %u sync", put.seq); int r = sceIoSync(link_root(), 0); if (r < 0) status = r; }
		TR("sbegin %u done %08X", put.seq, (unsigned)status);
		if (status && status != (int)XE_BUSY) sceIoRemove(JNL_PATH);
		g_jnl_active = !status && put.size;
		o_result(put.seq, status, 0, put.done, now_ms() - put.t0, NULL);
		put.active = 0;
		return;
	}
	TR("put %u finish: close (%u bytes, err %08X)", put.seq, (unsigned)put.done, (unsigned)status);
	if (put.fd >= 0) { t = now_ms(); int r = sceIoClose(put.fd); st.t_close += now_ms() - t; put.fd = -1; if (r < 0 && !status) status = r; }
	const char *tmp = (put.flags & PF_NOPART) ? put.path : put.part;
	if (!status && put.done != put.size) status = XE_SIZE;
	if (!status && (put.flags & PF_CRC) && put.crc != put.want_crc) status = XE_CRC;
	if (!status && (put.flags & PF_READBACK)) {
		unsigned c = 0; unsigned long long n = 0;
		int r = path_crc(tmp, &c, &n);
		if (r < 0) status = r; else if (n != put.size || ((put.flags & PF_CRC) && c != put.want_crc)) status = XE_CRC;
	}
	/* any failure while writing (bad data, card full, I/O error): the half file goes, it only holds space */
	if (status && status != XE_PATH && status != XE_BUSY && status != XE_RESUME && status != XE_SKIP && put.path[0])
		sceIoRemove(tmp);
	if (status) g_batch_err = 1;
	if (status == (int)0x80010010 || status == (int)0x80020190) g_card_refused = status;
	if (!status && !(put.flags & PF_NOPART)) {
		t = now_ms();
		/* FAT rename does not replace. The old file is moved aside, not removed, until the new one has its name: a
		 * remove-then-rename whose rename was refused (low memory guard 80020190, HW Slim 2026-12-11) lost the
		 * destination. A crash in between leaves <dest>.part.old next to <dest>.part (the PC sees both). */
		char old[sizeof put.part + 4]; int moved = 0;
		if (!(put.flags & PF_NEW)) {
			fmt(old, sizeof old, "%s.old", put.part);
			sceIoRemove(old);
			int r0 = sceIoRename(put.path, old);
			if (r0 >= 0) moved = 1;
			else if (r0 != (int)0x80010002) status = r0;   /* not there: a plain rename; else keep the old file */
		}
		if (!status) {
			int r = sceIoRename(put.part, put.path);
			if (r < 0) { status = r; if (moved) sceIoRename(old, put.path); }   /* the old file back under its name */
			else if (moved) sceIoRemove(old);
		}
		st.t_rename += now_ms() - t;
		if (status) { g_batch_err = 1; if (status == (int)0x80010010 || status == (int)0x80020190) g_card_refused = status; }
	}
	if (!status && (put.flags & PF_MTIME) && put.mtime) {
		t = now_ms();
		SceIoStat s; memset(&s, 0, sizeof s);
		unix_to_dt(put.mtime, &s.sce_st_mtime);
		sceIoChstat(put.path, &s, 0x20);   /* FIO_CST_MT; failure is not fatal */
		st.t_meta += now_ms() - t;
	}
	if (!status && (put.flags & PF_SYNC)) sceIoSync(link_root(), 0);
	if (!status) { st.files++; if ((put.flags & PF_NOPART) && g_jnl_active) st.direct++; }
	if (xs) {
		xs_begin();
		if (status) { xs->state = XS_ERROR; xs->err = status; }
		else if (xs->files && xs->file_no >= xs->files) xs->state = XS_DONE;
		xs_end();
	}
	TR("put %u done %08X %u ms", put.seq, (unsigned)status, now_ms() - put.t0);
	o_result(put.seq, status, put.crc, put.done, now_ms() - put.t0, put.path);
	/* results reach the PC at least every 0.5 s while the writer is busy: before, they only left when 8 KB had piled up
	 * (~100 files) or the writer idled, and with the last ~4 MB of a batch already in the pipe the PC heard nothing for
	 * > 20 s on a slow card and gave up (HW 2026-12-05: "link lost" in a 500-file push, the PSP fine mid-file) */
	if (now_ms() - o_last >= 500) o_flush();
	put.active = 0;
}
/* payload: u64 size, u64 offset, u32 crc, u32 mtime, path */
static void put_begin(unsigned seq, unsigned flags, const unsigned char *pl, int n) {
	memset(&put, 0, sizeof put);
	wfill = 0;
	put.fd = -1; put.seq = seq; put.flags = flags; put.t0 = now_ms();
	if (n < 25) { put.err = XE_PROTO; put.active = 1; put_finish(); g_stop = 1; return; }
	unsigned long long size, off;
	memcpy(&size, pl, 8); memcpy(&off, pl + 8, 8);
	memcpy(&put.want_crc, pl + 16, 4); memcpy(&put.mtime, pl + 20, 4);
	int pn = n - 24; if (pn > (int)sizeof put.path - 1) pn = sizeof put.path - 1;
	memcpy(put.path, pl + 24, pn); put.path[pn] = 0;
	fmt(put.part, sizeof put.part, "%s.part", put.path);
	if (xs) {
		if (xs->state != XS_ACTIVE) xs_new_batch(0, 0, "", 0);   /* an old PC app: no BATCH, counts as it goes */
		xs_begin();
		xs->file_no++; xs->fsize = size; xs->fdone = off <= size ? off : 0;
		strncpy(xs->path, put.path, sizeof xs->path - 1); xs->path[sizeof xs->path - 1] = 0;
		xs_end();
	}
	put.size = size; put.left = off <= size ? size - off : 0; put.active = 1;
	TR("put %u begin flags %02X size %u off %u jnl %d %s", seq, flags, (unsigned)size, (unsigned)off, g_jnl_active, put.path);
	if (off > size) { put.err = XE_PROTO; goto check_end; }
	if (!path_ok(put.path)) { put.err = XE_PATH; goto check_end; }
	if (busy(put.path)) { put.err = XE_BUSY; goto check_end; }
	if ((flags & PF_IFOK) && g_batch_err) { put.err = XE_SKIP; goto check_end; }
	if (g_card_refused && !in_launcher()) { put.err = g_card_refused; goto check_end; }
	const char *tmp = (flags & PF_NOPART) ? put.path : put.part;
	unsigned t = now_ms();
	if (off) {
		put.fd = sceIoOpen(tmp, PSP_O_RDWR, 0777);
		if (put.fd < 0) { put.err = XE_RESUME; goto check_end; }
		long long end = sceIoLseek(put.fd, 0, PSP_SEEK_END);
		if (end != (long long)off) { put.err = XE_RESUME; goto check_end; }
		sceIoLseek(put.fd, 0, PSP_SEEK_SET);
		int r = file_crc(put.fd, off, &put.crc);
		if (r < 0) { put.err = r; goto check_end; }
		sceIoLseek(put.fd, 0, PSP_SEEK_END);
		put.done = off;
	} else {
		if ((flags & (PF_DIRECT | PF_NEW | PF_MTIME)) == (PF_DIRECT | PF_NEW | PF_MTIME) && !(flags & (PF_KEEP | PF_NOPART))
		    && g_jnl_active && put.mtime) {
			/* journaled new file: straight to its final name. Never over an existing file: EXCL, and (in case the FAT
			 * driver ignores EXCL) no TRUNC + an end check: a file that is there after all goes the .part way */
			int om = PSP_O_WRONLY | PSP_O_CREAT | PSP_O_EXCL;
			TR("put %u direct open %s", seq, put.path);
			SceUID fd = sceIoOpen(put.path, om, 0777);
			if (fd == (SceUID)0x80010002) { mkdirs(put.path, 0); fd = sceIoOpen(put.path, om, 0777); }
			long long end = fd >= 0 ? sceIoLseek(fd, 0, PSP_SEEK_END) : 0;
			TR("put %u direct open -> %08X end %d", seq, (unsigned)fd, (int)end);
			if (fd >= 0 && end != 0) { sceIoClose(fd); fd = 0x80010011; }
			if (fd >= 0) { put.fd = fd; put.flags |= PF_NOPART; }
			else if (fd == (SceUID)0x80010011) put.flags &= ~PF_NEW;   /* it IS there: the normal replace */
			/* any other refusal (a driver without EXCL?): the .part way below, as for every other file */
		}
		if (put.fd < 0 && !put.err) {
			int om = PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC;
			put.fd = sceIoOpen(tmp, om, 0777);
			if (put.fd < 0) { mkdirs(put.path, 0); put.fd = sceIoOpen(tmp, om, 0777); }
			if (put.fd < 0) put.err = put.fd;
			TR("put %u open %s -> %08X", seq, tmp, (unsigned)put.fd);
		}
	}
	st.t_open += now_ms() - t;
check_end:
	if (put.err && put.fd >= 0) { sceIoClose(put.fd); put.fd = -1; }
	if (!put.left) put_finish();
}
int cardio_begin(void);
/* the async write in flight (if any) is done: its result counts like a sync write's; the card lock goes */
static void wwait(void) {
	if (!w_pend) return;
	unsigned t = now_ms();
	SceInt64 res = 0;
	int r = sceIoWaitAsync(put.fd, &res);
	st.t_write += now_ms() - t;
	cardio_unlock();
	int n = w_pend; w_pend = 0;
	if (r < 0 || res != n) { if (!put.err) put.err = r < 0 ? r : res < 0 ? (int)res : (int)XE_SIZE; return; }
	put.done += n; st.bytes += n;
	if (xs && !put.jnl) { xs_begin(); xs->fdone += n; xs->done += n; xs_end(); }
}
/* a full gather buffer mid-file: written async when there is a second buffer, the next piece goes to that one */
static void wflush_full(void) {
	wwait();
	if (!wbuf2 || put.err || put.fd < 0 || put.jnl) { wflush(); return; }
	if (!put.async) {   /* the fd's async thread runs at the writer's priority (in a game, the game's threads would
	                     * starve a lower one while the writer waits for it) */
		sceIoChangeAsyncPriority(put.fd, sceKernelGetThreadCurrentPriority());
		put.async = 1;
	}
	int e = cardio_begin();
	if (e) { put.err = e; wfill = 0; return; }
	int r = sceIoWriteAsync(put.fd, wbuf, wfill);
	if (r < 0) { cardio_unlock(); put.err = r; wfill = 0; return; }
	w_pend = wfill;
	unsigned char *b = wbuf; wbuf = wbuf2; wbuf2 = b;
	wfill = 0;
}
static void wflush(void) {
	wwait();
	if (wfill && !put.err && put.fd >= 0) {
		unsigned t = now_ms();
		int w = sceIoWrite(put.fd, wbuf, wfill);
		st.t_write += now_ms() - t;
		if (w != wfill) put.err = w < 0 ? w : (int)XE_SIZE;
		else {
			put.done += wfill; st.bytes += wfill;
			if (xs && !put.jnl) { xs_begin(); xs->fdone += wfill; xs->done += wfill; xs_end(); }
		}
	}
	wfill = 0;
}
static void put_data(const unsigned char *p, int n) {
	put.left -= n;
	if (!put.err) {
		put.crc = crc_upd(put.crc, p, n);
		while (n > 0) {
			int k = WBUF - wfill; if (k > n) k = n;
			memcpy(wbuf + wfill, p, k); wfill += k; p += k; n -= k;
			if (wfill == WBUF) wflush_full();
		}
	}
	if (!put.left) put_finish();
}

/* free / total bytes and the cluster size of ms0: (devctl 0x02425818, as the XMB's "free space") */
struct dgi { unsigned btotal, bfree, unk, ssize, sects; };
static int card_space(unsigned long long *fr, unsigned long long *tot, unsigned *cl) {
	struct dgi info; struct dgi *p = &info;
	memset(&info, 0, sizeof info);
	int r = sceIoDevctl(link_root(), 0x02425818, &p, sizeof p, NULL, 0);
	if (r < 0) return r;
	*cl = info.ssize * info.sects;
	*fr = (unsigned long long)info.bfree * *cl;
	*tot = (unsigned long long)info.btotal * *cl;
	return 0;
}

/* ---- other commands ---- */
static int rm_tree(const char *p, int *count) {
	SceUID d = sceIoDopen(p);
	if (d < 0) return d;
	static SceIoDirent e;   /* recursion shares it: name copied before descending */
	int err = 0;
	for (;;) {
		memset(&e, 0, sizeof e);
		if (sceIoDread(d, &e) <= 0) break;
		if (!strcmp(e.d_name, ".") || !strcmp(e.d_name, "..")) continue;
		char c[256]; fmt(c, sizeof c, "%s/%s", p, e.d_name);
		int r = FIO_S_ISDIR(e.d_stat.st_mode) ? rm_tree(c, count) : sceIoRemove(c);
		if (r >= 0 && !FIO_S_ISDIR(e.d_stat.st_mode)) (*count)++;
		if (r < 0 && !err) err = r;
	}
	sceIoDclose(d);
	int r = sceIoRmdir(p);
	return err ? err : r;
}
static int clean_parts(const char *p, int *count, int depth) {
	if (depth > 16) return 0;
	SceUID d = sceIoDopen(p);
	if (d < 0) return d;
	SceIoDirent e;
	for (;;) {
		memset(&e, 0, sizeof e);
		if (sceIoDread(d, &e) <= 0) break;
		if (!strcmp(e.d_name, ".") || !strcmp(e.d_name, "..")) continue;
		char c[256]; fmt(c, sizeof c, "%s/%s", p, e.d_name);
		int l = strlen(e.d_name);
		if (FIO_S_ISDIR(e.d_stat.st_mode)) clean_parts(c, count, depth + 1);
		else if (l > 5 && !strcmp(e.d_name + l - 5, ".part") && !busy(c) && sceIoRemove(c) >= 0) (*count)++;
	}
	sceIoDclose(d);
	return 0;
}
/* v4: make the journal's files safe after a crash / power loss mid-batch: a listed direct file whose size or mtime is
 * wrong is half-written (mtime is set last) -> removed; a listed .part -> removed (unless JF_KEEP). Entries in the
 * running game's folder are left alone and the journal stays for later (XE_BUSY); else the journal goes. A torn
 * tail (cut off while the journal itself was being written: no direct file was written yet) ends the walk. */
static int jnl_exists(void) { SceIoStat s; return sceIoGetstat(JNL_PATH, &s) >= 0; }
static int jnl_recover(int *removed) {
	*removed = 0;
	SceUID fd = sceIoOpen(JNL_PATH, PSP_O_RDONLY, 0);
	if (fd < 0) { g_jnl_clean = 1; return 0; }
	int have = 0, kept = 0, r = 1;
	while (r > 0) {
		r = sceIoRead(fd, scratch + have, sizeof scratch - have);
		if (r < 0) { kept = 1; break; }
		have += r;
		int pos = 0;
		while (have - pos >= JE_HDR) {
			unsigned long long size; unsigned mtime; unsigned short fl, pn;
			const unsigned char *e = scratch + pos;
			memcpy(&size, e, 8); memcpy(&mtime, e + 12, 4); memcpy(&fl, e + 16, 2); memcpy(&pn, e + 18, 2);
			if (!pn || pn > 239) { r = 0; pos = have; break; }   /* garbage: stop */
			if (have - pos < JE_HDR + pn) break;
			char p[240]; memcpy(p, e + JE_HDR, pn); p[pn] = 0;
			pos += JE_HDR + pn;
			if (!path_ok(p)) continue;
			if (busy(p)) { kept = 1; continue; }
			if (fl & JF_DIRECT) {
				SceIoStat s; memset(&s, 0, sizeof s);
				if (sceIoGetstat(p, &s) >= 0 && !FIO_S_ISDIR(s.st_mode)) {
					int d = (int)(dt_to_unix(&s.sce_st_mtime) - mtime);
					if ((unsigned long long)s.st_size != size || d > 2 || d < -2) { if (sceIoRemove(p) >= 0) (*removed)++; }
				}
			} else if (!(fl & JF_KEEP)) {
				char q[248]; fmt(q, sizeof q, "%s.part", p);
				if (sceIoRemove(q) >= 0) (*removed)++;
			}
		}
		memmove(scratch, scratch + pos, have - pos); have -= pos;
	}
	sceIoClose(fd);
	st.recovered += *removed;
	if (*removed) logf_("xfer: journal recovery removed %d half-written file(s)%s", *removed, kept ? ", kept the journal (busy folder)" : "");
	if (kept) return XE_BUSY;
	sceIoRemove(JNL_PATH);
	g_jnl_clean = 1;
	return 0;
}
/* an old journal before a new batch: just removed when this module saw every file end properly, else checked */
static int jnl_settle(int *removed) {
	*removed = 0;
	if (g_jnl_active) return 0;   /* this session's own journal (SBEGIN rewrites it) */
	if (g_jnl_clean) { sceIoRemove(JNL_PATH); return 0; }
	return jnl_recover(removed);
}

/* relative names below the manifest root */
static int manifest_dir(unsigned seq, const char *root, const char *rel, unsigned flags, int depth, int *count) {
	char p[256];
	fmt(p, sizeof p, rel[0] ? "%s/%s" : "%s", root, rel);
	unsigned t0 = sceKernelGetSystemTimeLow();
	SceUID d = sceIoDopen(p);
	st.us_dopen += sceKernelGetSystemTimeLow() - t0; st.n_dirs++;
	if (d < 0) return d;
	SceIoDirent e;
	for (;;) {
		memset(&e, 0, sizeof e);
		t0 = sceKernelGetSystemTimeLow();
		int dr = sceIoDread(d, &e);
		st.us_dread += sceKernelGetSystemTimeLow() - t0;
		if (dr <= 0) break;
		if (!strcmp(e.d_name, ".") || !strcmp(e.d_name, "..")) continue;
		char r[256]; fmt(r, sizeof r, rel[0] ? "%s/%s" : "%s%s", rel, e.d_name);
		int isdir = FIO_S_ISDIR(e.d_stat.st_mode);
		unsigned crc = 0; int s = 0;
		if (!isdir && (flags & MF_HASH)) { char f[256]; fmt(f, sizeof f, "%s/%s", root, r); s = path_crc(f, &crc, NULL); }
		o_entry(seq, s, isdir, e.d_stat.st_size, dt_to_unix(&e.d_stat.sce_st_mtime), crc, r);
		(*count)++;
		if (isdir && (flags & MF_RECURSIVE) && depth < 16) manifest_dir(seq, root, r, flags, depth + 1, count);
	}
	t0 = sceKernelGetSystemTimeLow();
	sceIoDclose(d);
	st.us_dclose += sceKernelGetSystemTimeLow() - t0;
	return 0;
}
static void do_get(unsigned seq, const unsigned char *pl, int n) {
	unsigned long long off, len;
	char p[240];
	if (n < 17) { o_result(seq, XE_PROTO, 0, 0, 0, NULL); return; }
	memcpy(&off, pl, 8); memcpy(&len, pl + 8, 8);
	int pn = n - 16; if (pn > (int)sizeof p - 1) pn = sizeof p - 1;
	memcpy(p, pl + 16, pn); p[pn] = 0;
	unsigned t0 = now_ms();
	struct { int status; unsigned long long total, n; } __attribute__((packed)) dh = { 0, 0, 0 };
	SceUID fd = path_ok(p) ? sceIoOpen(p, PSP_O_RDONLY, 0) : (SceUID)XE_PATH;
	if (fd < 0) { dh.status = fd; o_msg(R_DATA, seq, &dh, sizeof dh, NULL, 0); o_result(seq, fd, 0, 0, 0, p); return; }
	long long total = sceIoLseek(fd, 0, PSP_SEEK_END);
	if (off > (unsigned long long)total) off = total;
	if (!len || off + len > (unsigned long long)total) len = total - off;
	sceIoLseek(fd, off, PSP_SEEK_SET);
	dh.total = total; dh.n = len;
	o_msg(R_DATA, seq, &dh, sizeof dh, NULL, 0);
	o_flush();
	unsigned crc = 0; unsigned long long sent = 0; int err = 0;
	while (sent < len && !o_dead) {
		int k = len - sent > sizeof scratch ? (int)sizeof scratch : (int)(len - sent);
		int r = sceIoRead(fd, scratch, k);
		if (r != k) { err = r < 0 ? r : (int)XE_SIZE; memset(scratch, 0, k); r = k; }   /* keep the stream in sync */
		crc = crc_upd(crc, scratch, r);
		if (tun_send(scratch, r, g_gen) != r) { o_dead = 1; g_stop = 1; break; }
		sent += r;
	}
	sceIoClose(fd);
	o_result(seq, err, crc, sent, now_ms() - t0, p);
}
static void str_arg(char *d, int dn, const unsigned char *s, int n) { if (n > dn - 1) n = dn - 1; memcpy(d, s, n); d[n] = 0; }

/* Deletes, file by file: each one cost 2-3 FAT lookups (remove <path>, remove <path>.part and, for a missing path,
 * rmdir), each a scan of the folder in the FAT driver: 1000 deletes took 47-59 s on the Street, even of files that were
 * not there. From the 2nd delete in a row into one folder, ONE listing of the folder says which names exist (a 32-bit
 * hash per entry, folders marked): a missing name is answered without touching the card, a file costs one remove (its
 * .part only when listed), a folder one rmdir. The listing is trusted for 2 s (the launcher may write there meanwhile;
 * a stale "exists" only costs a failed remove) and only for plain ASCII names without '~' (short-name aliases,
 * Shift-JIS bytes: the old way). Any other command forgets it (a PUT / MKDIR / RENAME changes folders). */
#define DC_MAX 1024
enum { DC_UNKNOWN, DC_MISSING, DC_FILE, DC_DIR };
static char dc_dir[240];
static int dc_state;                 /* 0 none, 1 one delete seen in dc_dir, 2 listed */
static int dc_n, dc_full;            /* names listed; more than DC_MAX entries (names unknown) */
static unsigned dc_t, dc_h[DC_MAX];  /* listing time; name hash, | 1 for folders */
static unsigned dc_hash(const char *s) {   /* FNV-1a, ASCII case folded (FAT names are case-insensitive) */
	unsigned h = 2166136261u;
	for (; *s; s++) { unsigned c = (unsigned char)*s; if (c >= 'A' && c <= 'Z') c |= 0x20; h = (h ^ c) * 16777619u; }
	return h & ~1u;
}
static int dc_plain(const char *s) { for (; *s; s++) if ((unsigned char)*s >= 0x80 || *s == '~') return 0; return 1; }
static int dc_find(const char *name) {
	if (dc_state != 2 || dc_full || !dc_plain(name)) return DC_UNKNOWN;
	unsigned h = dc_hash(name); int k = DC_MISSING;
	for (int i = 0; i < dc_n; i++)
		if ((dc_h[i] & ~1u) == h) { if (k != DC_MISSING) return DC_UNKNOWN; k = (dc_h[i] & 1) ? DC_DIR : DC_FILE; }
	return k;
}
/* the folder of p listed when worth it; returns the name part of p (NULL: not cacheable) */
static const char *dc_prepare(const char *p) {
	const char *s = strrchr(p, '/');
	int l = s ? (int)(s - p) : -1;
	if (l <= 0 || l >= (int)sizeof dc_dir) return NULL;
	if (dc_state == 0 || strncmp(dc_dir, p, l) || dc_dir[l]) {
		memcpy(dc_dir, p, l); dc_dir[l] = 0; dc_state = 1;
		return NULL;
	}
	if (dc_state == 2 && now_ms() - dc_t > 2000) dc_state = 1;
	if (dc_state == 1) {
		dc_n = dc_full = 0; dc_t = now_ms();
		SceUID d = sceIoDopen(dc_dir);
		if (d == (SceUID)0x80010002) { dc_state = 2; return s + 1; }   /* no folder: nothing in it */
		if (d < 0) return NULL;
		static SceIoDirent e;
		for (;;) {
			memset(&e, 0, sizeof e);
			if (sceIoDread(d, &e) <= 0) break;
			if (dc_n < DC_MAX) dc_h[dc_n++] = dc_hash(e.d_name) | (FIO_S_ISDIR(e.d_stat.st_mode) ? 1u : 0u);
			else dc_full = 1;
		}
		sceIoDclose(d);
		dc_state = 2;
	}
	return s + 1;
}

static void do_cmd(const struct xhdr *h, const unsigned char *pl, int n) {
	char p[240];
	unsigned t0 = now_ms();
	if (h->type != T_PUT) TR("cmd %u type %u flags %02X len %d", h->seq, h->type, h->flags, n);
	if (h->type != T_DELETE) dc_state = 0;
	switch (h->type) {
	case T_HELLO: {
		unsigned long long fr = 0, tot = 0; unsigned cl = 0;
		card_space(&fr, &tot, &cl);
		int jpend = !g_jnl_clean && jnl_exists();   /* a journal from before this module loaded (crash?) waits */
		if (!jpend) g_jnl_clean = 1;
		struct { unsigned version, chunk, nbufs, flags; unsigned long long free_b, total_b; unsigned cluster; } __attribute__((packed)) r =
			{ XF_VERSION, chunk, nbufs, (in_launcher() ? 1u : 0u) | (jpend ? 2u : 0u), fr, tot, cl };
		char g[PSPURP_HOME_MAX + 8];
		const char *b = g_busy[0] ? g_busy : (in_launcher() ? "" : games_dir(g));
		o_msg(R_HELLO, h->seq, &r, sizeof r, b, strlen(b));
		o_flush();
		break; }
	case T_STATFS: {
		unsigned long long fr = 0, tot = 0; unsigned cl = 0;
		int r = card_space(&fr, &tot, &cl);
		struct { int status; unsigned long long free_b, total_b; unsigned cluster; } __attribute__((packed)) d = { r < 0 ? r : 0, fr, tot, cl };
		o_msg(R_STATFS, h->seq, &d, sizeof d, NULL, 0);
		o_flush();
		break; }
	case T_PING: o_result(h->seq, 0, 0, 0, 0, NULL); o_flush(); break;
	case T_CLOCK: {   /* payload empty = read; else {u64 unix(0 keep), i32 tz(CLOCK_KEEP), i32 dst(-1)}; flags 1 = manual */
		int r = 0;
		if (n >= 16) {
			unsigned long long u; int tz, dst;
			memcpy(&u, pl, 8); memcpy(&tz, pl + 8, 4); memcpy(&dst, pl + 12, 4);
			r = link_clock_set(u, tz, dst, h->flags & 1);
		}
		unsigned long long cu = 0; int ctz = 0, cdst = 0;
		int g = link_clock_get(&cu, &ctz, &cdst);
		struct { int status; unsigned long long unix_s; int tz, dst; } __attribute__((packed)) c = { r ? r : (g < 0 ? g : 0), cu, ctz, cdst };
		o_msg(R_CLOCK, h->seq, &c, sizeof c, NULL, 0);
		o_flush();
		break; }
	case T_PUT: put_begin(h->seq, h->flags, pl, n); break;
	case T_BATCH: {   /* payload: u32 files, u64 bytes, label (UTF-8, shown on the PSP) */
		unsigned files = 0; unsigned long long bytes = 0;
		if (n >= 12) { memcpy(&files, pl, 4); memcpy(&bytes, pl + 4, 8); }
		xs_new_batch(files, bytes, (const char *)pl + 12, n - 12);
		g_batch_err = 0; g_card_refused = 0;
		if (!files) { xs_begin(); if (xs) xs->state = XS_DONE; xs_end(); }   /* an empty batch */
		o_result(h->seq, n >= 12 ? 0 : XE_PROTO, 0, 0, 0, NULL);
		break; }
	case T_SBEGIN: {   /* v4: u32 files, u64 bytes, u32 list length, label; then the list (journal) as raw bytes */
		unsigned files = 0, ll = 0; unsigned long long bytes = 0;
		if (n < 16) { o_result(h->seq, XE_PROTO, 0, 0, 0, NULL); o_flush(); g_stop = 1; break; }
		memcpy(&files, pl, 4); memcpy(&bytes, pl + 4, 8); memcpy(&ll, pl + 12, 4);
		xs_new_batch(files, bytes, (const char *)pl + 16, n - 16);
		g_batch_err = 0; g_card_refused = 0;
		if (!files) { xs_begin(); if (xs) xs->state = XS_DONE; xs_end(); }
		TR("sbegin %u files %u list %u: settle old journal (clean %d)", h->seq, files, ll, g_jnl_clean);
		int rm, r = jnl_settle(&rm);
		TR("sbegin %u settle -> %08X (%d removed), open journal", h->seq, (unsigned)r, rm);
		g_jnl_active = 0;
		memset(&put, 0, sizeof put);
		wfill = 0;
		put.fd = -1; put.seq = h->seq; put.flags = PF_NOPART; put.t0 = t0; put.jnl = 1; put.active = 1;
		strcpy(put.path, JNL_PATH);
		put.size = put.left = ll;
		if (ll > JNL_MAX) put.err = XE_RANGE;
		else if (r) put.err = r;   /* an old journal had to stay (busy folder): this batch goes the .part way */
		else if (ll) {
			int om = PSP_O_WRONLY | PSP_O_CREAT | PSP_O_TRUNC;
			put.fd = sceIoOpen(JNL_PATH, om, 0777);
			if (put.fd < 0) { mkdirs(JNL_PATH, 0); put.fd = sceIoOpen(JNL_PATH, om, 0777); }
			if (put.fd < 0) put.err = put.fd;
		}
		TR("sbegin %u journal open -> %08X", h->seq, (unsigned)put.fd);
		if (!put.left) put_finish();
		break; }
	case T_SCOMMIT: {   /* v4: the PC checked the verify list: the batch's journal goes */
		int r = 0;
		if (g_jnl_active) { r = sceIoRemove(JNL_PATH); g_jnl_active = 0; }
		o_result(h->seq, r < 0 ? r : 0, 0, 0, now_ms() - t0, NULL);
		o_flush();
		break; }
	case T_RECOVER: {   /* v4: settle a journal left by an earlier batch (bytes = half-written files removed) */
		int rm, r = jnl_settle(&rm);
		o_result(h->seq, r, 0, rm, now_ms() - t0, NULL);
		o_flush();
		break; }
	case T_DELETE: {
		str_arg(p, sizeof p, pl, n);
		int r, cnt = 0;
		if (!path_ok(p)) r = XE_PATH;
		else if (busy(p)) r = XE_BUSY;
		else if (h->flags & DF_RECURSIVE) {
			if (protected_dir(p)) r = XE_ROOT;
			else { SceIoStat s; r = sceIoGetstat(p, &s); if (r >= 0) r = FIO_S_ISDIR(s.st_mode) ? rm_tree(p, &cnt) : sceIoRemove(p); }
		} else {
			char q[248]; fmt(q, sizeof q, "%s.part", p);
			const char *nm = dc_prepare(p);
			int k = nm ? dc_find(nm) : DC_UNKNOWN, kq = DC_UNKNOWN;
			if (nm) { char qn[248]; fmt(qn, sizeof qn, "%s.part", nm); kq = dc_find(qn); }
			if (k == DC_DIR) r = sceIoRmdir(p);
			else {
				r = k == DC_MISSING ? (int)0x80010002 : sceIoRemove(p);
				if (kq != DC_MISSING && sceIoRemove(q) >= 0 && r < 0) r = 0;
				if (r < 0 && k == DC_UNKNOWN) { int d = sceIoRmdir(p); if (d >= 0) r = 0; }
			}
		}
		o_result(h->seq, r < 0 ? r : 0, 0, cnt, now_ms() - t0, p);
		break; }
	case T_MKDIR: {
		str_arg(p, sizeof p, pl, n);
		int r = !path_ok(p) ? (int)XE_PATH : busy(p) ? (int)XE_BUSY : 0;
		if (!r) { mkdirs(p, 1); SceIoStat s; r = sceIoGetstat(p, &s); if (r >= 0) r = FIO_S_ISDIR(s.st_mode) ? 0 : (int)0x80010014; }
		o_result(h->seq, r, 0, 0, now_ms() - t0, p);
		break; }
	case T_RENAME: {
		str_arg(p, sizeof p, pl, n);
		int a = strlen(p);
		char q[240]; str_arg(q, sizeof q, pl + a + 1, n - a - 1 > 0 ? n - a - 1 : 0);
		int r = (!path_ok(p) || !path_ok(q)) ? (int)XE_PATH : (busy(p) || busy(q)) ? (int)XE_BUSY : 0;
		if (!r) {   /* FAT rename across folders renames IN PLACE under the new name and says ok: refuse it */
			const char *sp = strrchr(p, '/'), *sq = strrchr(q, '/');
			int lp = sp ? sp - p : 0, lq = sq ? sq - q : 0;
			if (lp != lq) r = XE_XDIR;
			for (int i = 0; !r && i < lp; i++) if (lc(p[i]) != lc(q[i])) r = XE_XDIR;
		}
		if (!r) {
			/* overwrite: the old q aside first, back if the rename fails (never remove-then-rename: see put_finish) */
			char old[248]; int moved = 0;
			if (h->flags & RF_OVERWRITE) {
				fmt(old, sizeof old, "%s.old", q);
				sceIoRemove(old);
				int r0 = sceIoRename(q, old);
				if (r0 >= 0) moved = 1; else if (r0 != (int)0x80010002) r = r0;
			}
			if (!r) {
				r = sceIoRename(p, q);
				if (r < 0 && moved) sceIoRename(old, q); else if (moved) sceIoRemove(old);
			}
		}
		o_result(h->seq, r < 0 ? r : 0, 0, 0, now_ms() - t0, p);
		break; }
	case T_MANIFEST: {
		str_arg(p, sizeof p, pl, n);
		int cnt = 0, r = path_ok(p) ? manifest_dir(h->seq, p, "", h->flags, 0, &cnt) : (int)XE_PATH;
		struct { int status; unsigned count; } __attribute__((packed)) d = { r < 0 ? r : 0, cnt };
		o_msg(R_DONE, h->seq, &d, sizeof d, NULL, 0);
		break; }
	case T_STAT: {   /* NUL-separated paths; flags MF_HASH */
		int i = 0, cnt = 0;
		while (i < n) {
			int l = 0; while (i + l < n && pl[i + l]) l++;
			str_arg(p, sizeof p, pl + i, l); i += l + 1;
			if (!p[0]) continue;
			SceIoStat s; memset(&s, 0, sizeof s);
			int r = path_ok(p) ? sceIoGetstat(p, &s) : (int)XE_PATH;
			unsigned crc = 0;
			if (r >= 0 && !FIO_S_ISDIR(s.st_mode) && (h->flags & MF_HASH)) r = path_crc(p, &crc, NULL);
			o_entry(h->seq, r < 0 ? r : 0, r >= 0 && FIO_S_ISDIR(s.st_mode), s.st_size, dt_to_unix(&s.sce_st_mtime), crc, p);
			cnt++;
		}
		struct { int status; unsigned count; } __attribute__((packed)) d = { 0, cnt };
		o_msg(R_DONE, h->seq, &d, sizeof d, NULL, 0);
		break; }
	case T_GET: do_get(h->seq, pl, n); break;
	case T_SYNC: { int r = sceIoSync(link_root(), 0); o_result(h->seq, r < 0 ? r : 0, 0, 0, now_ms() - t0, NULL); o_flush(); break; }
	case T_CLEAN: {
		str_arg(p, sizeof p, pl, n);
		int cnt = 0, r = path_ok(p) ? clean_parts(p, &cnt, 0) : (int)XE_PATH;
		o_result(h->seq, r < 0 ? r : 0, 0, cnt, now_ms() - t0, p);
		break; }
	case T_BYE: {
		int r = sceIoSync(link_root(), 0);
		o_result(h->seq, r < 0 ? r : 0, 0, st.bytes, now_ms() - t0, NULL);
		o_flush();
		g_stop = 1;
		break; }
	default:
		o_result(h->seq, XE_PROTO, 0, 0, 0, NULL);
		o_flush();
		g_stop = 1;
	}
}

/* ---- stream parser (writer thread) ---- */
static unsigned char hbuf[sizeof(struct xhdr)];
static unsigned char pbuf[4096 + 64];
static int hgot, pgot, ptotal, in_payload;
static void parse(unsigned char *d, int n) {
	while (n > 0 && !g_stop) {
		if (put.active) {
			int k = put.left < (unsigned long long)n ? (int)put.left : n;
			put_data(d, k); d += k; n -= k;
			continue;
		}
		if (!in_payload) {
			int k = sizeof hbuf - hgot; if (k > n) k = n;
			memcpy(hbuf + hgot, d, k); hgot += k; d += k; n -= k;
			if (hgot < (int)sizeof hbuf) return;
			struct xhdr *h = (struct xhdr *)hbuf;
			if (h->magic != XF_MAGIC || h->plen > 4096) { o_result(h->seq, XE_PROTO, 0, 0, 0, NULL); o_flush(); g_stop = 1; return; }
			in_payload = 1; pgot = 0; ptotal = h->plen;
		}
		int k = ptotal - pgot; if (k > n) k = n;
		memcpy(pbuf + pgot, d, k); pgot += k; d += k; n -= k;
		if (pgot < ptotal) return;
		in_payload = 0; hgot = 0;
		pbuf[ptotal] = 0;
		do_cmd((struct xhdr *)hbuf, pbuf, ptotal);
	}
}

static volatile int w_io;   /* the writer holds the link's IO lock */
/* the async card write in flight is done and the IO lock goes (before the writer waits for data, at a stop) */
static void w_release(void) {
	if (!w_io) return;
	wwait();
	w_io = 0; link_io_unlock();
}
static int writer_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	for (;;) {
		unsigned t = now_ms();
		int r = sceKernelPollSema(sem_full, 1);
		/* nothing queued: the answers go out NOW (a request's answer waited up to 20 ms for an idle timeout before),
		 * a card write in flight is finished, then wait for data */
		if (r < 0) { w_release(); o_flush(); r = sceKernelWaitSema(sem_full, 1, NULL); }
		st.t_wait_w += now_ms() - t;
		if (r < 0) break;
		int i = q_idx[q_head], n = q_len[q_head]; q_head = (q_head + 1) % 8;
		if (i < 0) break;   /* end of stream */
		/* every Memory Stick write of the session (PUT open / write / close / rename, DELETE, RENAME, CLEAN,
		 * MKDIR) happens inside parse: under the link's IO lock (shell file commands take it too; xfer_stop takes
		 * it before it cuts this thread off, so a write is never killed half way and the .part is never closed or
		 * removed while a write to it is still running). An async write still in flight keeps it held (w_release). */
		if (!g_stop) {
			if (!w_io) { link_io_lock(0); w_io = 1; }
			parse(bufs[i], n);
			if (!w_pend || g_stop) w_release();
		}
		f_idx[f_tail] = i; f_tail = (f_tail + 1) % 8;
		sceKernelSignalSema(sem_free, 1);
	}
	if (put.active) { if (!w_io) { link_io_lock(0); w_io = 1; } put_abort(); }
	w_release();
	o_flush();
	return 0;
}

/* the writer thread: its stack from kernel partition 1 when that leaves cardio's floor + slack, else from partition 4.
 * Partition 4 (0x88300000, 1 MB) is the Media Engine's memory: me_wrapper boots the ME image there (at boot and on
 * every resume from sleep) and zeroes the rest of it up to 0x88400000 (uOFW me_wrapper.c decompressAndRunMeImage),
 * and games' audio / video codecs run on the ME out of it. A writer (idle PC sessions keep it for hours) parked
 * there across a sleep or next to the ME's data is a crash waiting. Since the WiFi ring left partition 1
 * (net_xport.c) partition 1 has room for the stack in the launcher; partition 4 stays the fallback (2026-12-11).
 * A user memory stack (stackMpid 2) is refused for a kernel thread: 800200D1 (HW Slim 2026-12-11). */
static int writer_stack_part;   /* partition of the current writer's stack (session log) */
static SceUID writer_create(void) {
	int prio = in_launcher() ? 0x21 : 0x18;
	if (cardio_kernel_free_kb() >= (unsigned)XFER_KERNEL_LEFT_KB) {   /* stack + floor + 16 KB */
		SceUID t = sceKernelCreateThread("PURPXferWrite", writer_thread, prio, WRITER_STACK, 0, NULL);
		if (t >= 0) { writer_stack_part = 1; return t; }
	}
	if (sceKernelPartitionMaxFreeMemSize(4) >= WRITER_STACK + 4096) {
		SceKernelThreadOptParam o; o.size = sizeof o; o.stackMpid = 4;
		SceUID t = sceKernelCreateThread("PURPXferWrite", writer_thread, prio, WRITER_STACK, 0, &o);
		if (t >= 0) { writer_stack_part = 4; return t; }
		logf_("xfer: writer stack in partition 4 refused (%08X): partition 1", t);
	}
	writer_stack_part = 1;
	return sceKernelCreateThread("PURPXferWrite", writer_thread, prio, WRITER_STACK, 0, NULL);
}

static unsigned char carry[4096];   /* see session(): a takeover client's first data */
static int carry_len;
static unsigned carry_gen;
static void session(void) {
	memset(&st, 0, sizeof st);
	TR("session start (journal clean %d)", g_jnl_clean);
	unsigned t0 = now_ms();
	g_stop = 0; o_dead = 0; g_batch_err = 0; g_card_refused = 0;
	cardio_wait_ms = in_launcher() ? 30000 : 2000; cardio_mem_wait_ms = in_launcher() ? 2000 : 0; olen = 0; hgot = pgot = in_payload = 0; put.active = 0; put.fd = -1;
	dc_state = 0;       /* the folder listing of deletes (another session / USB storage may have changed the card) */
	g_jnl_active = 0;   /* a journal of an earlier session waits (consistent) until the next SBEGIN / RECOVER */
	if (alloc_bufs() < 0) { logf_("xfer: no memory for buffers"); carry_len = 0; return; }
	sem_free = sceKernelCreateSema("PURPXferFree", 0, nbufs, nbufs, NULL);
	sem_full = sceKernelCreateSema("PURPXferFull", 0, 0, 8, NULL);
	q_head = q_tail = f_head = f_tail = 0;
	for (int i = 0; i < nbufs; i++) { f_idx[f_tail] = i; f_tail = (f_tail + 1) % 8; }
	/* in the launcher the writer runs just BELOW its UI thread (0x20), at 0x21: at 0x18 the copy + CRC + Memory Stick work took
	 * every spare cycle and the launcher's screen froze for the whole transfer; it still gets each frame's idle
	 * time (the launcher waits for the vblank). In a game it keeps 0x18 (the game's threads may never idle). */
	SceUID wt = writer_create();
	writer_th = wt;
	sceKernelStartThread(wt, 0, NULL);
	int end = 0;
	unsigned last_data = now_ms();
	g_gen = 0;
	if (carry_len > 0 && carry_len <= chunk) {   /* the first data of a client that took over the last session */
		sceKernelWaitSema(sem_free, 1, NULL);
		int i = f_idx[f_head]; f_head = (f_head + 1) % 8;
		memcpy(bufs[i], carry, carry_len);
		g_gen = carry_gen; st.recvs++;
		q_idx[q_tail] = i; q_len[q_tail] = carry_len; q_tail = (q_tail + 1) % 8;
		sceKernelSignalSema(sem_full, 1);
	}
	carry_len = 0;
	while (!end) {
		unsigned t = now_ms();
		sceKernelWaitSema(sem_free, 1, NULL);
		st.t_wait_usb += now_ms() - t;
		int i = f_idx[f_head]; f_head = (f_head + 1) % 8;
		unsigned gen = 0;
		int r = g_stop ? TUN_EOF : link_quiet() ? -3 : tun_recv(bufs[i], chunk, 20, &gen);
		if (r > 0 && g_gen && gen != g_gen) {   /* another client: this session is over; its first data (a HELLO) is */
			if (r <= (int)sizeof carry) { memcpy(carry, bufs[i], r); carry_len = r; carry_gen = gen; }   /* kept */
			r = TUN_EOF;
		}
		if (r > 0) {
			if (!g_gen) g_gen = gen;
			st.recvs++; last_data = now_ms();
			q_idx[q_tail] = i; q_len[q_tail] = r; q_tail = (q_tail + 1) % 8;
			sceKernelSignalSema(sem_full, 1);
			continue;
		}
		f_idx[f_tail] = i; f_tail = (f_tail + 1) % 8;   /* give it back */
		sceKernelSignalSema(sem_free, 1);
		if (r == 0) {
			if (!g_gen) g_gen = gen;
			/* idle client: poll at ~12 Hz for half a minute (a sync's next request after its planning pause waited
			 * ~100 ms on average at 5 Hz), then at ~5 Hz */
			unsigned idle = now_ms() - last_data;
			if (idle > 2000) sceKernelDelayThread(idle > 30000 ? 180000 : 60000);
			continue;
		}
		st.last_recv = r;
		end = 1;   /* EOF, no client, USB gone, suspend */
	}
	q_idx[q_tail] = -1; q_len[q_tail] = 0; q_tail = (q_tail + 1) % 8;
	sceKernelSignalSema(sem_full, 1);
	sceKernelWaitThreadEnd(wt, NULL);
	sceKernelDeleteThread(wt);
	writer_th = -1;
	sceKernelDeleteSema(sem_free); sceKernelDeleteSema(sem_full);
	sem_free = sem_full = -1;
	int had_wbuf2 = wbuf2 != NULL;
	free_bufs();
	if (xs && xs->state == XS_ACTIVE) {   /* the session ended: a file cut off = an error, else done */
		xs_begin();
		if (xs->file_no && xs->fdone < xs->fsize) { xs->state = XS_ERROR; xs->err = XE_ABORT; }
		else xs->state = XS_DONE;
		xs_end();
	}
	st.ms = now_ms() - t0; st.sessions = st_last.sessions + 1;
	st_last = st; cardio_wait_ms = 30000; cardio_mem_wait_ms = 0;
	{
		extern int g_tun_err, g_tun_err_a, g_tun_err_b; extern unsigned g_tun_us_cmd, g_tun_us_data;
		logf_("xfer: session end: last recv %d, tun err %d (%08X, %d); usb cmd %u ms, data %u ms",
		      st.last_recv, g_tun_err, g_tun_err_a, g_tun_err_b, g_tun_us_cmd / 1000, g_tun_us_data / 1000);
		g_tun_err = 0; g_tun_us_cmd = g_tun_us_data = 0;
	}
	logf_("xfer: session %u: %u files (%u direct, %u recovered), %u bytes, %u errors (last %08X %s), %u ms; open %u write %u close %u rename %u meta %u, writer idle %u, chunk %dK x%d, write %dK%s, writer stack p%d",
	      st.sessions, st.files, st.direct, st.recovered, st.bytes, st.errors, st.last_err, st.err_path, st.ms, st.t_open, st.t_write, st.t_close, st.t_rename, st.t_meta, st.t_wait_w, chunk / 1024, nbufs,
	      WBUF / 1024, had_wbuf2 ? " x2" : "", writer_stack_part);
	if (st.n_dirs || st.n_flush)
		logf_("xfer: session %u listings: %u folders, dopen %u dread %u dclose %u ms; %u answer flushes %u ms",
		      st.sessions, st.n_dirs, st.us_dopen / 1000, st.us_dread / 1000, st.us_dclose / 1000, st.n_flush, st.us_flush / 1000);
	if (cardio_refused_mem || cardio_refused_busy || cardio_mem_waited)
		logf_("card: writes refused so far: %u low memory (last at free user %u KB, kernel %u KB), %u lock busy, %u waited out a dip; now free user %u KB, kernel %u KB",
		      cardio_refused_mem, cardio_refused_user_kb, cardio_refused_kernel_kb, cardio_refused_busy, cardio_mem_waited,
		      cardio_user_free_kb(), cardio_kernel_free_kb());
	log_flush();
}

static struct AsyncEndpoint wake_ep;
static volatile int g_quit;
int usbAsyncUnregister(unsigned int chan);
unsigned usb_conn_gen(void);
static unsigned tun_host_gen = 0xFFFFFFFF;
static int xfer_thread(SceSize args, void *argp) {
	(void)args; (void)argp;
	crc_init();
	usbAsyncRegister(TUN_WAKE_CHAN, &wake_ep);
	while (!g_quit) {
		unsigned char c[64];
		/* USB down (sleep, LoadExec, unplug): the event flags are gone and the read fails AT ONCE. Never spin
		 * here: a busy loop at this priority starved the kernel and froze every LoadExec and suspend. */
		if (link_quiet() || !usb_connected()) { sceKernelDelayThread(250000); continue; }
		if (carry_len > 0) {   /* a client took the last session over: serve it now, not after the next wake */
			if (tun_host_gen == usb_conn_gen()) { session(); continue; }
			carry_len = 0;
		}
		/* the last session ended because its client closed or the relay dropped it for a newer one: a client that is
		 * already waiting (the newer one; its wake may have come while the old session ran) is served now, not
		 * after the next wake / the 5 s probe (its HELLO waits 6.5 s, then it reconnects) */
		if (st_last.last_recv == TUN_EOF && tun_host_gen == usb_conn_gen()) {
			st_last.last_recv = 0;
			unsigned gen;
			if (tun_recv(scratch, 0, 0, &gen) == 0) { session(); continue; }
		}
		int w = usbAsyncReadWithTimeout(TUN_WAKE_CHAN, c, sizeof c, 5000000);
		if (g_quit) break;
		if (link_quiet() || !usb_connected()) { sceKernelDelayThread(250000); continue; }
		/* TUN_* go only to a host that sent a wake in THIS connection: a stock usbhostfs_pc never answers
		 * them, and the unanswered exchange would hold the USB lock forever (host0: + shell wedged) */
		if (w > 0) tun_host_gen = usb_conn_gen();
		if (w < 0) sceKernelDelayThread(100000);   /* a failed wait that did not time out: never spin */
		if (tun_host_gen != usb_conn_gen()) continue;
		if (w <= 0) {   /* no wake (missed?): is a client waiting? one tiny exchange per 5 s */
			unsigned gen;
			if (tun_recv(scratch, 0, 0, &gen) != 0) continue;
		}
		session();   /* a stale wake just finds no client (TUN_NOCLIENT) and ends at once */
	}
	return 0;
}
static SceUID xfer_th = -1, writer_th = -1;
void xfer_start(void) {
	g_quit = 0;
	xfer_th = sceKernelCreateThread("PURPXfer", xfer_thread, 0x12, 0x2000, 0, NULL);
	if (xfer_th >= 0) sceKernelStartThread(xfer_th, 0, NULL);
}
/* before LoadExec / module stop: no xfer thread may survive (blocked in a USB wait or looping) */
void xfer_stop(void) {
	g_quit = 1; g_stop = 1;
	/* the writer finishes the write it is in (<= one 128 KB piece; g_stop makes it skip the rest) and lets go of
	 * the IO lock; only then is it cut off and its file closed / removed. Not in 2 s (a stuck card): cut off
	 * anyway, but the file is left alone (no close / remove next to a write still in the driver); the next
	 * session's CLEAN removes a stale .part. */
	int locked = link_io_lock(2000);
	if (writer_th >= 0) { sceKernelTerminateDeleteThread(writer_th); writer_th = -1; }
	if (xfer_th >= 0) { sceKernelTerminateDeleteThread(xfer_th); xfer_th = -1; }
	if (locked) put_abort();   /* closed, and deleted unless PF_KEEP */
	else { logf_("xfer: stop: writer still busy after 2 s: cut off, %s left as it is", put.active ? put_tmp() : "nothing"); put.active = 0; put.fd = -1; g_jnl_clean = 0; }
	if (locked || w_io) link_io_unlock();   /* ours, or the one the cut-off writer held */
	w_io = 0;
	if (sem_free >= 0) { sceKernelDeleteSema(sem_free); sem_free = -1; }
	if (sem_full >= 0) { sceKernelDeleteSema(sem_full); sem_full = -1; }
	usbAsyncUnregister(TUN_WAKE_CHAN);
	free_bufs();
}
void xfer_status(void (*out)(const char *line)) {
	char b[300];
	fmt(b, sizeof b, "xfer: chunk %dK x %d, busy path '%s', in launcher %d", g_xfer_chunk_kb, g_xfer_bufs, g_busy, in_launcher()); out(b);
	fmt(b, sizeof b, "last session %u: %u files, %u bytes, %u ms, %u recvs, %u errors (last %08X %s)", st_last.sessions, st_last.files, st_last.bytes, st_last.ms, st_last.recvs, st_last.errors, st_last.last_err, st_last.err_path); out(b);
	fmt(b, sizeof b, "ms: open %u write %u close %u rename %u meta %u; waits: receiver for buffer %u, writer for data %u", st_last.t_open, st_last.t_write, st_last.t_close, st_last.t_rename, st_last.t_meta, st_last.t_wait_usb, st_last.t_wait_w); out(b);
}
