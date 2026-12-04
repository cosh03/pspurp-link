/* pspurp-link transfer status, shared with the PSPURP launcher (copy: pspurp-launcher/src/xfer_status.h). BSD.
 * The launcher (or the HOME menu plugin) owns the struct and passes its address in the link's argv
 * ("status=0x<addr>"); the link's xfer engine fills it in while a batch runs and the owner draws it.
 * Writer: seq++ (odd) -> fields -> seq++ (even). Reader: copy while seq is even and unchanged across the copy. */
#ifndef PSPURP_XFER_STATUS_H
#define PSPURP_XFER_STATUS_H
#define XS_MAGIC 0x58535055u   /* "UPSX" */
enum { XS_IDLE = 0, XS_ACTIVE = 1, XS_DONE = 2, XS_ERROR = 3 };
struct xfer_status {
	unsigned magic;
	volatile unsigned seq;
	unsigned state;                   /* XS_* */
	unsigned batch;                   /* bumps with every batch (or session without one) */
	unsigned files, file_no;          /* files in the batch (0 = unknown: an old PC app), current file (1-based) */
	unsigned long long bytes, done;   /* batch total (0 = unknown) and bytes written so far */
	unsigned long long fsize, fdone;  /* current file */
	unsigned t_start, t_update;       /* sceKernelGetSystemTimeLow() / 1000 of the batch start, last change */
	int err;                          /* last error (state XS_ERROR) */
	char path[128];                   /* current file (ms0:/...) */
	char label[64];                   /* what the PC says it copies ("Game title"), "" = unknown */
};
#endif
