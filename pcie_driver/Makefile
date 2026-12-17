# Build the out-of-tree module on the *target* board (needs that board's
# kernel headers at /lib/modules/$(uname -r)/build). Do not build this from
# the host/build-server CMake flow.
#
#   make -C pcie_driver
#   sudo insmod pcie_driver/pcie_drv.ko

obj-m := pcie_drv.o
pcie_drv-objs := pcie_core.o pcie_fs.o pcie_gpu_fb.o
ccflags-y := -I$(src)/../include -Wall

KDIR ?= /lib/modules/$(shell uname -r)/build
PWD := $(shell pwd)

.PHONY: all clean

all:
	$(MAKE) -C $(KDIR) M=$(PWD) modules

clean:
	$(MAKE) -C $(KDIR) M=$(PWD) clean
