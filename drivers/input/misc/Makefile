# SPDX-License-Identifier: GPL-2.0
all: modules
modules modules_install clean:
	$(MAKE) -C $(KERNEL_SRC) M=$(M) $(KBUILD_OPTIONS) $@
