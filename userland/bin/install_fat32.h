#ifndef INSTALL_FAT32_H
#define INSTALL_FAT32_H

#include "install_gpt.h"

typedef struct {
    uint32_t sectors, sectors_per_cluster, fat_sectors, clusters, metadata_sectors;
} fat32_geometry_t;

typedef enum {
    FAT32_OK, FAT32_INVALID_PLAN, FAT32_CLUSTER_COUNT, FAT32_INVALID_TARGET,
    FAT32_RESERVATION_FAILED, FAT32_NO_MEMORY, FAT32_WRITE, FAT32_SYNC,
    FAT32_BOOT_WRITE, FAT32_BOOT_SYNC, FAT32_READ, FAT32_MISMATCH,
    FAT32_EARLY_READ, FAT32_EARLY_MISMATCH
} fat32_result_t;

fat32_result_t install_fat32_geometry(layout_t plan, fat32_geometry_t *out);

/* Build all metadata without I/O. On success the caller owns *out until
 * release; writing rechecks the reserved disk and borrows the context. */
typedef struct fat32_context fat32_context_t;
fat32_result_t install_fat32_prepare(layout_t plan, uint32_t serial, fat32_context_t **out);
fat32_result_t install_fat32_write_prepared_disk(int fd, const fat32_context_t *ctx);
void install_fat32_release(fat32_context_t *ctx);

/* Format only the metadata through root cluster 2. Caller supplies the BPB
 * serial and holds exclusive O_RDWR access to the whole image or reserved
 * disk with this GPT layout. Position is preserved; errors do not roll back. */
fat32_result_t install_fat32_write(int fd, layout_t plan, uint32_t serial);
fat32_result_t install_fat32_write_disk(int fd, layout_t plan, uint32_t serial);

#endif
