# SPDX-License-Identifier: GPL-2.0-or-later
ifneq ($(KERNELRELEASE),)

obj-m := di5655.o
di5655-y := di5655_main.o di5655_at.o

else

KDIR ?= /lib/modules/$(shell uname -r)/build

.PHONY: all clean
all:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules
clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

endif
