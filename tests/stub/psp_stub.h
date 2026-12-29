/* host-test stand-ins for the PSP SDK headers pspurp_wnet uses (tests/host_wnet_sleep.c implements the calls) */
#ifndef PSP_STUB_H
#define PSP_STUB_H
#include <stdint.h>
typedef int SceUID; typedef unsigned SceUInt; typedef unsigned SceSize; typedef uint32_t u32; typedef uint64_t u64; typedef int SceMode;
typedef struct { unsigned short year, month, day, hour, minute, second; unsigned microsecond; } ScePspDateTime;
#define PSP_MODULE_INFO(...)
#define PSP_HEAP_SIZE_KB(n)
#define PSP_THREAD_ATTR_USER 0x80000000
#define PSP_O_RDONLY 1
#define PSP_O_WRONLY 2
#define PSP_O_CREAT 0x200
#define PSP_O_APPEND 0x100
#define PSP_NET_MODULE_COMMON 1
#define PSP_NET_MODULE_INET 2
#define PSP_NET_APCTL_INFO_IP 8
#define PSP_POWER_CB_POWER_SWITCH 0x80000000
#define PSP_POWER_CB_HOLD_SWITCH 0x40000000
#define PSP_POWER_CB_STANDBY 0x00080000
#define PSP_POWER_CB_RESUME_COMPLETE 0x00040000
#define PSP_POWER_CB_RESUMING 0x00020000
#define PSP_POWER_CB_SUSPENDING 0x00010000
union SceNetApctlInfo { char ip[16]; char pad[128]; };
#define AF_INET 2
#define SOCK_STREAM 1
#define SOL_SOCKET 0xffff
#define SO_KEEPALIVE 0x0008
#define SO_RCVTIMEO 0x1006
#define IPPROTO_TCP 6
#define TCP_NODELAY 1
struct sockaddr { uint8_t sa_len, sa_family; char sa_data[14]; };
struct sockaddr_in { uint8_t sin_len, sin_family; uint16_t sin_port; struct { uint32_t s_addr; } sin_addr; char sin_zero[8]; };
static inline uint16_t htons(uint16_t v) { return (uint16_t)(v << 8 | v >> 8); }
typedef int (*SceKernelThreadEntry)(SceSize, void *);
typedef int (*SceKernelCallbackFunction)(int, int, void *);
SceUID sceKernelCreateThread(const char *, SceKernelThreadEntry, int, int, SceUInt, void *);
int sceKernelStartThread(SceUID, SceSize, void *);
int sceKernelWaitThreadEnd(SceUID, SceUInt *);
int sceKernelDeleteThread(SceUID);
int sceKernelTerminateDeleteThread(SceUID);
int sceKernelExitDeleteThread(int);
int sceKernelDelayThread(SceUInt);
int sceKernelSleepThreadCB(void);
SceUID sceKernelCreateCallback(const char *, SceKernelCallbackFunction, void *);
int sceKernelDeleteCallback(SceUID);
unsigned sceKernelGetSystemTimeLow(void);
u64 sceKernelGetSystemTimeWide(void);
int sceKernelTotalFreeMemSize(void);
int sceKernelMaxFreeMemSize(void);
SceUID sceIoOpen(const char *, int, SceMode);
int sceIoRead(SceUID, void *, SceSize);
int sceIoWrite(SceUID, const void *, SceSize);
int sceIoClose(SceUID);
int sceRtcGetCurrentClockLocalTime(ScePspDateTime *);
int sceRtcGetCurrentTick(u64 *);
int sceUtilityLoadNetModule(int);
int sceUtilityUnloadNetModule(int);
int sceWlanGetSwitchState(void);
int sceNetInit(int, int, int, int, int);
int sceNetTerm(void);
int sceNetInetInit(void);
int sceNetInetTerm(void);
int sceNetInetSocket(int, int, int);
int sceNetInetConnect(int, const struct sockaddr *, int);
int sceNetInetSetsockopt(int, int, int, const void *, int);
int sceNetInetSend(int, const void *, int, int);
int sceNetInetRecv(int, void *, int, int);
int sceNetInetShutdown(int, int);
int sceNetInetClose(int);
int sceNetInetGetErrno(void);
int sceNetApctlInit(int, int);
int sceNetApctlTerm(void);
int sceNetApctlConnect(int);
int sceNetApctlDisconnect(void);
int sceNetApctlGetState(int *);
int sceNetApctlGetInfo(int, union SceNetApctlInfo *);
int scePowerRegisterCallback(int, SceUID);
int scePowerUnregisterCallback(int);
int scePowerRequestSuspend(void);
#endif
