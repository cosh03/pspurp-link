/* pspurp-link: a minimal PSPLink replacement for PSPURP developer mode. BSD (see LICENSE for the
 * PSPLink-derived files usb_hostfs.c, host_driver.c, usbhostfs.h, usbasync.h, kmode.S, exception_asm.S). */
#ifndef PSPURP_LINK_H
#define PSPURP_LINK_H
#include <pspkernel.h>
#include <stdarg.h>

#define LINK_VERSION "0.1"

/* Feature flags. Compile-time defaults (-DLINK_DEF_x=0/1), overridden at every load by <bootdir>/link.ini. */
struct link_cfg {
	int usb;        /* F1: USB function driver "USBHostFSDriver" (PID 0x1C9) + host0: (usbhostfs protocol) */
	int shell;      /* F2: pspsh command channel (async channel 0); needs usb */
	int tty;        /* F3: stdout/stderr -> PC (async channels 2/3); needs usb */
	int crash;      /* F4: default exception handler -> crash report */
	int powercb;    /* stop our USB at suspend, restart it 1.2 s after resume */
	/* PSPLink extras that pspurp-link does NOT do by default (bisect helpers: turn on one at a time) */
	int psplink_kprintf;   /* sceKernelRegisterDebugPutchar(NULL) + Kprintf enable bit in sysmem's debug flags */
	int psplink_excpatch;  /* patch ExceptionManagerForKernel 0x565C0B0E (RegisterDefaultExceptionHandler) export */
	int psplink_umd;       /* sceUmdActivate(1, "disc0:") */
};
extern struct link_cfg g_cfg;
extern char g_bootfile[128];   /* argv[0]: the EBOOT `reset` restarts (our bootstrap) */
/* the storage PSPURP runs from: the device of g_bootfile ("ms0:", or "ef0:" on a PSP Go's internal storage) */
const char *link_root(void);
/* a "ms0:" path from the PC (the app always names ms0:) onto that storage, in place (ef0: has the same length) */
void link_dev(char *path);
extern char g_bootdir[128];    /* its folder: link.ini, link.log */
extern char g_cwd[128];

/* main.c */
int  fmt(char *buf, int n, const char *f, ...);
int  vfmt(char *buf, int n, const char *f, va_list ap);
void logf_(const char *f, ...);         /* link.log (+ PC stdout when linked); buffered while suspended */
void log_flush(void);
void logc_(const char *f, ...);         /* link.log only, not to the PC */
/* one Memory Stick writer at a time inside the link (xfer writer, shell cp/rm/mv/...): ms = 0 waits forever;
 * returns 0 on a timeout (then write nothing) */
int  link_io_lock(unsigned ms);
void link_io_unlock(void);
unsigned now_ms(void);
/* cardio.c: the Memory Stick write guard (every card write call; shared PSPURP card lock of the menu plugin) */
void cardio_init(void);
int  cardio_lock(int ms);   /* ms < 0 forever, 0 try; recursive per thread */
void cardio_unlock(void);
int  cardio_shared(void);
unsigned cardio_user_free_kb(void);
unsigned cardio_kernel_free_kb(void);
extern volatile unsigned cardio_refused_mem, cardio_refused_busy;
int  link_usb_up(char *out, int n);     /* USB: bus start, hostfs start, activate PID 0x1C9 */
int  link_usb_down(char *out, int n);   /* USB: deactivate, hostfs stop, bus stop (a WiFi session is cut first) */
int  link_net_hold(void);               /* usb_hostfs.c (net_xport.c): cut WiFi, refuse attaches; 1 = one was attached */
void link_net_release(void);            /* attaches allowed again (link_usb_up) */
void link_loadexec(const char *eboot, int argc, char **argv);   /* stops our USB, LoadExecVSHMs2 */
void link_status(void (*out)(const char *line));

/* shell.c */
void shell_start(void);
void sh(const char *f, ...);
void sh_raw(const void *d, int n);

/* xfer.c: batch transfer engine over the usbhostfs tunnel (XFER.md) */
extern int g_xfer, g_xfer_chunk_kb, g_xfer_bufs, g_xfer_trace;   /* xfer_trace: 1 = a link.log line per xfer step, 2 = + flushed to the card at once (crash-safe) */
int  link_quiet(void);   /* main.c: suspended / just resumed: no USB or file writes */
void xfer_start(void);
void xfer_stop(void);   /* threads terminated, objects deleted: before LoadExec / module_stop */
void xfer_set_busy(const char *path);
void xfer_set_status(unsigned addr);   /* argv "status=0x<addr>": the launcher's struct xfer_status */
void xfer_status(void (*out)(const char *line));
int  pspurpLinkSetBusyPath(const char *path);

/* clock.c: RTC (UTC) + XMB time zone (registry /CONFIG/DATE time_zone_offset, summer_time) */
#define CLOCK_KEEP (-100000)
int link_clock_get(unsigned long long *unix_s, int *tz_min, int *dst);
int link_clock_set(unsigned long long unix_s, int tz_min, int dst, int manual);

/* remote.c: remote input (sceCtrl emulation slot 0) + remote sleep */
int  remote_cmd(int argc, char **argv, void (*say)(const char *));
int  remote_suspend(int secs, void (*say)(const char *));
void remote_abort(void);         /* stop the queue, release everything (safe in the power callback) */
void remote_release_all(void);
void remote_stop(void);          /* module_stop: release, input thread gone */

/* exc.c */
void exc_init(void);
void exc_print(void (*out)(const char *line));
int  exc_count(void);
void exc_release(void);

/* usb_hostfs.c (PSPLink usbhostfs fork) */
int link_usb_register(void);
int link_usb_unregister(void);
int usb_connected(void);
int link_via_net(void);   /* 1: the PC talks over WiFi (pspurp_wnet), 0: USB */
int usbAsyncWrite(unsigned int chan, const void *data, int len);
int psplinkSetK1(int k1);
#endif
