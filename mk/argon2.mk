# PHC reference implementation, portable single-threaded backend. Built into
# libc.so so crypt(3) is available even in the minimal rescue environment.
# https://github.com/P-H-C/phc-winner-argon2/releases/tag/20190702
ARGON_DIR := $(ROOT_DIR)/third_party/argon2
ARGON_SRCS := $(addprefix $(ARGON_DIR)/src/,argon2.c core.c encoding.c ref.c blake2/blake2b.c)
ARGON_HEADERS := $(ARGON_DIR)/include/argon2.h $(addprefix $(ARGON_DIR)/src/,\
    core.h encoding.h thread.h blake2/blake2.h blake2/blake2-impl.h blake2/blamka-round-ref.h)
ARGON_OBJS := $(patsubst $(ARGON_DIR)/src/%.c,$(BUILD_DIR)/libc/argon2/%.o,$(ARGON_SRCS))
ARGON_INPUTS := $(ARGON_SRCS) $(ARGON_HEADERS) $(ROOT_DIR)/mk/argon2.mk
ARGON_INCLUDES := -I$(ARGON_DIR)/include -I$(ARGON_DIR)/src

# Keep missing inputs in the dependency graph even with an existing sysroot.
.PHONY: argon2-check
argon2-check:
	@for file in $(ARGON_SRCS) $(ARGON_HEADERS); do \
	    if [ ! -f "$$file" ]; then \
	        echo "[ERR] Missing $$file. Run from repository root: git submodule update --init --recursive -- third_party/argon2" >&2; \
	        exit 1; \
	    fi; \
	done

$(ARGON_SRCS) $(ARGON_HEADERS): | argon2-check
