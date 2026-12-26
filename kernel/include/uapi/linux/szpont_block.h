#ifndef SZPONTOS_UAPI_LINUX_SZPONT_BLOCK_H
#define SZPONTOS_UAPI_LINUX_SZPONT_BLOCK_H

#include <stdint.h>

/* mount(2): only the mounting process may traverse or change this mount.
 * Nested mounts inherit isolation. After owner exit root may unmount it. */
#define SZPONT_MS_OWNER_ONLY 0x10000000U

/* Isolated PID 1: check writable Ext2 invariants on a read-only mount.
 * MS_REMOUNT alone promotes this exact claim without reopening the disk. */
#define SZPONT_MS_BOOT_STAGE 0x20000000U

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

/* Existing SzpontOS GPT only. All extents are half-open logical LBAs.
 * In inspection mode only private read-only mounts are allowed. Pass &fd
 * as mount data with SZPONT_MS_OWNER_ONLY; mounts retain the reservation. */
struct szpont_blk_extent {
    uint64_t start_lba, end_lba;
    char partuuid[37];
};
struct szpont_blk_reinstall {
    uint64_t generation, write_generation, sector_size, sector_count;
    uint8_t disk_guid[16]; /* EFI byte order */
    uint32_t entries_crc;
    struct szpont_blk_extent esp, root, home;
};
#define SZPONT_REINSTALL_JOURNAL_BYTES 16384U
#define SZPONT_REINSTALL_IDS_OFFSET 458U /* SZKEEP02/SZDONE02, first PARTUUID */
#define SZPONT_BLK_RESERVE_REINSTALL 0x12f6UL
/* One-way transitions with no mounted views. FORMAT allows raw writes,
 * DEPLOY only private root writeback, FINAL read-only verification and
 * CLEANUP only recovery record erasure with no further mounts.
 * Already published installations can go directly from inspection to FINAL. */
#define SZPONT_BLK_REINSTALL_FORMAT 0x12f7UL
#define SZPONT_BLK_REINSTALL_DEPLOY 0x12f8UL
#define SZPONT_BLK_REINSTALL_FINAL  0x12f9UL
#define SZPONT_BLK_REINSTALL_CLEANUP 0x12faUL

/* RESERVE_LAYOUT with publication slots seals raw I/O at successful rescan.
 * DEPLOY takes the newly published map (absent home fields are zero).
 * COMMIT and FINAL take NULL and require all views unmounted. COMMIT
 * disallows writable home; FINAL disallows all writes, also for non-UEFI
 * deployments which skip COMMIT. No transition releases the reservation. */
struct szpont_blk_fresh {
    struct szpont_blk_reinstall map;
    uint8_t root_uuid[16], home_uuid[16];
};
#define SZPONT_BLK_FRESH_DEPLOY 0x12fbUL
#define SZPONT_BLK_FRESH_COMMIT 0x12fcUL
#define SZPONT_BLK_FRESH_FINAL  0x12fdUL

/* Persistent prefix in the alignment slot. Generations are boot-local and
 * stored as zero; RECLAIM takes a fresh pin with current generations. */
#define SZPONT_FRESH_MAGIC "SZFRES01"
#define SZPONT_FRESH_PREPARING 1U
#define SZPONT_FRESH_COPYING 2U
#define SZPONT_FRESH_COMMITTING 3U
struct szpont_fresh_header {
    uint8_t checksum[32], magic[8], operation[16];
    uint32_t phase, reserved;
    struct szpont_blk_fresh identity;
};
/* RECLAIM starts read-only. RESUME enables private deployment only for
 * COPYING. SEAL allows updating the first journal sector before COMMIT.
 * CLEANUP follows FINAL and permits only journal erasure. */
#define SZPONT_BLK_FRESH_RECLAIM 0x12feUL
#define SZPONT_BLK_FRESH_RESUME  0x12ffUL
#define SZPONT_BLK_FRESH_SEAL    0x1300UL
#define SZPONT_BLK_FRESH_CLEANUP 0x1301UL
/* Like DEPLOY after rescan, but require a durable COPYING transaction. */
#define SZPONT_BLK_FRESH_START   0x1302UL
/* struct szpont_blk_fresh pin, existing GPT and Ext2 UUIDs. Only private
 * root writeback; no raw writes, record access or phase transitions. */
#define SZPONT_BLK_RESERVE_RUNTIME 0x1303UL
#define SZPONT_RUNTIME_MAGIC "SZRUN001"
/* Alternative terminal transition from REINSTALL_FINAL (NULL argument).
 * Only the pinned ESP is writable. Cleanup requires a new reservation. */
#define SZPONT_BLK_REINSTALL_ESP 0x1304UL
/* Same pin and empty journal as RESERVE_RUNTIME, but read-only mounts.
 * After unmount, REINSTALL_ESP is the only permitted transition. */
#define SZPONT_BLK_RESERVE_RUNTIME_ESP 0x1305UL
/* Terminal for FRESH_RECLAIM. Only the pinned ESP may be written. */
#define SZPONT_BLK_FRESH_ESP 0x1306UL
/* PREPARE takes a fresh pin and admits PREPARING only, without mounts.
 * Optional ESP repair, then PUBLISH permits one PREPARING -> COPYING
 * sector update. RESUME rechecks COPYING before private deployment. */
#define SZPONT_BLK_FRESH_PUBLISH 0x1307UL
#define SZPONT_BLK_FRESH_PREPARE 0x1308UL

#endif
