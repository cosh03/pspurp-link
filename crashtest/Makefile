TARGET = crashtest
OBJS = main.o
CFLAGS = -O1 -G0 -Wall -g
LDFLAGS = -nostartfiles
LIBS = -lpspkernel
BUILD_PRX = 1
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
