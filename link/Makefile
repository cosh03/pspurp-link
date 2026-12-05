# pspurp_link.prx (kernel module). Flag defaults: make LINK_FLAGS="-DLINK_DEF_POWERCB=0" (link.ini overrides at load)
TARGET = pspurp_link
OBJS = main.o shell.o remote.o xfer.o clock.o rtc_stub.o exc.o usb_hostfs.o host_driver.o kmode.o exception_asm.o exports.o cardio.o
USE_KERNEL_LIBS = 1
INCDIR =
CFLAGS = -Os -G0 -mno-gpopt -Wall -fno-builtin-printf -ggdb $(LINK_FLAGS)
ASFLAGS = $(CFLAGS)
LDFLAGS = -nodefaultlibs -Wl,--wrap=sceIoOpen,--wrap=sceIoClose,--wrap=sceIoWrite,--wrap=sceIoRemove,--wrap=sceIoRename,--wrap=sceIoMkdir,--wrap=sceIoRmdir
LIBS = -lpspreg_driver -lpspdisplay_driver -lpspusb_driver -lpspusbbus_driver -lpspumd_driver -lpsppower_driver -lpspsysmem_kernel_660 -lpspsystemctrl_kernel -lgcc
PSPSDK = $(shell psp-config --pspsdk-path)
include $(PSPSDK)/lib/build_prx.mak
