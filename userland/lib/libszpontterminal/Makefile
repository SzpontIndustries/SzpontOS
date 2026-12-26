ROOT_DIR ?= $(abspath ../../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/userland/lib/frameworks.mk

.PHONY: all headers clean
all: $(TERMINAL_LIBS) $(UI_LIBS)
headers: $(TERMINAL_HEADERS) $(UI_HEADERS) $(SESSION_HEADERS)
clean:
	@rm -rf $(TERMINAL_OBJ_DIR) $(TERMINAL_LIBS)
