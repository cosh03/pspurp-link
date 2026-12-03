TARGET = pspurp_link_boot
OBJS = main.o
CFLAGS = -O2 -G0 -Wall
PSP_LARGE_MEMORY = 1
BUILD_PRX = 1
EXTRA_TARGETS = EBOOT.PBP
PSP_EBOOT_TITLE = pspurp-link
EXTRA_CLEAN = PARAM.SFO EBOOT.PBP
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
release: all
	mksfoex -d MEMSIZE=1 'pspurp-link' PARAM.SFO
	pack-pbp EBOOT.PBP PARAM.SFO NULL NULL NULL NULL NULL pspurp_link_boot.prx NULL
