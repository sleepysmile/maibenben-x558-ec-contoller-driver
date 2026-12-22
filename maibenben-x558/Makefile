obj-m += maibenben_x558.o

KDIR ?= /lib/modules/$(shell uname -r)/build
INSTALL_MOD_DIR ?=

.PHONY: all clean install

all:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" modules

clean:
	$(MAKE) -C "$(KDIR)" M="$(CURDIR)" clean

install: all
	@test "$$(id -u)" -eq 0 || { printf '%s\n' "run: sudo make install"; exit 1; }
	@release=$$(cat "$(KDIR)/include/config/kernel.release") && test -n "$$release" && \
		dest="$(INSTALL_MOD_DIR)" && \
		install -D -m 0644 maibenben_x558.ko \
			"$${dest:-/lib/modules/$$release/updates/maibenben-x558}/maibenben_x558.ko" && \
		depmod -a "$$release"
