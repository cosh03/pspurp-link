/* crashtest.prx: a user PRX for pspurp-link checks. Writes to stdout/stderr (F3), then with argv[1] == "crash"
 * stores to address 0 from a nested call (F4: EPC in crash_here, ra in run); with "exitgame" calls sceKernelExitGame. No libc. BSD. */
#include <pspkernel.h>
#include <string.h>
PSP_MODULE_INFO("PURPCrashTest", 0, 1, 0);
static void out(int fd, const char *s) { sceIoWrite(fd, s, strlen(s)); }
__attribute__((noinline)) void crash_here(volatile int *p, int v) { *p = v; }
static char args[256]; static int argn;
__attribute__((noinline)) static int run(SceSize a, void *p) {
	(void)a; (void)p;
	out(1, "crashtest: hello from a PRX on stdout\n");
	const char *s = args, *arg1 = "";
	for (int i = 0; s < args + argn; i++, s += strlen(s) + 1) {
		out(1, "crashtest: arg: "); out(1, s); out(1, "\n");
		if (i == 1) arg1 = s;
	}
	out(2, "crashtest: a line on stderr\n");
	if (!strcmp(arg1, "crash")) {
		out(1, "crashtest: storing to address 0 now\n");
		sceKernelDelayThread(300000);
		crash_here((volatile int *)0, 0x1234);
	}
	if (!strcmp(arg1, "exitgame")) {   /* a quit that bypasses the launcher's exit code (like the HOME dialog's Quit) */
		out(1, "crashtest: sceKernelExitGame now (-> XMB from the launcher)\n");
		sceKernelDelayThread(300000);
		sceKernelExitGame();
	}
	out(1, "crashtest: done, thread exits (link stays)\n");
	return 0;
}
int module_start(SceSize a, void *p) {
	argn = a < sizeof args ? (int)a : 0;
	if (argn) memcpy(args, p, argn);
	SceUID t = sceKernelCreateThread("crashtest", run, 0x20, 0x4000, PSP_THREAD_ATTR_USER, NULL);
	if (t >= 0) sceKernelStartThread(t, 0, NULL);
	return 0;
}
