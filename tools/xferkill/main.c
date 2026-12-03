/* xferkill.prx: terminate the xfer threads of an already loaded pspurp-link (builds f3ec14e..a279429 spin at
 * USB stop and freeze LoadExec/suspend). `ld host0:/xferkill.prx` from the link shell. Kernel module, BSD. */
#include <pspkernel.h>
#include <pspthreadman_kernel.h>
#include <string.h>
PSP_MODULE_INFO("PURPXferKill", 0x1000, 1, 0);
int module_start(SceSize a, void *p) {
	(void)a; (void)p;
	SceUID ids[128]; int n = 0, k = 0;
	sceKernelGetThreadmanIdList(SCE_KERNEL_TMID_Thread, ids, 128, &n);
	for (int i = 0; i < n && i < 128; i++) {
		SceKernelThreadInfo ti; memset(&ti, 0, sizeof ti); ti.size = sizeof ti;
		if (sceKernelReferThreadStatus(ids[i], &ti) >= 0 && (!strcmp(ti.name, "PURPXfer") || !strcmp(ti.name, "PURPXferWrite")))
			if (sceKernelTerminateDeleteThread(ids[i]) >= 0) k++;
	}
	Kprintf("xferkill: %d threads\n", k);
	return 1;   /* no resident: unload right away */
}
