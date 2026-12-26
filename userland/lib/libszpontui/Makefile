ROOT_DIR ?= $(abspath ../../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/userland/lib/headers.mk
include $(ROOT_DIR)/userland/lib/libszpontui/ui.mk

.PHONY: all clean headers
all: $(UI_LIBS)
headers: $(UI_HEADERS)
clean:
	@rm -rf $(UI_OBJ_DIR) $(UI_LIBS)
