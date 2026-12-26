ROOT_DIR ?= $(abspath ../..)
include $(ROOT_DIR)/config.mk
include $(ROOT_DIR)/userland/test/profile.mk
include $(ROOT_DIR)/userland/lib/frameworks.mk

OBJ := $(BUILD_DIR)/userland/test
TBIN := $(ROOTFS_DIR)/usr/tbin
INC := $(SYSROOT_DIR)/usr/include
LIB := $(ROOTFS_DIR)/usr/lib
OBJECTS := $(patsubst $(TBIN)/%,$(OBJ)/%.o,$(TEST_PROGS))
CXX_PROGS := $(addprefix $(TBIN)/,cpptest szpontui_demo)
LIBPATH := -L$(SYSROOT_DIR)/usr/lib -L$(ROOTFS_DIR)/lib -L$(LIB) -Wl,-rpath-link=$(LIB)

.PHONY: all clean
.DELETE_ON_ERROR:
all: $(TEST_PROGS)

$(OBJ) $(TBIN):
	@mkdir -p $@

$(OBJ)/blockcheck.o: | $(SDK_HEADERS)
$(OBJ)/drmtest.o $(OBJ)/mesadrmtest.o: EXTRA_INC := -I$(INC)/libdrm
$(OBJ)/szpontui_demo.o: EXTRA_INC := -isystem $(INC)/freetype2 -isystem $(INC)/harfbuzz -isystem $(INC)/pixman-1
$(OBJECTS): Makefile | $(SYSROOT_STAMP) $(OBJ)
$(OBJ)/%.o: %.c
	@echo "  [CC]  $<"
	@$(CC) $(filter-out -MMD,$(USER_CFLAGS)) -isystem $(INC) $(EXTRA_INC) -MD -MP -MF $(@:.o=.d) -c $< -o $@

$(OBJ)/%.o: %.cpp
	@echo "  [CXX] $<"
	@$(CXX) $(filter-out -MMD,$(USER_CXXFLAGS)) $(EXTRA_INC) -MD -MP -MF $(@:.o=.d) -c $< -o $@

$(TBIN)/blockcheck: $(SDK_LIBS)
$(TBIN)/blockcheck: LDLIBS := -lszpontinstall -lszpontaccounts
$(TBIN)/curltest: $(LIB)/libcurl.so $(LIB)/libssl.so $(LIB)/libcrypto.so $(LIB)/libz.so
$(TBIN)/curltest: LDLIBS := -lcurl -lssl -lcrypto -lz
$(TBIN)/drmtest $(TBIN)/mesadrmtest: $(LIB)/libdrm.so
$(TBIN)/drmtest $(TBIN)/mesadrmtest: LDLIBS := -ldrm
$(TBIN)/gltriangle: $(LIB)/libEGL.so $(LIB)/libGLESv2.so
$(TBIN)/gltriangle: LDLIBS := -lEGL -lGLESv2 -Wl,--allow-shlib-undefined
$(TBIN)/glxgears: $(LIB)/libGL.so $(LIB)/libX11.so $(LIB)/libxcb.so
$(TBIN)/glxgears: LDLIBS := -lGL -lX11 -lxcb -Wl,--allow-shlib-undefined
$(TBIN)/szpontui_demo: $(LIB)/libszpontui.so
$(TBIN)/szpontui_demo: LDLIBS := -lszpontui -lharfbuzz -lfreetype -lz -lpixman-1 -lX11 -lXext -lxcb -lXau -lXdmcp

$(TEST_PROGS): $(TBIN)/%: $(OBJ)/%.o $(CRT0_O) $(USER_LINK_DEPS) $(LIBC_SO) $(LIBM_SO) | $(TBIN)
$(filter-out $(CXX_PROGS),$(TEST_PROGS)):
	@echo "  [LD]  $@"
	@$(CC) $(USER_LDFLAGS) $(CRT0_O) $(OBJ)/$(@F).o $(LIBPATH) $(LDLIBS) -lm -lc -o $@

$(CXX_PROGS): $(CRTI_O) $(CRTN_O) $(LIBSTDCXX_SO) | $(SYSROOT_DIR)$(LDSO_PATH)
	@echo "  [LD]  $@"
	@$(CC) $(USER_CXX_LDFLAGS) $(CRT0_O) $(CRTI_O) $$($(CC) -print-file-name=crtbegin.o) \
		$(OBJ)/$(@F).o $$($(CC) -print-file-name=crtend.o) $(CRTN_O) \
		$(LIBPATH) $(LDLIBS) -lstdc++ -lm -lc -o $@

clean:
	@rm -rf $(OBJ) $(USER_TEST_PROGS)

-include $(OBJECTS:.o=.d)
