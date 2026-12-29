/* WiFi transport (WIFI.md), #included by usb_hostfs.c: the three USB endpoints emulated for pspurp_wnet.prx
 * (user module in the launcher that owns the TCP socket). Syscall bridge:
 *   pspurpLinkNetAttach(on)            on=1: the PC connection is up (= USB attach), 0: gone (= detach)
 *   pspurpLinkNetRx(ep, buf, len)      a frame from the PC: ep 2 = bulk out, ep 3 = async
 *   pspurpLinkNetTx(buf, max, tmo_us)  next bulk-in piece for the PC (> 0 bytes), 0 = timeout, < 0 = detached
 * USB semantics kept: a bulk-out request completes at its size or at the end of a short frame (len % 512 != 0),
 * bulk-in transfers larger than max leave in max-sized (multiple of 512) pieces. */
void fill_async(void *async_data, int len);
static volatile int g_xport;            /* 0 USB, 1 NET */
static volatile int g_net_up;
static SceUID g_netmtx = -1, g_netev = -1, g_netsp = -1;   /* g_netev: bulk-in waiting; g_netsp: ring space */
enum { NETEV_TX = 1, NETEV_SPACE = 2 };
#define NET_RING (48 * 1024)
#define NET_FRAMES 64
static unsigned char *g_ring;           /* bulk-out bytes from the PC */
static int g_rhead, g_rlen;             /* read position, bytes held */
static struct { int left, shortp; } g_fq[NET_FRAMES];
static int g_fhead, g_fcnt;
static void *g_out_ptr; static int g_out_size, g_out_got, g_out_pending;   /* the bulk-out request */
static const char *g_in_ptr; static int g_in_size, g_in_off, g_in_pending; /* the bulk-in transfer */
static SceUID g_ringblk = -1;
static int g_ring_part;                 /* partition of the ring (attach log) */
static volatile unsigned g_net_seen;    /* sceKernelGetSystemTimeLow of the last NetTx call */
static volatile int g_net_txout;        /* NetTx handed out bytes: wnet is (or was last) blocked in a TCP send */
int pspurpLinkNetAttach(int on);
void logf_(const char *f, ...);         /* link.c: link.log */
void logc_(const char *f, ...);         /* link.log only, buffered (no USB, no card write in the caller) */
unsigned cardio_kernel_free_kb(void), cardio_user_free_kb(void);
SceSize sceKernelPartitionMaxFreeMemSize(int pid);   /* pspsysmem_kernel.h (not included by usb_hostfs.c) */

/* pspurp_wnet.prx polls NetTx at least every 500 ms while it lives. It dies without a word when the launcher
 * starts a game (LoadExec unloads every user module): then nothing may wait for a PC that cannot answer. */
static int net_watchdog(SceSize a, void *p)
{
	while (1) {
		sceKernelDelayThread(1000000);
		/* a send of a 16 KB piece over 802.11b can stall for seconds (retries, other traffic): that is not a dead
		 * wnet (2026-12-10 hang repro: link detached mid-pull). Give a blocked send 20 s, an idle poll 3 s. */
		unsigned idle = sceKernelGetSystemTimeLow() - g_net_seen, lim = g_net_txout ? 20000000 : 3000000;
		static unsigned slow_seen;   /* log each slow send once (evidence for the 3 s limit being too short) */
		if (g_net_up && g_net_txout && idle > 3000000 && slow_seen != g_net_seen) { slow_seen = g_net_seen; logf_("net: send blocked > 3 s (old watchdog would detach)"); }
		if (g_net_up && idle > lim) { logf_("net: watchdog detach (no NetTx for %u ms, in send %d)", idle / 1000, g_net_txout); pspurpLinkNetAttach(0); }
	}
	return 0;
}

static int net_init(void)
{
	if (g_netmtx >= 0) return 0;
	/* The ring from the launcher's user partition, not kernel partition 1: with pspurp_wnet up partition 1 idles at
	 * ~94 KB, and a menu plugin build 30 KB bigger (163 KB instead of 133 KB) left it at 63.75 KB, under cardio's
	 * 64 KB floor: every card write failed 80020190 until the old menu was back (Slim 2026-12-11). The WiFi link
	 * only runs in the launcher (WIFI.md), which has ~2.5 MB of user memory free; the PC's frames are copied in by
	 * the link (kernel), so user memory is fine. Partition 1 only when the launcher isn't there or is short. */
	if (sceKernelFindModuleByName("PSPURPLauncher") && sceKernelPartitionMaxFreeMemSize(2) >= NET_RING + 1536 * 1024) {
		g_ringblk = sceKernelAllocPartitionMemory(2, "PURPNetRing", PSP_SMEM_Low, NET_RING, NULL);
		g_ring_part = 2;
	}
	if (g_ringblk < 0) { g_ringblk = sceKernelAllocPartitionMemory(1, "PURPNetRing", PSP_SMEM_Low, NET_RING, NULL); g_ring_part = 1; }
	if (g_ringblk < 0) return g_ringblk;
	g_ring = sceKernelGetBlockHeadAddr(g_ringblk);
	g_netmtx = sceKernelCreateSema("PURPNetMtx", 0, 1, 1, NULL);
	g_netev = sceKernelCreateEventFlag("PURPNetEv", 0x200, 0, NULL);
	g_netsp = sceKernelCreateEventFlag("PURPNetSp", 0x200, 0, NULL);
	SceUID th = sceKernelCreateThread("PURPNetWd", net_watchdog, 0x30, 0x800, 0, NULL);
	if (th >= 0) sceKernelStartThread(th, 0, NULL);
	return 0;
}
static void net_lock(void) { sceKernelWaitSema(g_netmtx, 1, NULL); }
static void net_unlock(void) { sceKernelSignalSema(g_netmtx, 1); }

/* fill the pending bulk-out request from the ring; caller holds the lock */
static void net_try_complete(void)
{
	if (!g_out_pending) return;
	int done = 0;
	while (g_out_got < g_out_size && g_fcnt > 0) {
		int fi = g_fhead;
		int n = g_fq[fi].left; if (n > g_out_size - g_out_got) n = g_out_size - g_out_got;
		for (int i = 0; i < n; i++) { ((unsigned char *)g_out_ptr)[g_out_got + i] = g_ring[g_rhead]; g_rhead = (g_rhead + 1) % NET_RING; }
		g_out_got += n; g_rlen -= n; g_fq[fi].left -= n;
		if (g_fq[fi].left == 0) {
			int sp = g_fq[fi].shortp;
			g_fhead = (g_fhead + 1) % NET_FRAMES; g_fcnt--;
			if (sp && g_out_got > 0) { done = 1; break; }   /* short packet ends the transfer */
		}
	}
	if (g_out_got >= g_out_size) done = 1;
	if (done) {
		g_out_pending = 0;
		g_bulkout_req.retcode = 0; g_bulkout_req.recvsize = g_out_got;
		sceKernelSetEventFlag(g_transevent, USB_TRANSEVENT_BULKOUT_DONE);
		sceKernelSetEventFlag(g_netsp, NETEV_SPACE);
	}
}

/* cut everything waiting (detach); caller holds the lock */
static void net_fail_all(void)
{
	g_rhead = g_rlen = g_fhead = g_fcnt = 0;
	if (g_out_pending) { g_out_pending = 0; g_bulkout_req.retcode = -3; g_bulkout_req.recvsize = 0; sceKernelSetEventFlag(g_transevent, USB_TRANSEVENT_BULKOUT_DONE); }
	if (g_in_pending) { g_in_pending = 0; g_bulkin_req.retcode = -3; g_bulkin_req.recvsize = 0; sceKernelSetEventFlag(g_transevent, USB_TRANSEVENT_BULKIN_DONE); }
	sceKernelSetEventFlag(g_netev, NETEV_TX);
	sceKernelSetEventFlag(g_netsp, NETEV_SPACE);
}

/* link_usb_down (power switch / suspend, LoadExec, module stop): the USB function driver is about to stop, and its
 * stop_func deletes the usb thread and the event flags every NET transfer completes through. Before, a live WiFi
 * session stayed attached under it: no thread read the PC's frames any more, NetRx waited for ring space forever, and
 * the link never sent another hello on any later connection (Slim 2026-12-12, POWER slide during a 20 MB push). So
 * the session is cut first (every waiting transfer fails, the hostfs users and xfer end, xfer closes its card files)
 * and attaches are refused until link_usb_up. Returns 1 when a WiFi session was attached. */
static volatile int g_net_held;
int link_net_hold(void)
{
	int was = 0;
	g_net_held = 1;
	if (g_netmtx < 0) return 0;   /* WiFi never used */
	net_lock();
	if (g_xport) {
		was = 1;
		g_net_up = 0; net_fail_all(); g_xport = 0;
		if (g_mainevent > 0) sceKernelSetEventFlag(g_mainevent, USB_EVENT_DETACH);
	}
	net_unlock();
	return was;
}
void link_net_release(void) { g_net_held = 0; }

/* usb_thread, cable attach while WiFi was the transport: drop NET without raising a detach */
static void net_drop_for_usb(void)
{
	net_lock(); net_fail_all(); g_xport = 0; net_unlock();
}

static int net_set_bulkout(void *data, int size)
{
	if (!g_net_up) return -1;
	net_lock();
	sceKernelClearEventFlag(g_transevent, ~USB_TRANSEVENT_BULKOUT_DONE);
	g_out_ptr = data; g_out_size = size; g_out_got = 0; g_out_pending = 1;
	net_try_complete();
	net_unlock();
	return 0;
}

static int net_set_bulkin(void *data, int size)
{
	if (!g_net_up) return -1;
	net_lock();
	sceKernelClearEventFlag(g_transevent, ~USB_TRANSEVENT_BULKIN_DONE);
	g_in_ptr = data; g_in_size = size; g_in_off = 0; g_in_pending = 1;
	sceKernelSetEventFlag(g_netev, NETEV_TX);
	net_unlock();
	return 0;
}

static int net_user_ok(const void *p, int len)
{
	unsigned a = (unsigned)p;
	return len >= 0 && a >= 0x08800000 && a + len <= 0x0C000000 && a + len >= a;
}

int pspurpLinkNetAttach(int on)
{
	int k1 = psplinkSetK1(0), r = 0;
	if (net_init() < 0) { psplinkSetK1(k1); return -2; }
	net_lock();
	if (on) {
		if (g_net_held) r = -4;                         /* USB function driver stopped for a sleep / LoadExec */
		else if (g_connected && !g_xport) r = -1;       /* the cable link is up: it wins */
		else if (g_mainevent < 0 || !g_mainevent) r = -3; /* USB function driver never started (link.ini usb=0) */
		else { g_net_seen = sceKernelGetSystemTimeLow(); g_net_txout = 0; net_fail_all(); g_xport = 1; g_net_up = 1; sceKernelClearEventFlag(g_netev, 0); sceKernelSetEventFlag(g_mainevent, USB_EVENT_ATTACH); }
	} else if (g_xport) {
		g_net_up = 0; net_fail_all(); g_xport = 0;
		sceKernelSetEventFlag(g_mainevent, USB_EVENT_DETACH);
	}
	net_unlock();
	/* kernel memory per WiFi up/down (2026-12-11: card writes refused 80020190 at < 64 KB, see cardio.c) */
	logc_("net: %s %d; kernel free %u KB (max block %u KB), user %u KB, ring in partition %d", on ? "attach" : "detach", r,
	      cardio_kernel_free_kb(), (unsigned)sceKernelPartitionMaxFreeMemSize(1) / 1024, cardio_user_free_kb(), g_ring_part);
	if (on && !r && cardio_kernel_free_kb() < 64 + 16)
		logc_("net: kernel memory low (%u KB): card writes are refused under 64 KB (80020190); a bigger kernel plugin?", cardio_kernel_free_kb());
	psplinkSetK1(k1);
	return r;
}

int pspurpLinkNetRx(int ep, const void *buf, int len)
{
	int k1 = psplinkSetK1(0), r = len;
	if (!net_user_ok(buf, len)) { psplinkSetK1(k1); return -2; }
	if (!g_net_up) { psplinkSetK1(k1); return -1; }
	if (ep == 3) {
		static unsigned char ab[512] __attribute__((aligned(64)));
		if (len > (int)sizeof ab) len = sizeof ab;
		memcpy(ab, buf, len);
		fill_async(ab, len);
	} else if (ep == 2) {
		int off = 0;
		unsigned full_t = 0;   /* ms the ring has been full */
		do {   /* a zero-length frame still counts (ZLP ends a transfer) */
			net_lock();
			while (g_net_up && (g_rlen >= NET_RING || g_fcnt >= NET_FRAMES)) {
				sceKernelClearEventFlag(g_netsp, ~NETEV_SPACE);
				net_unlock();
				/* nobody has taken a byte for 60 s (a card write waits up to 30 s for the card lock): the reader is
				 * gone; refuse the frame so pspurp_wnet ends the session and detaches, instead of hanging here */
				if (!full_t) full_t = now_ms() | 1;
				else if (now_ms() - full_t > 60000) { logc_("net: ring full for 60 s, nobody reads: frame refused, session ends"); r = -1; break; }
				SceUInt t = 200000; u32 res;
				sceKernelWaitEventFlag(g_netsp, NETEV_SPACE, PSP_EVENT_WAITOR, &res, &t);
				net_lock();
			}
			if (r < 0) break;
			full_t = 0;
			if (!g_net_up) { net_unlock(); r = -1; break; }
			int room = NET_RING - g_rlen, n = len - off; if (n > room) n = room;
			int tail = (g_rhead + g_rlen) % NET_RING;
			for (int i = 0; i < n; i++) g_ring[(tail + i) % NET_RING] = ((const unsigned char *)buf)[off + i];
			int fi = (g_fhead + g_fcnt) % NET_FRAMES;
			off += n; g_rlen += n;
			/* a frame split by a full ring: only its last part carries the short-packet mark */
			g_fq[fi].left = n; g_fq[fi].shortp = (off >= len) && ((len % 512) != 0 || len == 0); g_fcnt++;
			net_try_complete();
			net_unlock();
		} while (off < len);
	} else r = -2;
	psplinkSetK1(k1);
	return r;
}

int pspurpLinkNetTx(void *buf, int max, int timeout_us)
{
	int k1 = psplinkSetK1(0), r = 0;
	if (!net_user_ok(buf, max) || max < 512) { psplinkSetK1(k1); return -2; }
	max &= ~511;
	g_net_seen = sceKernelGetSystemTimeLow(); g_net_txout = 0;
	SceUInt t = timeout_us; u32 res;
	if (!g_in_pending && g_net_up) sceKernelWaitEventFlag(g_netev, NETEV_TX, PSP_EVENT_WAITOR | PSP_EVENT_WAITCLEAR, &res, timeout_us > 0 ? &t : NULL);
	net_lock();
	if (!g_net_up) r = -1;
	else if (g_in_pending) {
		int n = g_in_size - g_in_off; if (n > max) n = max;
		memcpy(buf, g_in_ptr + g_in_off, n);
		g_in_off += n; r = n;
		if (g_in_off >= g_in_size) {
			g_in_pending = 0; g_bulkin_req.retcode = 0; g_bulkin_req.recvsize = g_in_size;
			sceKernelSetEventFlag(g_transevent, USB_TRANSEVENT_BULKIN_DONE);
		}
	}
	g_net_seen = sceKernelGetSystemTimeLow(); g_net_txout = r > 0;
	net_unlock();
	psplinkSetK1(k1);
	return r;
}
