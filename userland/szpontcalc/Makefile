APP := szpontcalc
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

# A standalone first build needs the root graph for libc, CRT, C++ headers
# and the UI ports. Finish that graph before starting any app compilation.
calc_sdk := $(SYSROOT_STAMP) $(CRT0_O) $(CRTI_O) $(CRTN_O) $(LIBC_SO) $(LIBM_SO) \
            $(LIBSTDCXX_SO) $(ROOTFS_DIR)/usr/lib/libszpontui.so
ifneq ($(filter-out $(wildcard $(calc_sdk)),$(calc_sdk)),)
include $(ROOT_DIR)/userland/lib/headers.mk
.PHONY: all clean
all:
	+$(MAKE) -C $(ROOT_DIR) $(SESSION_HEADERS)
	+PYTHONDONTWRITEBYTECODE=1 $(MAKE) -C $(ROOT_DIR) $(calc_sdk)
	+$(MAKE) -f ../application.mk APP=$(APP) all
clean:
	+$(MAKE) -f ../application.mk APP=$(APP) clean
else
include ../application.mk
endif
