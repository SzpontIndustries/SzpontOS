#ifndef INSTALL_GPT_IO_H
#define INSTALL_GPT_IO_H

#include <SzpontInstall/install_gpt.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    GPT_IO_OK, GPT_IO_INVALID_PLAN, GPT_IO_INVALID_IMAGE,
    GPT_IO_BACKUP_TABLE, GPT_IO_BACKUP_HEADER, GPT_IO_BACKUP_SYNC,
    GPT_IO_PRIMARY_TABLE, GPT_IO_PRIMARY_HEADER, GPT_IO_MBR, GPT_IO_PRIMARY_SYNC,
    GPT_IO_PRIMARY_READ, GPT_IO_PRIMARY_MISMATCH,
    GPT_IO_BACKUP_READ, GPT_IO_BACKUP_MISMATCH,
    GPT_IO_INVALID_ACCESS, GPT_IO_INVALID_DEVICE, GPT_IO_RESERVATION_FAILED,
    GPT_IO_GEOMETRY_MISMATCH
} gpt_io_result_t;

/* Pass the unchanged output of install_gpt for this plan. Caller owns the
 * exclusively accessed, pre-sized regular file and retains its seek position.
 * Stops at the first failure; writes already issued are not rolled back. */
gpt_io_result_t install_gpt_write(int fd, layout_t plan, const uint8_t *metadata, size_t capacity);

/* Same write and verification sequence on an O_RDWR whole disk already
 * reserved by this open description. Caller keeps fd and its flags stable
 * throughout the call and retains the reservation, even on error. */
gpt_io_result_t install_gpt_write_disk(int fd, layout_t plan, const uint8_t *metadata, size_t capacity);

#ifdef __cplusplus
}
#endif
#endif
