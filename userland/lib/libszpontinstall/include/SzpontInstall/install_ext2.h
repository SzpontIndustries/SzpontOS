#ifndef INSTALL_EXT2_H
#define INSTALL_EXT2_H

#include <SzpontInstall/install_gpt.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { INSTALL_EXT2_BLOCK = 4096, INSTALL_EXT2_GROUP = 32768, INSTALL_EXT2_INODE = 256 };

typedef enum {
    EXT2_OK, EXT2_INVALID_PLAN, EXT2_INVALID_GEOMETRY, EXT2_OVERFLOW, EXT2_SHORT_BUFFER,
    EXT2_INVALID_TARGET, EXT2_NO_MEMORY, EXT2_ENTROPY, EXT2_WRITE, EXT2_SYNC,
    EXT2_READ, EXT2_MISMATCH, EXT2_INVALID_ACCESS, EXT2_RESERVATION_FAILED,
    EXT2_GEOMETRY_MISMATCH
} ext2_result_t;

typedef struct {
    uint32_t blocks, groups, inodes_per_group, inode_table_blocks, descriptor_blocks;
    uint32_t free_blocks, free_inodes;
} ext2_geometry_t;

static inline uint32_t install_ext2_reserved_blocks(ext2_geometry_t g) {
    return g.blocks / 20; /* 5% reserved for root */
}

/* Partition-relative block numbers; super_offset is in bytes. UINT64_MAX
 * denotes a group without a superblock or descriptor table. */
typedef struct {
    uint64_t super_offset;
    uint32_t first, blocks, block_bitmap, inode_bitmap, inode_table, free_blocks, free_inodes;
} ext2_group_t;

/* All outputs remain unchanged on error. */
ext2_result_t install_ext2_size(uint64_t bytes, ext2_geometry_t *out);
ext2_result_t install_ext2_geometry(layout_t plan, ext2_geometry_t *out);
ext2_result_t install_ext2_group(ext2_geometry_t geometry, uint32_t index, ext2_group_t *out);
/* Emit [first, inode_table), including both bitmaps. The first data block
 * after group zero's inode table is reserved for the root directory. */
ext2_result_t install_ext2_generate(ext2_geometry_t geometry, uint32_t index,
                                    uint8_t *out, size_t capacity);

/* Prepare one filesystem without I/O. On success the caller owns *out until
 * release (NULL is safe). The disk writer borrows it and checks the reserved
 * target against the captured plan immediately before formatting. */
typedef struct ext2_context ext2_context_t;
ext2_result_t install_ext2_prepare(layout_t plan, ext2_context_t **out);
ext2_result_t install_ext2_resume(layout_t plan, const uint8_t uuid[16], ext2_context_t **out);
ext2_result_t install_ext2_prepare_home(layout_t plan, ext2_context_t **out);
void install_ext2_uuid(const ext2_context_t *ctx, uint8_t out[16]);
void install_ext2_release(ext2_context_t *ctx);
ext2_result_t install_ext2_write_prepared_disk(int fd, ext2_context_t *ctx);
/* Compare all formatter-owned blocks, including the empty directory. */
ext2_result_t install_ext2_verify_initial(int fd, layout_t plan, bool home, const uint8_t uuid[16]);

/* Format the planned root partition in an exact-size O_RDWR regular image.
 * I/O errors may leave partial metadata. The caller owns the descriptor. */
ext2_result_t install_ext2_write(int fd, layout_t plan);

/* Same format on an exclusively reserved O_RDWR whole disk without O_APPEND.
 * Caller must ensure GPT matches plan and retain the reservation throughout.
 * A failed write is not rolled back. */
ext2_result_t install_ext2_write_disk(int fd, layout_t plan);

#ifdef __cplusplus
}
#endif
#endif
