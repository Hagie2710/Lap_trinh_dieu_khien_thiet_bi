obj-m := sbpipe.o

KDIR ?= $(HOME)/linux-5.15.163
KERNEL_ARGS ?=

.PHONY: all clean

all:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $(KERNEL_ARGS) modules

clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" $(KERNEL_ARGS) clean
