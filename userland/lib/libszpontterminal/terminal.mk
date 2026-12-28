TERMINAL_DIR := $(FRAMEWORK_DIR)/libszpontterminal
TERMINAL_OBJ_DIR := $(BUILD_DIR)/userland/lib/libszpontterminal/src
TERMINAL_OBJS := $(addprefix $(TERMINAL_OBJ_DIR)/,TerminalProfile.o TerminalSession.o TerminalWidget.o)
TERMINAL_SONAME := libszpontterminal.so.1
TERMINAL_FILE := $(TERMINAL_SONAME).0.0
TERMINAL_SDK := $(SYSROOT_DIR)/usr/lib/$(TERMINAL_FILE)
TERMINAL_RUNTIME := $(ROOTFS_DIR)/usr/lib/$(TERMINAL_FILE)
TERMINAL_LINKS := $(foreach dir,$(SYSROOT_DIR) $(ROOTFS_DIR),$(addprefix $(dir)/usr/lib/,libszpontterminal.so $(TERMINAL_SONAME)))
TERMINAL_LIBS := $(TERMINAL_SDK) $(TERMINAL_RUNTIME) $(TERMINAL_LINKS)

$(TERMINAL_OBJ_DIR)/%.o: $(TERMINAL_DIR)/src/%.cpp $(TERMINAL_DIR)/terminal.mk | $(TERMINAL_HEADERS) $(SESSION_HEADERS) $(UI_HEADERS) $(UI_DEPS)
	@mkdir -p $(@D)
	@echo "  [CXX-SZPONTTERMINAL] $<"
	@$(CXX) $(filter-out -MMD,$(USER_CXXFLAGS)) -iquote $(ROOT_DIR)/userland/szpontdesktop/include -MD -c $< -o $@

$(TERMINAL_SDK): $(TERMINAL_OBJS) $(UI_OBJ_DIR)/Core/DsoHandle.o $(SYSROOT_DIR)/usr/lib/libszpontui.so $(LIBSTDCXX_SO) $(LIBC_SO) $(LIBM_SO)
	@mkdir -p $(@D)
	@echo "  [LD-SZPONTTERMINAL] $@"
	@$(LD) -shared --hash-style=sysv -soname $(TERMINAL_SONAME) -z defs -o $@ $(filter %.o,$^) \
		-L$(SYSROOT_DIR)/usr/lib -lszpontui -lstdc++ -lm -lc
	@chmod go-w $@

$(TERMINAL_RUNTIME): $(TERMINAL_SDK)
	@mkdir -p $(@D)
	@cp $< $@

$(filter $(ROOTFS_DIR)/%,$(TERMINAL_LINKS)): $(TERMINAL_RUNTIME)
$(filter $(SYSROOT_DIR)/%,$(TERMINAL_LINKS)): $(TERMINAL_SDK)
$(TERMINAL_LINKS):
	@ln -sf $(TERMINAL_FILE) $@

-include $(TERMINAL_OBJS:.o=.d)
