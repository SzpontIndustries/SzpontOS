# Diagnostics whose runtime dependencies are present on the rescue image.
CLI_TESTS := blockcheck compattest corecheck epolltest eventfdtest eventpollcheck \
             ext2writecheck homecheck inotifytest kqueuetest processcheck ptytest \
             sharedcheck shmtest signalfdtest sysfstest threadtest timerfdtest tmpfstest unixtest
ifeq ($(PROFILE),cli)
TEST_PROGS := $(addprefix $(ROOTFS_DIR)/usr/tbin/,$(CLI_TESTS))
else
TEST_PROGS := $(USER_TEST_PROGS)
endif
