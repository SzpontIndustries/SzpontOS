# PHC reference implementation, portable single-lane backend. Built into
# libc.so so crypt(3) is available even in the minimal rescue environment.
# https://github.com/P-H-C/phc-winner-argon2/releases/tag/20190702
ARGON_DIR := $(ROOT_DIR)/third_party/argon2
ARGON_OBJS := $(addprefix $(BUILD_DIR)/libc/argon2/,argon2.o core.o encoding.o ref.o blake2/blake2b.o)
ARGON_INPUTS := $(wildcard $(ARGON_DIR)/include/*.h $(ARGON_DIR)/src/*.* $(ARGON_DIR)/src/blake2/*.*) $(ROOT_DIR)/mk/argon2.mk
