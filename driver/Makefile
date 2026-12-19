# Out-of-tree build of smi_stream_dev.ko with plain Kbuild.
#
#   make                                  # headers of the running kernel
#   make KDIR=/usr/src/linux-headers-6.18.65+rpt-rpi-v8
#   make clean
#
# The CMake build (CMakeLists.txt, used by install.sh) builds in its own
# directory and is unaffected by this file.

KDIR ?= /lib/modules/$(shell uname -r)/build

all: modules

modules:
	$(MAKE) -C $(KDIR) M=$(CURDIR) modules

clean:
	$(MAKE) -C $(KDIR) M=$(CURDIR) clean

.PHONY: all modules clean
