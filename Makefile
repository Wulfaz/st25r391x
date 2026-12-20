# SPDX-License-Identifier: GPL-2.0
KERNELRELEASE ?= $(shell uname -r)

obj-m += st25r391x.o
st25r391x-objs := st25r391x_main.o st25r391x_common.o st25r391x_dev.o st25r391x_i2c.o st25r391x_interrupts.o st25r391x_nfca.o st25r391x_nfcb.o st25r391x_nfcf.o st25r391x_st25tb.o
dtbo-y += st25r391x.dtbo

targets += $(dtbo-y)

# Gracefully supporting the new always-y without cutting off older target with kernel 4.x
ifeq ($(firstword $(subst ., ,$(KERNELRELEASE))),4)
	always := $(dtbo-y)
else
	always-y := $(dtbo-y)
endif

# Bookworm+: the firmware partition is /boot/firmware and /boot/config.txt is a
# symlink to it. sed -i on the symlink would replace it with a regular file that
# the firmware never reads, so edit the real file.
ifeq ($(wildcard /boot/firmware/config.txt),)
    BOOT_CONFIG := /boot/config.txt
else
    BOOT_CONFIG := /boot/firmware/config.txt
endif

CFLAGS_st25r391x.o += -std=gnu11 -Wno-vla
CFLAGS_st25r391x_i2c.o += -std=gnu11 -Wno-vla

all:
	$(MAKE) -C /lib/modules/$(KERNELRELEASE)/build M=$(PWD) modules

# Kernel 6.18 headers no longer build X.dtbo from X-overlay.dts: use dtc
# (kernel 6 and later).
ifeq ($(filter 4 5,$(firstword $(subst ., ,$(KERNELRELEASE)))),)
all: st25r391x.dtbo

st25r391x.dtbo: st25r391x-overlay.dts
	dtc -I dts -O dtb -o $@ $<
endif

clean:
	$(MAKE) -C /lib/modules/$(KERNELRELEASE)/build M=$(PWD) clean

install: st25r391x.ko st25r391x.dtbo
	install -o root -m 755 -d /lib/modules/$(KERNELRELEASE)/kernel/input/misc/
	install -o root -m 644 st25r391x.ko /lib/modules/$(KERNELRELEASE)/kernel/input/misc/
	depmod -a $(KERNELRELEASE)
	install -o root -m 644 st25r391x.dtbo /boot/overlays/
	sed $(BOOT_CONFIG) -i -e "s/^#dtparam=i2c_arm=on/dtparam=i2c_arm=on/"
	grep -q -E "^dtparam=i2c_arm=on" $(BOOT_CONFIG) || printf "dtparam=i2c_arm=on\n" >> $(BOOT_CONFIG)
	sed $(BOOT_CONFIG) -i -e "s/^#dtoverlay=st25r391x/dtoverlay=st25r391x/"
	grep -q -E "^dtoverlay=st25r391x" $(BOOT_CONFIG) || printf "dtoverlay=st25r391x\n" >> $(BOOT_CONFIG)

.PHONY: all clean install
