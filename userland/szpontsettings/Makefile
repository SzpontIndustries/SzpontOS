APP := szpontsettings
EXTRA_OBJECTS := SearchCriteria.o XdgApp.o Config.o
APP_LIBS := -lszpontterminal -lharfbuzz -lz -lX11
include ../application.mk

# Prefer local sources during the directory migration.
vpath szpontsettings.cpp ../szpontapps
CXXFLAGS_APPS += -iquote . -iquote ../szpontapps

vpath %.cpp $(ROOT_DIR)/userland/szpontdesktop/src
$(OBJECT_DIR)/SearchCriteria.o: CXXFLAGS_APPS += -isystem $(SYSROOT_DIR)/usr/include/harfbuzz
$(TARGET_BIN): $(ROOTFS_DIR)/usr/lib/libszpontterminal.so

# Load the picker catalog before Settings embeds PickerCollections.hpp in its namespace.
$(OBJECT_DIR)/szpontsettings.o: private CXXFLAGS_APPS += -include $(ROOT_DIR)/userland/lib/libszpontui/src/Widgets/FilePickerLocale.hpp
$(OBJECT_DIR)/szpontsettings.o: | $(SESSION_HEADERS) $(TERMINAL_HEADERS)
