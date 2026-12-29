/* host test: the link device is found in sysfs (vendor/product files only), storage-mode PSPs are recognised so
 * nothing touches them (usbhostfs_pc must leave a PSP in USB storage alone: Street 2026-12-10 resets).
 * make test */
#define main usbhostfs_main
#include "main.c"
#undef main
#include <assert.h>

/* what droplog.h wrote to stdout since the last call */
static char said[4096];
static int real_out = -1;
static FILE *cap;
static void hear(void) { fflush(stdout); real_out = dup(1); cap = tmpfile(); dup2(fileno(cap), 1); }
static const char *heard(void)
{
	fflush(stdout); dup2(real_out, 1); close(real_out);
	rewind(cap); said[fread(said, 1, sizeof said - 1, cap)] = 0; fclose(cap);
	return said;
}
static struct DropLog D;
static void session(double t, unsigned dev, const char *root) { dl_open(&D, t, root, 3, dev); dl_rx(&D, t, 1000); }

static void put(const char *root, const char *dev, const char *name, const char *val)
{
	char p[PATH_MAX];
	snprintf(p, sizeof p, "%s/%s", root, dev);
	mkdir(p, 0755);
	snprintf(p, sizeof p, "%s/%s/%s", root, dev, name);
	FILE *f = fopen(p, "w");
	fputs(val, f);
	fclose(f);
}

int main(void)
{
	char root[] = "/tmp/usbsysfsXXXXXX";
	assert(mkdtemp(root));
	const unsigned link[] = { 0x1c9, 0 };
	unsigned bus = 0, dev = 0;
	assert(!sysfs_find_sony(root, link, &bus, &dev));
	assert(!sysfs_find_sony("/nonexistent-sysfs", link, &bus, &dev));
	/* another vendor with the same product id, an interface dir: ignored */
	put(root, "3-1", "idVendor", "0bda\n"); put(root, "3-1", "idProduct", "01c9\n");
	put(root, "3-3:1.0", "idVendor", "054c\n"); put(root, "3-3:1.0", "idProduct", "01c9\n");
	assert(!sysfs_find_sony(root, link, &bus, &dev));
	/* the PSP in storage mode: not the link, but storage */
	put(root, "3-3", "idVendor", "054c\n"); put(root, "3-3", "idProduct", "01c8\n");
	put(root, "3-3", "busnum", "3\n"); put(root, "3-3", "devnum", "32\n");
	assert(!sysfs_find_sony(root, link, &bus, &dev));
	assert(sysfs_find_sony(root, storage_pids, NULL, NULL));
	/* back on its link (new devnum) */
	put(root, "3-3", "idProduct", "01c9\n"); put(root, "3-3", "devnum", "33\n");
	assert(sysfs_find_sony(root, link, &bus, &dev) && bus == 3 && dev == 33);
	assert(!sysfs_find_sony(root, storage_pids, NULL, NULL));
	/* PSP Go storage */
	put(root, "1-2", "idVendor", "054c\n"); put(root, "1-2", "idProduct", "02d2\n");
	assert(sysfs_find_sony(root, storage_pids, NULL, NULL));

	/* why a link ended (droplog.h). 3-3 = bus 3 device 33 */
	char port[32];
	assert(dl_port(root, 3, 33, port, sizeof port) && !strcmp(port, "3-3"));
	assert(!dl_port(root, 3, 34, port, sizeof port) && !port[0]);
	hear(); session(10, 33, root); dl_rx(&D, 11, 1000);
	assert(strstr(heard(), "LINK up port 3-3\n") && !strstr(said, "back"));
	/* the PSP said it goes to sleep */
	const char *zz = "[12.674] power: callback flags 00010000 (suspend side, events 2): stopping usb (state 222)\n";
	hear(); dl_stdout(&D, zz, strlen(zz)); dl_drop(&D, 70, 1000, LIBUSB_ERROR_NO_DEVICE, root); dl_poll(&D, 70, 0, 0);
	assert(strstr(heard(), "after 60 s: the PSP went to sleep") && strstr(said, "00010000"));
	/* other power lines are no sleep; the notice does not outlive its session */
	const char *lo = "[1.0] power: callback flags 00000132 (event 4)\n";
	hear(); session(100, 33, root); dl_stdout(&D, lo, strlen(lo)); assert(!D.slept);
	assert(strstr(heard(), "back after 30.0 s"));
	/* gone and not back: decided after 3 s, dated at the drop, with the last hello */
	put(root, "h", "pspurp-hello", "running=launcher\nbattery=2\nac=0\n");
	char h[PATH_MAX]; snprintf(h, sizeof h, "%s/h", root);
	hear(); dl_drop(&D, 200, 1000, LIBUSB_ERROR_NO_DEVICE, h); dl_poll(&D, 200.1, 0, 0); dl_poll(&D, 201, 0, 0); assert(!*heard());
	hear(); dl_poll(&D, 203.2, 0, 0); dl_poll(&D, 209, 0, 0);
	assert(strstr(heard(), "left the bus without a sleep notice") && strstr(said, "launcher, battery 2 %: nearly flat"));
	assert(strchr(said, '\n') == said + strlen(said) - 1);   /* one line only */
	/* back within a second, as a new device: loose contact, also when the read failed with an I/O error first */
	put(root, "3-3", "devnum", "32\n");
	hear(); session(300, 32, root); dl_drop(&D, 310, 1000, LIBUSB_ERROR_IO, root);
	put(root, "3-3", "devnum", "33\n"); session(311, 33, root);
	assert(strstr(heard(), "loose contact") && strstr(said, "back after 1.0 s"));
	/* an I/O error and the same device still there: errors; also when it only leaves much later (Slim 12-29) */
	hear(); dl_drop(&D, 320, 1000, LIBUSB_ERROR_IO, root); session(320.4, 33, root);
	assert(strstr(heard(), "USB errors (LIBUSB_ERROR_IO)"));
	hear(); dl_drop(&D, 330, 1000, LIBUSB_ERROR_IO, root); dl_poll(&D, 331, 1, 0); dl_poll(&D, 333.1, 1, 0);
	assert(strstr(heard(), "USB errors (LIBUSB_ERROR_IO)"));
	/* an I/O error, then gone at once: it left */
	hear(); session(340, 33, root); dl_drop(&D, 350, 1000, LIBUSB_ERROR_IO, root); dl_poll(&D, 351, 0, 0); dl_poll(&D, 353, 0, 0);
	assert(strstr(heard(), "left the bus"));
	/* the PSP went over to USB drive mode */
	hear(); session(400, 33, root); dl_drop(&D, 410, 1000, LIBUSB_ERROR_NO_DEVICE, root); dl_poll(&D, 411, 0, 0); dl_poll(&D, 412, 0, 1);
	assert(strstr(heard(), "USB drive mode"));
	assert(!dl_storage(root, "3-3") && dl_storage(root, "1-2") && !dl_storage(root, "?") && !dl_storage(root, ""));
	/* a PSP that never answers: one line, not one per try; the time away counts from the last real session */
	hear();
	for(int i = 0; i < 50; i++) { dl_open(&D, 420 + i, root, 3, 33); dl_drop(&D, 420.5 + i, 1000, LIBUSB_ERROR_TIMEOUT, root); }
	assert(strstr(heard(), "no answer on port 3-3") && strchr(said, '\n') == said + strlen(said) - 1);
	hear(); session(510, 33, root); assert(strstr(heard(), "back after 100.0 s"));

	char cmd[PATH_MAX + 16];
	snprintf(cmd, sizeof cmd, "rm -rf %s", root);
	assert(system(cmd) == 0);

	/* reset storm guard (2026-12-11 Street): at most one USB reset per 10 s */
	double last = 0;
	assert(reset_allowed(100.0, &last) && last == 100.0);
	assert(!reset_allowed(100.3, &last) && !reset_allowed(109.9, &last) && last == 100.0);
	assert(reset_allowed(110.0, &last) && last == 110.0);
	/* reconnect backoff: the first short session reconnects at once, then 1 2 4 8 8 s; a long session clears it */
	int shorts = 0;
	assert(reconnect_backoff(0.2, &shorts) == 0);
	assert(reconnect_backoff(0.2, &shorts) == 1);
	assert(reconnect_backoff(1.9, &shorts) == 2);
	assert(reconnect_backoff(0.0, &shorts) == 4);
	assert(reconnect_backoff(0.1, &shorts) == 8);
	assert(reconnect_backoff(0.1, &shorts) == 8);
	assert(reconnect_backoff(30.0, &shorts) == 0 && shorts == 0);
	assert(reconnect_backoff(0.5, &shorts) == 0);

	/* side writers (tun_announce, async sockets) never touch a closed or replaced connection */
	g_wifiport = 1;                      /* WiFi transport with no socket: a write that gets through fails with IO */
	char b[4] = "abc";
	assert(usb_side_write(0, 0x3, b, 4, 10) == LIBUSB_ERROR_NO_DEVICE);   /* nothing connected */
	assert(usb_publish(WIFI_DEV) == NULL);
	uint32_t gen = g_usbgen;
	assert(usb_side_write(gen, 0x3, b, 4, 10) == LIBUSB_ERROR_IO);
	assert(usb_side_write(0, 0x3, b, 4, 10) == LIBUSB_ERROR_IO);
	assert(usb_publish(NULL) == WIFI_DEV && g_usbgen != gen);
	assert(usb_side_write(gen, 0x3, b, 4, 10) == LIBUSB_ERROR_NO_DEVICE);
	usb_publish(WIFI_DEV);               /* reconnected: a stale announce for the old connection stays silent */
	assert(usb_side_write(gen, 0x3, b, 4, 10) == LIBUSB_ERROR_NO_DEVICE);
	assert(usb_side_write(g_usbgen, 0x3, b, 4, 10) == LIBUSB_ERROR_IO);
	usb_publish(NULL);
	g_wifiport = 0;
	printf("test_sysfs: ok\n");
	return 0;
}
