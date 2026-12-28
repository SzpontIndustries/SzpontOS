ROOT_DIR ?= $(abspath ../../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/userland/lib/frameworks.mk

.PHONY: all headers clean
# Only the root build owns libc, the sysroot stamp and third-party rules.
# Delegate the entire requested graph on a cold build so parallel workers
# cannot install framework headers while libc is populating the sysroot.
terminal_deps := $(SYSROOT_STAMP) $(LIBC_SO) $(LIBM_SO) $(UI_DEPS)
terminal_headers := $(TERMINAL_HEADERS) $(UI_HEADERS) $(SESSION_HEADERS)
ifneq ($(filter-out $(wildcard $(terminal_deps)),$(terminal_deps)),)
all:
	+$(MAKE) -C $(ROOT_DIR) $(TERMINAL_LIBS) $(UI_LIBS)
else
all: $(TERMINAL_LIBS) $(UI_LIBS)
endif
ifeq ($(wildcard $(SYSROOT_STAMP)),)
headers:
	+$(MAKE) -C $(ROOT_DIR) $(terminal_headers)
else
headers: $(terminal_headers)
endif
clean:
	@rm -rf $(TERMINAL_OBJ_DIR) $(TERMINAL_LIBS)
