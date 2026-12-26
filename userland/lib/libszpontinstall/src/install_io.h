#ifndef INSTALL_IO_H
#define INSTALL_IO_H

#include <SzpontInstall/install_gpt.h>
#include <sys/types.h>

/* Internal helpers. Callers validate layout and signed byte offsets first. */
typedef enum { TARGET_OK, TARGET_ACCESS, TARGET_TYPE, TARGET_RESERVATION, TARGET_SIZE } install_target_t;
install_target_t install_check_target(int fd, layout_t plan, int disk);
int install_write_all(int fd, off_t at, const uint8_t *data, size_t len);
/* Aligned transfers: a partial write is a failure, never retry its tail. */
int install_write_exact(int fd, off_t at, const uint8_t *data, size_t len);
int install_sync(int fd);
/* 0: identical, -1: read error, 1: mismatch. */
int install_verify(int fd, off_t at, const uint8_t *data, size_t len);

#endif
