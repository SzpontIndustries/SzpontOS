UI_DIR := $(FRAMEWORK_DIR)/libszpontui
UI_OBJ_DIR := $(BUILD_DIR)/userland/lib/libszpontui/src
UI_OBJS := $(patsubst $(UI_DIR)/src/%.cpp,$(UI_OBJ_DIR)/%.o,$(wildcard $(UI_DIR)/src/*/*.cpp))
UI_DEPS := $(addprefix $(ROOTFS_DIR)/usr/lib/,libX11.so libXrandr.so libXext.so libXfixes.so libharfbuzz.so libfreetype.so libpixman-1.so) $(LIBSTDCXX_SO)
UI_SONAME := libszpontui.so.1
UI_FILE := $(UI_SONAME).0.0
UI_SDK := $(SYSROOT_DIR)/usr/lib/$(UI_FILE)
UI_RUNTIME := $(ROOTFS_DIR)/usr/lib/$(UI_FILE)
UI_LINKS := $(foreach dir,$(SYSROOT_DIR) $(ROOTFS_DIR),$(addprefix $(dir)/usr/lib/,libszpontui.so $(UI_SONAME)))
UI_LIBS := $(UI_SDK) $(UI_RUNTIME) $(UI_LINKS)

$(UI_OBJ_DIR)/Widgets/Controls.o: private UI_QUOTE := -iquote $(ROOT_DIR)/userland/szpontdesktop/include
$(UI_OBJ_DIR)/%.o: $(UI_DIR)/src/%.cpp $(UI_DIR)/ui.mk | $(UI_HEADERS) $(UI_DEPS)
	@mkdir -p $(@D)
	@echo "  [CXX-SZPONTUI] $<"
	@$(CXX) $(filter-out -MMD,$(USER_CXXFLAGS)) $(UI_QUOTE) -MD -isystem $(ROOT_DIR)/third_party/stb \
		-isystem $(SDK_INCLUDE)/freetype2 -isystem $(SDK_INCLUDE)/harfbuzz -isystem $(SDK_INCLUDE)/pixman-1 -c $< -o $@

$(UI_SDK): $(UI_OBJS) $(UI_DEPS) $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(@D)
	@echo "  [LD-SZPONTUI] $@"
	@$(LD) -shared --hash-style=sysv -soname $(UI_SONAME) -z defs -o $@ $(UI_OBJS) \
		-L$(SYSROOT_DIR)/usr/lib -lharfbuzz -lfreetype -lpixman-1 -lXrandr -lXfixes -lX11 -lXext -lstdc++ -lm -lc
	@chmod go-w $@

$(UI_RUNTIME): $(UI_SDK)
	@mkdir -p $(@D)
	@cp $< $@
	@chmod go-w $@

$(filter $(ROOTFS_DIR)/%,$(UI_LINKS)): $(UI_RUNTIME)
$(filter $(SYSROOT_DIR)/%,$(UI_LINKS)): $(UI_SDK)
$(UI_LINKS):
	@ln -sf $(UI_FILE) $@

-include $(UI_OBJS:.o=.d)
