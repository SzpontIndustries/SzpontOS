#ifndef INSTALL_FAT32_H
#define INSTALL_FAT32_H

#include <SzpontInstall/install_gpt.h>

#ifdef __cplusplus
extern "C" {
#endif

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

typedef struct {
    const char *path;
    uint64_t size;
    /* Fill exactly len bytes at offset, returning zero on success. The
     * source must remain stable for a second pass after fsync. */
    int (*read_at)(void *source, uint64_t offset, uint8_t *buf, size_t len);
    void *source;
} esp_file_t;

typedef enum {
    ESP_OK, ESP_INVALID_FILES, ESP_NO_SPACE, ESP_NO_MEMORY, ESP_INVALID_TARGET,
    ESP_RESERVATION_FAILED, ESP_NOT_EMPTY, ESP_SOURCE_READ, ESP_WRITE, ESP_SYNC,
    ESP_READ, ESP_MISMATCH
} esp_result_t;

/* Validate names, descriptors and cluster capacity without any I/O. */
esp_result_t install_esp_validate(const fat32_context_t *ctx, const esp_file_t *files, size_t count);

/* Complete metadata and extents borrowing immutable, memory-backed files. */
typedef struct esp_image esp_image_t;
esp_result_t install_esp_prepare_image(layout_t plan, uint32_t serial, const esp_file_t *files,
                                       size_t count, esp_image_t **image);
esp_result_t install_esp_write_image(int fd, const esp_image_t *image);
esp_result_t install_esp_sync_image(int fd, const esp_image_t *image);
void install_esp_release_image(esp_image_t *image);

/* Compare the installed ESP on an O_RDONLY whole disk/image, without a
 * reservation. On ESP_MISMATCH, *mismatch is NULL for metadata or the static
 * path of the first differing file. All other results clear *mismatch. */
esp_result_t install_esp_verify(int fd, layout_t plan, const esp_file_t *files,
                                size_t count, const char **mismatch);

/* Borrow the context matching the freshly formatted image or reserved disk.
 * Exactly EFI/BOOT/BOOTX64.EFI, boot/{szpontos-kernel,initramfs.tar,
 * limine/limine.conf} are required, in any order. No rollback on I/O error. */
esp_result_t install_esp_populate(int fd, const fat32_context_t *ctx,
                                  const esp_file_t *files, size_t count);
esp_result_t install_esp_populate_disk(int fd, const fat32_context_t *ctx,
                                       const esp_file_t *files, size_t count);

#ifdef __cplusplus
}
#endif
#endif
