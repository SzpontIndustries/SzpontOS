#ifndef SZPONTOS_DRIVERS_BLOCK_H
#define SZPONTOS_DRIVERS_BLOCK_H

#include <kernel/types.h>
#include <sched/waitqueue.h>

#define BLOCK_DEV_NAME_LEN 32
#define BLOCK_MAX_DEVICES 64

struct file_descriptor;
struct szpont_blk_reserved_info;
struct szpont_blk_layout;
struct szpont_blk_esp_repair;
struct szpont_blk_reinstall;
struct szpont_blk_fresh;

typedef enum {
    PARTITION_INCOMPLETE = 0, /* Also the initial state before boot discovery. */
    PARTITION_UNRECOGNIZED,
    PARTITION_MBR,
    PARTITION_GPT,
    PARTITION_GPT_DEGRADED,
    PARTITION_REJECTED,
    PARTITION_IO_ERROR,
    PARTITION_STALE,
} partition_status_t;

typedef struct block_device {
    char name[BLOCK_DEV_NAME_LEN];
    char model[41];              /* ATA IDENTIFY model, empty if unknown */
    struct block_device *parent; /* NULL for the physical disk */
    uint64_t start_lba;          /* in the disk's logical sectors */
    uint32_t partition;
    partition_status_t partition_table; /* Published map; may become stale at runtime. */
    uint64_t data_begin, data_end; /* Half-open LBA range between partition metadata. */
    char partuuid[37];
    uint8_t gpt_type[16]; /* EFI byte order; zero for non-GPT devices. */
    size_t sector_size;
    uint64_t sector_count; /* Total sectors on device */
    uint32_t max_sectors;
    bool read_only;
    bool mounted;
    bool mount_writable;
    struct file_descriptor *owner; /* Physical disk only, protected by registry_lock. */
    const struct block_device *repair_esp; /* Immutable published extent pinned by owner. */
    const struct block_device *reinstall_root, *reinstall_home, *reinstall_esp;
    unsigned long reinstall_phase;
    pid_t layout_pid;
    uint64_t published_write;
    struct szpont_blk_fresh *fresh;
    uint8_t fresh_operation[16];
    bool replace_map; /* One-shot permission belonging to owner. */
    size_t retired_at; /* Old partition alias; registry length that supersedes it. */
    size_t partition_generation; /* Monotonic publication ID for whole disks. */
    uint64_t write_generation; /* Includes writes through partition aliases. */
    size_t reserved_slots;
    bool busy;
    wait_queue_t available;
    void *driver_data;     /* Driver private context */

    int (*read_blocks)(struct block_device *dev, uint64_t lba, uint32_t count, void *buffer);
    int (*write_blocks)(struct block_device *dev, uint64_t lba, uint32_t count, const void *buffer);
    int (*flush)(struct block_device *dev);
} block_device_t;

void block_device_init(void);
int block_device_register(block_device_t *dev);
/* Normalize up to BLOCK_MAX_DEVICES detached children of a registered disk.
 * Snapshot only: a transactional commit must recheck the registry under lock. */
int block_preflight_partitions(const block_device_t *disk, block_device_t *parts, size_t count);
/* Single-threaded boot only: serialize with DevFS access and disk I/O, before
 * sysfs_init() snapshots the registry. The registered disk must remain stable.
 * Caller retains the normalized scratch array and may reuse it on return.
 * Success publishes kernel-lifetime copies in order; failure publishes none. */
int block_register_partitions(const block_device_t *disk, block_device_t *parts, size_t count);
/* Rescan internals: caller pins owner and holds the physical I/O slot
 * continuously through discovery and publication. */
int block_read_locked(block_device_t *disk, uint64_t lba, uint32_t count, void *buffer);
int partition_scan_reserved_locked(struct file_descriptor *owner, block_device_t *disk);
int partition_check_install_locked(block_device_t *disk, const struct szpont_blk_reinstall *pin,
                                   const struct szpont_blk_fresh *fresh);
int block_publish_reserved_partitions_locked(struct file_descriptor *owner, block_device_t *disk,
                                             block_device_t *parts, size_t count, uint64_t begin, uint64_t end);

/* Lock order: physical I/O slot -> registry_lock -> block_namespace_lock.
 * Both filesystems use the last lock for directory readers and writers. Only
 * call _locked validation/attachment while holding it; never invoke dynamic
 * attribute callbacks under it. Readdir snapshots last until the next call
 * on the same thread. Published block devices and their nodes are permanent. */
extern spinlock_t block_namespace_lock;
void block_scan_partitions(void); /* Boot only, before concurrent I/O. */
partition_status_t block_partition_status(const block_device_t *disk);
const char *partition_status_name(partition_status_t status);
bool block_is_mounted(block_device_t *dev);
bool block_claim_mount_mode(block_device_t *dev, struct file_descriptor *reservation, bool readonly);
unsigned long block_fresh_mount(block_device_t *dev, uint8_t operation[16]);
static inline bool block_claim_mount(block_device_t *dev) {
    return block_claim_mount_mode(dev, NULL, false);
}
void block_release_mount(block_device_t *dev);
bool block_promote_mount(block_device_t *dev);
int block_reserve(struct file_descriptor *file);
int block_reserve_replace(struct file_descriptor *file);
int block_reserve_layout(struct file_descriptor *file, const struct szpont_blk_layout *layout);
int block_reserve_esp_repair(struct file_descriptor *file, const struct szpont_blk_esp_repair *pin);
int block_reserve_reinstall(struct file_descriptor *file, const struct szpont_blk_reinstall *pin);
int block_fresh_transition(struct file_descriptor *file, unsigned long phase, const struct szpont_blk_fresh *pin);
int block_reinstall_transition(struct file_descriptor *file, unsigned long phase);
int block_rescan_reserved(struct file_descriptor *file);
int block_get_reserved_info(struct file_descriptor *file, struct szpont_blk_reserved_info *info);
void block_release_reservation(struct file_descriptor *file);
/* A staged syscall holds the physical I/O slot from successful begin through
 * end, including across all iovecs. The caller pins file throughout. */
int block_file_write_begin(struct file_descriptor *file, off_t offset, size_t size);
ssize_t block_file_write_locked(struct file_descriptor *file, off_t offset, size_t size, const void *buffer);
void block_file_write_end(struct file_descriptor *file);
ssize_t block_file_write(struct file_descriptor *file, off_t offset, size_t size, const void *buffer);
block_device_t *block_device_get(const char *name);
size_t block_device_get_count(void);
block_device_t *block_device_get_by_index(size_t index);
int block_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buffer);
int block_write(block_device_t *dev, uint64_t lba, uint32_t count, const void *buffer);
int block_writeback(block_device_t *dev, uint64_t lba, uint32_t count, const void *buffer);
int block_flush(block_device_t *dev);
ssize_t block_read_bytes(block_device_t *dev, off_t offset, size_t size, void *buffer);
ssize_t block_write_bytes(block_device_t *dev, off_t offset, size_t size, const void *buffer);

#endif /* SZPONTOS_DRIVERS_BLOCK_H */
