/* PSP clock: RTC (UTC) + the XMB's time zone offset / summer time (registry /CONFIG/DATE). BSD. */
#include <pspkernel.h>
#include <pspreg.h>
#include <string.h>
#include "link.h"
#include "pspurp_home.h"

int linkRtcGetCurrentTick(u64 *tick);
int linkRtcSetCurrentTick(u64 *tick);
#define UNIX_EPOCH_TICK 62135596800000000ULL   /* 0001-01-01 -> 1970-01-01 in microseconds */

static int reg_cat(REGHANDLE *h, REGHANDLE *hd, int mode) {
	struct RegParam rp;
	memset(&rp, 0, sizeof rp);
	rp.regtype = 1; strcpy(rp.name, "/system"); rp.namelen = strlen(rp.name); rp.unk2 = 1; rp.unk3 = 1;
	int r = sceRegOpenRegistry(&rp, mode, h);
	if (r < 0) return r;
	r = sceRegOpenCategory(*h, "/CONFIG/DATE", mode, hd);
	if (r < 0) { sceRegCloseRegistry(*h); return r; }
	return 0;
}

int link_clock_get(unsigned long long *unix_s, int *tz_min, int *dst) {
	u64 t = 0;
	int r = linkRtcGetCurrentTick(&t);
	if (r < 0) return r;
	*unix_s = t > UNIX_EPOCH_TICK ? (t - UNIX_EPOCH_TICK) / 1000000ULL : 0;
	REGHANDLE h, hd;
	r = reg_cat(&h, &hd, 1);   /* PSP_O_RDONLY */
	if (r < 0) return r;
	int v = 0;
	*tz_min = sceRegGetKeyValueByName(hd, "time_zone_offset", &v, 4) >= 0 ? v : 0;
	v = 0;
	*dst = sceRegGetKeyValueByName(hd, "summer_time", &v, 4) >= 0 ? v : 0;
	sceRegCloseCategory(hd);
	sceRegCloseRegistry(h);
	return 0;
}

/* launcher setting "Sync clock with PC": <home>/state.txt (pspurp_home.h) line clock_sync=0 turns automatic sets
 * off (a missing line = on) */
static int clock_sync_on(void) {
	char b[2048], p[PSPURP_HOME_MAX + 16];
	pspurp_home_get(link_root(), p, PSPURP_HOME_MAX);
	strcat(p, "/state.txt");
	SceUID fd = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (fd < 0) return 1;
	int n = sceIoRead(fd, b, sizeof b - 1);
	sceIoClose(fd);
	if (n <= 0) return 1;
	b[n] = 0;
	for (char *l = b; l && *l; ) {
		if (!strncmp(l, "clock_sync=", 11)) return l[11] != '0';
		l = strchr(l, '\n'); if (l) l++;
	}
	return 1;
}

/* unix_s 0 = keep the clock; tz_min CLOCK_KEEP = keep; dst < 0 = keep. Only while the launcher runs (never in a
 * game); with clock_sync=0 only a manual request (the PC's Fix button) goes through. */
int link_clock_set(unsigned long long unix_s, int tz_min, int dst, int manual) {
	if (!sceKernelFindModuleByName("PSPURPLauncher")) return (int)0x8F580002;   /* XE_BUSY: a game runs */
	if (!manual && !clock_sync_on()) return (int)0x8F58000A;                    /* XE_OFF */
	if (unix_s && (unix_s < 946684800ULL || unix_s > 4102444800ULL)) return (int)0x8F580009;   /* 2000..2100 */
	if (tz_min != CLOCK_KEEP && (tz_min < -720 || tz_min > 840 || tz_min % 15)) return (int)0x8F580009;
	if (dst > 1) return (int)0x8F580009;
	if (unix_s) {
		u64 t = UNIX_EPOCH_TICK + unix_s * 1000000ULL;
		int r = linkRtcSetCurrentTick(&t);
		if (r < 0) return r;
	}
	if (tz_min != CLOCK_KEEP || dst >= 0) {
		REGHANDLE h, hd;
		int r = reg_cat(&h, &hd, 2);   /* PSP_O_RDWR */
		if (r < 0) return r;
		if (tz_min != CLOCK_KEEP && r >= 0) r = sceRegSetKeyValue(hd, "time_zone_offset", &tz_min, 4);
		if (dst >= 0 && r >= 0) r = sceRegSetKeyValue(hd, "summer_time", &dst, 4);
		sceRegFlushCategory(hd);
		sceRegCloseCategory(hd);
		sceRegFlushRegistry(h);
		sceRegCloseRegistry(h);
		if (r < 0) return r;
	}
	logf_("clock: set unix %u tz %d dst %d (%s)", (unsigned)unix_s, tz_min, dst, manual ? "manual" : "auto");
	return 0;
}
