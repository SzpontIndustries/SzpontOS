#ifndef SZPONTOS_UAPI_LINUX_SZPONT_BLOCK_H
#define SZPONTOS_UAPI_LINUX_SZPONT_BLOCK_H

#include <stdint.h>

/* mount(2): only the mounting process may traverse or change this mount.
 * Nested mounts inherit isolation. After owner exit root may unmount it. */
#define SZPONT_MS_OWNER_ONLY 0x10000000U

/* ioctl(fd, SZPONT_BLK_RESERVE, NULL): root, writable whole disk.
 * Excludes mounts and other writers until the last open-description reference. */
#define SZPONT_BLK_RESERVE 0x12f0UL

struct szpont_blk_reserved_info {
    uint64_t logical_sector_size; /* bytes */
    uint64_t sector_count;
    uint64_t capacity_bytes;
};

/* ioctl(fd, SZPONT_BLK_GET_RESERVED_INFO, struct szpont_blk_reserved_info *):
 * 0 confirms ownership by this open description (including dup/fork aliases).
 * EBADF: invalid fd or not opened for writing; ENOTTY: not a registered block
 * device; EROFS: read-only disk; EACCES: no reservation owned by this open;
 * EINVAL: partition or inconsistent geometry; EOVERFLOW: capacity exceeds
 * signed 64-bit file offsets; EFAULT: invalid output buffer. No state change. */
#define SZPONT_BLK_GET_RESERVED_INFO 0x12f1UL

/* ioctl(fd, SZPONT_BLK_RESCAN_RESERVED, NULL): publish a nonempty GPT with
 * both copies intact. Same ownership requirements as GET_RESERVED_INFO.
 * EEXIST: existing partitions or conflicting names; reboot to discover a
 * replacement map. EINVAL: invalid or degraded GPT; EIO: unreadable media;
 * ENOSPC: table or registry limit; ENOMEM: retry after freeing memory.
 * The reservation survives success and failure. */
#define SZPONT_BLK_RESCAN_RESERVED 0x12f2UL

/* Like RESERVE, but explicitly allow one RESCAN_RESERVED to supersede the
 * current, unmounted writable MBR/GPT children after a raw metadata write.
 * Does not itself change the disk or the map. Old descriptors are revoked,
 * never redirected. Closing the reservation drops the permission. */
#define SZPONT_BLK_RESERVE_REPLACE 0x12f3UL

/* Pin the selected sysfs partition_generation and reserve registry space
 * for the entire replacement batch before allowing the first write. */
struct szpont_blk_layout {
    uint64_t generation;
    uint32_t partitions;
    uint32_t replace;
};
#define SZPONT_BLK_RESERVE_LAYOUT 0x12f4UL
/* layout.replace: pin an existing GPT without requesting publication slots
 * or granting permission to replace its children. */
#define SZPONT_BLK_KEEP_GPT 2U

/* Root, writable whole disk. All fields identify the expected existing ESP;
 * only the kernel's published GPT defines the writable extent. No rescan or
 * change of reservation is allowed until the last description reference. */
struct szpont_blk_esp_repair {
    uint64_t generation;
    uint64_t write_generation;
    uint64_t start_lba;
    uint64_t sector_count;
    uint32_t partition;
    char partuuid[37]; /* canonical lowercase GPT UUID including NUL */
};
#define SZPONT_BLK_RESERVE_ESP_REPAIR 0x12f5UL

#endif
