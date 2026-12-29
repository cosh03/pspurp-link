/* Why did the link end? One dated line per connection and per drop ("grep LINK devhost.log"), with the port and what
 * is known of the cause: the PSP says when it goes to sleep (pspurp-link's power line on the stdout channel), a USB
 * error code tells a bad connection from a device that left the bus, and host0:/pspurp-hello has the last battery
 * level. Everything here runs in the USB thread; times come in as arguments (test_sysfs.c). */
#ifndef DROPLOG_H
#define DROPLOG_H

#define DL_SETTLE 3.0   /* s after a drop: by then the PSP is back, gone, or on the bus as a USB drive */
#define DL_GONE 1.5     /* off the bus this soon after the error: it left, the errors were only its last moment */
#define DL_BLINK 1.3    /* back this soon (we look once a second): no PSP restarts that fast */

struct DropLog {
	char port[32];              /* "3-3"; "?" = not found; "" = WiFi */
	unsigned bus, dev;
	int answered;               /* the PSP sent something in this session */
	int silent;                 /* sessions in a row in which it did not */
	double up_t, drop_t, gone_t, lost_t;   /* lost_t: end of the last answered session, 0 = none yet */
	int pending, err;
	unsigned slept;             /* power flags of the sleep notice, 0 = none came */
	time_t drop_wall;
	char last[96];              /* last hello before the drop */
};
static struct DropLog g_dl;

static void dl_line(time_t t, const char *text)
{
	char ts[32];
	struct tm tm;
	localtime_r(&t, &tm);
	strftime(ts, sizeof ts, "%Y-%m-%d %H:%M:%S", &tm);
	printf("%s LINK %s\n", ts, text);
	fflush(stdout);
}

/* the port a device sits on: its folder name under root */
static int dl_port(const char *root, unsigned bus, unsigned dev, char *out, size_t n)
{
	DIR *d = opendir(root);
	struct dirent *e;
	int found = 0;
	out[0] = 0;
	if(!d) return 0;
	while(!found && (e = readdir(d)) != NULL)
	{
		char dir[PATH_MAX];
		unsigned b, v;
		if(e->d_name[0] == '.' || strchr(e->d_name, ':')) continue;
		snprintf(dir, sizeof dir, "%s/%s", root, e->d_name);
		if(sysfs_dec(dir, "busnum", &b) || b != bus || sysfs_dec(dir, "devnum", &v) || v != dev) continue;
		snprintf(out, n, "%.*s", (int) n - 1, e->d_name);
		found = 1;
	}
	closedir(d);
	return found;
}

/* this PSP came back on its port as a USB drive (another PSP's drive on another port is not ours) */
static int dl_storage(const char *root, const char *port)
{
	char dir[PATH_MAX];
	unsigned vid, pid;
	if(!port[0] || port[0] == '?') return 0;
	snprintf(dir, sizeof dir, "%s/%s", root, port);
	if(sysfs_hex(dir, "idVendor", &vid) || vid != SONY_VID || sysfs_hex(dir, "idProduct", &pid)) return 0;
	for(const unsigned *p = storage_pids; *p; p++) if(*p == pid) return 1;
	return 0;
}

/* "launcher, battery 61 % (on power)" from <host0>/pspurp-hello; "" = no such file */
static void dl_hello(const char *dir, char *out, size_t n)
{
	char p[PATH_MAX + 16], b[128], run[24] = "?";
	int bat = -1, ac = 0;
	out[0] = 0;
	snprintf(p, sizeof p, "%s/pspurp-hello", dir);
	FILE *f = fopen(p, "r");
	if(!f) return;
	while(fgets(b, sizeof b, f))
	{
		sscanf(b, "running=%23s", run);
		sscanf(b, "battery=%d", &bat);
		sscanf(b, "ac=%d", &ac);
	}
	fclose(f);
	if(bat < 0) snprintf(out, n, "%s, battery unknown", run);
	else snprintf(out, n, "%s, battery %d %%%s%s", run, bat, ac ? " (on power)" : "", bat <= 5 && !ac ? ": nearly flat" : "");
}

/* the cause, once it can be told. back: the PSP is on the bus again, as `dev`; storage: as a USB drive */
static void dl_settle(struct DropLog *d, double now, int back, unsigned bus, unsigned dev, int storage)
{
	char why[200], t[400];
	int same = back && bus == d->bus && dev == d->dev;
	int left = !same && (d->err == LIBUSB_ERROR_NO_DEVICE || (d->gone_t && d->gone_t - d->drop_t <= DL_GONE) || (back && !d->gone_t && now - d->drop_t <= DL_SETTLE));
	if(!d->pending) return;
	d->pending = 0;
	if(d->slept) snprintf(why, sizeof why, "the PSP went to sleep or its POWER switch was moved (flags %08X)", d->slept);
	else if(storage) snprintf(why, sizeof why, "the PSP switched to USB drive mode");
	else if(!d->port[0]) snprintf(why, sizeof why, "connection ended (%d)", d->err);
	else if(left && back && now - d->drop_t <= DL_BLINK)
		snprintf(why, sizeof why, "off the bus for a moment only: loose contact (plug, cable or port)");
	else if(left) snprintf(why, sizeof why, "left the bus without a sleep notice: unplugged, no contact, power gone, or a restart (game start / exit)");
	else snprintf(why, sizeof why, "USB errors (%s) with the PSP still on the bus: bad contact, cable or port, or the PSP hangs",
	              d->err ? libusb_error_name(d->err) : "empty read");
	snprintf(t, sizeof t, "down %s%s after %.0f s: %s%s%s", d->port[0] ? "port " : "wifi", d->port, d->drop_t - d->up_t, why,
	         d->last[0] ? "; last hello: " : "", d->last);
	dl_line(d->drop_wall, t);
}

/* a device was opened */
static void dl_open(struct DropLog *d, double now, const char *root, unsigned bus, unsigned dev)
{
	dl_settle(d, now, 1, bus, dev, 0);
	d->port[0] = 0;
	if(root && !dl_port(root, bus, dev, d->port, sizeof d->port)) strcpy(d->port, "?");
	d->bus = bus; d->dev = dev;
	d->up_t = now;
	d->answered = 0;
	d->slept = 0;
}

/* the PSP sent something */
static void dl_rx(struct DropLog *d, double now, time_t wall)
{
	char t[160], b[64] = "";
	if(d->answered) return;
	d->answered = 1;
	d->silent = 0;
	if(d->lost_t) snprintf(b, sizeof b, ", back after %.1f s", d->up_t - d->lost_t);
	snprintf(t, sizeof t, "up %s%s%s", d->port[0] ? "port " : "wifi", d->port, b);
	(void) now;
	dl_line(wall, t);
}

/* stdout channel: "[12.674] power: callback flags 80000000 (suspend side, events 2): stopping usb" */
static void dl_stdout(struct DropLog *d, const void *data, int len)
{
	static const char key[] = "power: callback flags ";
	char b[512];
	if(len <= 0) return;
	if(len > (int) sizeof b - 1) len = sizeof b - 1;
	memcpy(b, data, len);
	b[len] = 0;
	char *p = strstr(b, key);
	if(p && strstr(p, "(suspend side")) d->slept = (unsigned) strtoul(p + sizeof key - 1, NULL, 16);
}

/* the session ended with a libusb error (0 = empty read) */
static void dl_drop(struct DropLog *d, double now, time_t wall, int err, const char *host0)
{
	if(!d->answered)
	{
		if(d->silent++ == 0)   /* once: it is tried again every few seconds */
		{
			char t[160];
			snprintf(t, sizeof t, "no answer on %s%s (%s): bad contact, or the PSP is busy or hangs", d->port[0] ? "port " : "wifi", d->port,
			         err ? libusb_error_name(err) : "empty read");
			dl_line(wall, t);
		}
		return;
	}
	d->pending = 1;
	d->err = err;
	d->drop_t = d->lost_t = now;
	d->drop_wall = wall;
	d->gone_t = 0;
	dl_hello(host0, d->last, sizeof d->last);
}

/* no PSP to open right now. present: something of it is still on the bus */
static void dl_poll(struct DropLog *d, double now, int present, int storage)
{
	if(!d->pending) return;
	if(!present && !d->gone_t) d->gone_t = now;
	if(storage || d->slept || now - d->drop_t >= DL_SETTLE) dl_settle(d, now, 0, 0, 0, storage);
}
#endif
