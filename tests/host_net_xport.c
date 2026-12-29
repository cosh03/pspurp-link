/* host test: link/net_xport.c (the kernel link's WiFi transport) with stubbed kernel calls, one thread.
 * Regression (Slim 2026-12-12, POWER slide during a 20 MB WiFi push): link_usb_down stopped the USB function driver
 * under a live WiFi session; NetRx then waited for ring space forever and no hello ever came again. Checks:
 * link_net_hold cuts the session (pending transfers fail, NetRx/NetTx < 0, DETACH raised), refuses attaches (-4)
 * until link_net_release, and a ring nobody reads refuses the frame after 60 s instead of hanging. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <stdarg.h>
#include <sys/mman.h>

typedef int SceUID; typedef unsigned SceUInt; typedef unsigned SceSize; typedef uint32_t u32;
#define PSP_EVENT_WAITOR 0
#define PSP_EVENT_WAITCLEAR 0x20
#define PSP_SMEM_Low 0
enum { USB_EVENT_ATTACH = 1, USB_EVENT_DETACH = 2, USB_EVENT_ASYNC = 4, USB_EVENT_CONNECT = 8 };
enum { USB_TRANSEVENT_BULKOUT_DONE = 1, USB_TRANSEVENT_BULKIN_DONE = 2 };
struct UsbdDeviceReq { int retcode, recvsize; };
static struct UsbdDeviceReq g_bulkin_req, g_bulkout_req;
static SceUID g_mainevent = -1, g_transevent = -1;
static int g_connected;

/* fake kernel: event flags = bit sets by id, a clock that only moves when someone waits */
static uint32_t flags[16];
static unsigned long long clk_us;
static long waits;
static unsigned char *user;   /* "user memory" mapped at 0x08800000 (net_user_ok checks the PSP range) */
int psplinkSetK1(int k1) { (void)k1; return 0; }
unsigned now_ms(void) { return (unsigned)(clk_us / 1000); }
unsigned sceKernelGetSystemTimeLow(void) { return (unsigned)clk_us; }
int sceKernelSetEventFlag(SceUID id, u32 b) { if (id <= 0 || id >= 16) return -1; flags[id] |= b; return 0; }
int sceKernelClearEventFlag(SceUID id, u32 b) { if (id <= 0 || id >= 16) return -1; flags[id] &= b; return 0; }
int sceKernelWaitEventFlag(SceUID id, u32 b, int mode, u32 *res, SceUInt *t)
{
	(void)res; if (++waits > 100000) { printf("FAIL: wait loop never ends (hang)\n"); exit(1); }
	if (id > 0 && id < 16 && (flags[id] & b)) { if (mode & PSP_EVENT_WAITCLEAR) flags[id] &= ~b; return 0; }
	clk_us += t ? *t : 1000000; return -1;
}
static int nid = 4;
SceUID sceKernelCreateEventFlag(const char *n, int a, int b, void *o) { (void)n; (void)a; (void)b; (void)o; return nid++; }
SceUID sceKernelCreateSema(const char *n, int a, int b, int c, void *o) { (void)n; (void)a; (void)b; (void)c; (void)o; return nid++; }
int sceKernelWaitSema(SceUID s, int n, SceUInt *t) { (void)s; (void)n; (void)t; return 0; }
int sceKernelSignalSema(SceUID s, int n) { (void)s; (void)n; return 0; }
SceUID sceKernelCreateThread(const char *n, int (*f)(SceSize, void *), int p, int s, int a, void *o) { (void)n; (void)f; (void)p; (void)s; (void)a; (void)o; return -1; }
int sceKernelStartThread(SceUID t, SceSize a, void *p) { (void)t; (void)a; (void)p; return 0; }
int sceKernelDelayThread(SceUInt us) { clk_us += us; return 0; }
void *sceKernelFindModuleByName(const char *n) { (void)n; return 0; }
SceSize sceKernelPartitionMaxFreeMemSize(int p) { (void)p; return 4 << 20; }
static unsigned char ringmem[48 * 1024];
SceUID sceKernelAllocPartitionMemory(int p, const char *n, int t, SceSize s, void *a) { (void)p; (void)n; (void)t; (void)s; (void)a; return 3; }
void *sceKernelGetBlockHeadAddr(SceUID b) { (void)b; return ringmem; }
static int async_n;
void fill_async(void *d, int len) { (void)d; (void)len; async_n++; }
static char lastlog[256];
void logf_(const char *f, ...) { va_list ap; va_start(ap, f); vsnprintf(lastlog, sizeof lastlog, f, ap); va_end(ap); }
void logc_(const char *f, ...) { va_list ap; va_start(ap, f); vsnprintf(lastlog, sizeof lastlog, f, ap); va_end(ap); }
unsigned cardio_kernel_free_kb(void) { return 200; }
unsigned cardio_user_free_kb(void) { return 3000; }

#include "../link/net_xport.c"

static int fails;
#define CHECK(c, ...) do { if (!(c)) { fails++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

int main(void)
{
	user = mmap((void *)0x08800000, 1 << 20, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
	if (user != (void *)0x08800000) { printf("SKIP: cannot map 0x08800000\n"); return 0; }
	g_mainevent = 1; g_transevent = 2;

	/* hold before WiFi was ever used: only the refusal */
	CHECK(link_net_hold() == 0, "hold without a session returns 0");
	CHECK(pspurpLinkNetAttach(1) == -4, "attach refused while held");
	link_net_release();

	/* a session with a pending bulk-out (hostfs waiting for the PC) and a pending bulk-in */
	flags[1] = 0;
	CHECK(pspurpLinkNetAttach(1) == 0, "attach");
	CHECK(g_xport == 1 && g_net_up == 1 && (flags[1] & USB_EVENT_ATTACH), "attach state");
	static unsigned char hbuf[512];
	CHECK(net_set_bulkout(hbuf, 512) == 0, "bulkout queued");
	CHECK(net_set_bulkin(hbuf, 100) == 0, "bulkin queued");
	memset(user, 0x5A, 600);
	CHECK(pspurpLinkNetRx(2, user, 100) == 100, "a short frame goes through");
	CHECK(!g_out_pending && g_bulkout_req.recvsize == 100, "short frame completes the bulk-out");
	CHECK(net_set_bulkout(hbuf, 512) == 0, "second bulkout queued");

	/* the power switch: link_usb_down -> link_net_hold */
	flags[1] = 0;
	CHECK(link_net_hold() == 1, "hold reports the cut session");
	CHECK(g_xport == 0 && g_net_up == 0, "session cut");
	CHECK(flags[1] & USB_EVENT_DETACH, "DETACH raised for the usb thread");
	CHECK(g_bulkout_req.retcode == -3 && g_bulkin_req.retcode == -3, "pending transfers failed (%d %d)", g_bulkout_req.retcode, g_bulkin_req.retcode);
	CHECK(pspurpLinkNetRx(2, user, 64) == -1, "NetRx refused after the cut");
	CHECK(pspurpLinkNetTx(user, 4096, 1000) == -1, "NetTx refused after the cut");
	CHECK(pspurpLinkNetAttach(1) == -4, "reconnect refused until USB is back");
	CHECK(pspurpLinkNetAttach(0) == 0 && g_xport == 0, "wnet's own detach is a no-op");

	/* link_usb_up -> release: the next connection attaches (and gets its hello from the usb thread) */
	link_net_release();
	flags[1] = 0;
	CHECK(pspurpLinkNetAttach(1) == 0 && (flags[1] & USB_EVENT_ATTACH), "attach after the wake");

	/* nobody reads (the old bug's state): the ring fills, the next frame is refused after 60 s, no hang */
	int r = 0, sent = 0;
	waits = 0;
	unsigned long long t0 = clk_us;
	while (sent < 200 && (r = pspurpLinkNetRx(2, user, 4096)) == 4096) sent++;
	CHECK(r == -1, "full ring: frame refused (%d after %d frames)", r, sent);
	CHECK(sent == NET_RING / 4096, "ring held %d frames", sent);
	CHECK(clk_us - t0 >= 60000000ULL && clk_us - t0 < 62000000ULL, "refused after ~60 s (%llu ms)", (clk_us - t0) / 1000);
	CHECK(strstr(lastlog, "ring full") != NULL, "logged: %s", lastlog);
	/* a reader taking bytes in time keeps it going: free space, the next frame fits */
	CHECK(net_set_bulkout(hbuf, 512) == 0 && g_rlen == NET_RING - 512, "reader took 512 bytes");
	CHECK(pspurpLinkNetRx(2, user, 512) == 512, "frame fits after a read");

	/* async frames still go to fill_async while attached, none after a hold */
	int a0 = async_n;
	CHECK(pspurpLinkNetRx(3, user, 16) == 16 && async_n == a0 + 1, "async frame");
	link_net_hold();
	CHECK(pspurpLinkNetRx(3, user, 16) == -1 && async_n == a0 + 1, "no async after the cut");

	printf(fails ? "host_net_xport: %d FAILED\n" : "host_net_xport: ok\n", fails);
	return fails != 0;
}
