/* PSPURP's install folder ("home"). MIT.
 * Canonical copy: pspurp-launcher/src/pspurp_home.h. Copies: pspurp-menu/src, pspurp-link/link. Keep them identical.
 *
 * The launcher may live in an XMB category folder (Game Categories Lite / ARK: PSP/GAME/CAT_<name>/), e.g.
 * ms0:/PSP/GAME/CAT_Ports/PSPURP, instead of the default ms0:/PSP/GAME/PSPURP. Contract:
 *   <dev>:/PSP/PSPURP/home.txt   one line: the launcher's folder, no trailing slash, newline-terminated, e.g.
 *                                "ms0:/PSP/GAME/CAT_Ports/PSPURP\n". dev = the launcher's own device (ms0 / ef0).
 * The launcher writes it at every start when the content differs; the PC app rewrites it after it moves the folder.
 * Readers (HOME menu plugin, pspurp-link, pspurp_remote's developer flag, the launcher's own self-restart) use it;
 * missing / unparsable / not under <dev>:/PSP/GAME/ = the default <dev>:/PSP/GAME/PSPURP (old launchers never
 * write it). No libc (the menu plugin is a kernel module). */
#ifndef PSPURP_HOME_H
#define PSPURP_HOME_H
#include <pspiofilemgr.h>

#define PSPURP_HOME_MAX 160   /* folder path, without "/EBOOT.PBP" */

static inline int pspurp_home_lc(int c) { return c >= 'A' && c <= 'Z' ? c + 32 : c; }

/* "<dev>:" from any path or device name ("ms0:/PSP/...", "ef0:", "ms0"); anything else = "ms0:" */
static inline void pspurp_home_dev(const char *from, char out[8]) {
	int n = 0;
	while (from && from[n] && from[n] != ':' && from[n] != '/' && n < 6) n++;
	if (!from || !n || (from[n] && from[n] != ':')) { out[0] = 'm'; out[1] = 's'; out[2] = '0'; out[3] = ':'; out[4] = 0; return; }
	for (int i = 0; i < n; i++) out[i] = (char)pspurp_home_lc(from[i]);
	out[n] = ':';
	out[n + 1] = 0;
}

/* 1 when s (len n) is a valid home for dev ("ms0:"): starts with <dev>/PSP/GAME/ (any case), a name after it,
 * no "..", "//", "\\" or control characters */
static inline int pspurp_home_valid(const char *dev, const char *s, int n) {
	static const char mid[] = "/psp/game/";
	int dl = 0;
	while (dev[dl]) dl++;
	if (n <= dl + 10 || n >= PSPURP_HOME_MAX) return 0;
	for (int i = 0; i < dl; i++) if (pspurp_home_lc(s[i]) != dev[i]) return 0;
	for (int i = 0; i < 10; i++) if (pspurp_home_lc(s[dl + i]) != mid[i]) return 0;
	for (int i = dl; i < n; i++) {
		unsigned char c = (unsigned char)s[i];
		if (c < 0x20 || c == '\\' || c == ':') return 0;
		if (c == '/' && (s[i + 1] == '/' || (s[i + 1] == '.' && s[i + 2] == '.'))) return 0;
	}
	return 1;
}

/* the home folder for the device of `from` into out (n >= PSPURP_HOME_MAX). 1 = from home.txt, 0 = the default. */
static inline int pspurp_home_get(const char *from, char *out, int n) {
	char dev[8], p[40], t[PSPURP_HOME_MAX + 8];
	pspurp_home_dev(from, dev);
	int k = 0;
	for (const char *s = dev; *s; s++) p[k++] = *s;
	for (const char *s = "/PSP/PSPURP/home.txt"; *s; s++) p[k++] = *s;
	p[k] = 0;
	int len = -1;
	SceUID fd = sceIoOpen(p, PSP_O_RDONLY, 0);
	if (fd >= 0) {
		len = sceIoRead(fd, t, sizeof t - 1);
		sceIoClose(fd);
	}
	if (len > 0) {
		t[len] = 0;
		int e = 0;
		while (e < len && t[e] != '\r' && t[e] != '\n') e++;
		while (e > 0 && (t[e - 1] == ' ' || t[e - 1] == '\t' || t[e - 1] == '/')) e--;
		/* a full buffer without a line end = a line too long: not ours */
		if ((e < len || len < (int)sizeof t - 1) && pspurp_home_valid(dev, t, e) && e < n) {
			for (int i = 0; i < e; i++) out[i] = t[i];
			out[e] = 0;
			return 1;
		}
	}
	k = 0;
	for (const char *s = dev; *s && k < n - 1; s++) out[k++] = *s;
	for (const char *s = "/PSP/GAME/PSPURP"; *s && k < n - 1; s++) out[k++] = *s;
	out[k] = 0;
	return 0;
}

#endif
