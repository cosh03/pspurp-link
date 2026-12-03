TARGET = xferkill
OBJS = main.o
USE_KERNEL_LIBS = 1
CFLAGS = -Os -G0 -Wall
LDFLAGS = -nostartfiles -nodefaultlibs
LIBS = -lpspkernel
BUILD_PRX = 1
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
