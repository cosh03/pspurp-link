/* pspurp-link bootstrap EBOOT (ms0:/PSP/GAME/PSPURPLINK/EBOOT.PBP): loads pspurp_link.prx from its own folder
 * with argv[0] = this EBOOT (the link's `reset` comes back here) and unloads itself, leaving user memory empty
 * for `ld` of a player PRX. Same steps as PSPLink's bootstrap. BSD. */
#include <pspkernel.h>
#include <pspdebug.h>
#include <string.h>
PSP_MODULE_INFO("PURPLinkBoot", 0, 1, 0);
PSP_MAIN_THREAD_ATTR(0);
static int boot(SceSize args, void *argp) {
	char path[256];
	pspDebugScreenInit();
	pspDebugScreenPrintf("pspurp-link: waiting for the PC (usbhostfs_pc + pspsh)\n");
	strncpy(path, argp, sizeof path - 32);
	char *s = strrchr(path, '/');
	if (s) {
		strcpy(s + 1, "pspurp_link.prx");
		SceUID m = sceKernelLoadModule(path, 0, NULL);
		int r = m >= 0 ? sceKernelStartModule(m, args, argp, NULL, NULL) : m;
		if (r >= 0) sceKernelSelfStopUnloadModule(1, 0, NULL);
		pspDebugScreenPrintf("error %08X loading %s\n", r, path);
	}
	sceKernelDelayThread(3000000);
	sceKernelExitGame();
	return 0;
}
int module_start(SceSize args, void *argp) {
	SceUID t = sceKernelCreateThread("PURPLinkBoot", boot, 32, 0x10000, 0, 0);
	if (t >= 0) sceKernelStartThread(t, args, argp);
	return 0;
}
void _exit(int s) { (void)s; sceKernelExitGame(); for (;;) sceKernelSleepThread(); }
