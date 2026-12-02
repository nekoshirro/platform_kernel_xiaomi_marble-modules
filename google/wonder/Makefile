# SPDX-License-Identifier: GPL-2.0
KERNEL_SRC ?= /lib/modules/$(shell uname -r)/build
M ?= $(shell pwd)

all: modules

%:
	$(MAKE) -C $(KERNEL_SRC) M=$(M) $@
