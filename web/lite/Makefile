# SPDX-License-Identifier: GPL-2.0-or-later
# thd7x-lite, native: make -C web/lite
CC ?= gcc
CFLAGS ?= -O2 -g -Wall -Wno-unused-function
MACH = ../../qemu-machine/src
SRCS = main.c ../core/arm926.c $(wildcard ../shim/*.c) \
       $(MACH)/omapl138_aintc.c $(MACH)/omapl138_timer.c $(MACH)/omapl138_uart.c $(MACH)/omapl138_rtc.c \
       $(MACH)/omapl138_i2c.c $(MACH)/omapl138_spi.c $(MACH)/omapl138_edma.c $(MACH)/omapl138_mmcsd.c \
       $(MACH)/omapl138_usb.c $(MACH)/thd74_ic730.c $(MACH)/thd74_submpu.c $(MACH)/thd74.c \
       $(MACH)/thd74_dsp.c $(MACH)/c6x_dsp.c $(MACH)/c674x.c
thd7x-lite: $(SRCS) $(wildcard ../shim/*.h ../shim/include/*/*.h ../core/*.h $(MACH)/*.h $(MACH)/*.inc)
	$(CC) $(CFLAGS) -std=gnu11 -DTHD7X_LITE -I../shim/include -I$(MACH) -o $@ $(SRCS) -lm
clean:
	rm -f thd7x-lite
