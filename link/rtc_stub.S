# sceRtc_driver (6.60/6.61 NIDs; uOFW kd/rtc exports). The SDK stub has no setter.
	.set noreorder
#include "pspimport.s"
	IMPORT_START "sceRtc_driver",0x00010000
	IMPORT_FUNC  "sceRtc_driver",0x3F7AD767,linkRtcGetCurrentTick
	IMPORT_FUNC  "sceRtc_driver",0x9763C138,linkRtcSetCurrentTick
