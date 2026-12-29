	.set noreorder

#include "pspstub.s"

	STUB_START "PSPURPLinkNet",0x40090000,0x00030005
	STUB_FUNC  0xE947A98B,pspurpLinkNetAttach
	STUB_FUNC  0xCFBD2305,pspurpLinkNetRx
	STUB_FUNC  0x5045933E,pspurpLinkNetTx
	STUB_END
