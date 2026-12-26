# SzpontOS Userland Dynamic Libraries Makefile
ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk

include $(ROOT_DIR)/userland/lib/frameworks.mk
.PHONY: all libs frameworks

all: libs

frameworks: $(SDK_HEADERS) $(SDK_LIBS)

ifneq ($(PROFILE),cli)
include $(FRAMEWORK_DIR)/libszpontui/ui.mk
endif
libs: frameworks $(UI_LIBS)
