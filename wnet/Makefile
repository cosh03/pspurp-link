# pspurp_wnet.prx (user module, WIFI.md). Imports the kernel link's PSPURPLinkNet syscalls (link_net.S).
TARGET = pspurp_wnet
OBJS = main.o link_net.o exports.o   # exports.exp -> syslib module_start/module_stop
BUILD_PRX = 1
PSP_FW_VERSION = 660
CFLAGS = -Os -G0 -Wall
ASFLAGS = $(CFLAGS)
LIBS = -lpspnet_apctl -lpspnet_inet -lpspnet -lpsputility -lpsprtc -lpspwlan -lpsppower
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
