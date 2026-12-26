/* SzpontOS block devices. Registered devices live for the kernel lifetime. */
#include <drivers/block.h>
#include <fs/devfs.h>
#include <fs/bcache.h>
#include <fs/sysfs.h>
#include <kernel/kprint.h>
#include <kernel/string.h>
#include <mm/heap.h>
#include <sched/sched.h>
#include <uapi/linux/szpont_block.h>

static block_device_t *devices[BLOCK_MAX_DEVICES];
static size_t device_count;
spinlock_t block_namespace_lock = SPINLOCK_INIT;
static spinlock_t registry_lock = SPINLOCK_INIT;

void block_device_init(void) {
    spinlock_init(&registry_lock);
    device_count = 0;
}

static int validate_geometry(const block_device_t *dev) {
    size_t sector = dev->sector_size;
    if (!dev->sector_count || !dev->max_sectors || sector < 512 || sector > PAGE_SIZE || (sector & (sector - 1)))
        return -22;
    return dev->sector_count > INT64_MAX / sector ? -75 : 0; /* EOVERFLOW */
}

/* No registry lock needed. Normalize only the caller's unpublished candidate;
 * the parent's geometry and read-only policy must be stable. */
static int prepare_candidate(block_device_t *dev) {
    if (!dev || !dev->name[0] || strnlen(dev->name, sizeof(dev->name)) == sizeof(dev->name) || !dev->sector_count)
        return -22;
    if (dev->parent) {
        block_device_t *disk = dev->parent;
        if (disk->parent || !dev->partition || !dev->start_lba || dev->start_lba >= disk->sector_count ||
            dev->sector_count > disk->sector_count - dev->start_lba) return -22;
        dev->sector_size = disk->sector_size;
        dev->max_sectors = disk->max_sectors;
        dev->read_only |= disk->read_only;
    } else {
        if (!dev->read_blocks || dev->start_lba) return -22;
        dev->read_only |= !dev->write_blocks;
    }
    /* Registration reports even geometry overflow as EINVAL. */
    return validate_geometry(dev) ? -22 : 0;
}

static size_t free_slots_locked(const block_device_t *disk) {
    size_t available = BLOCK_MAX_DEVICES - device_count;
    for (size_t i = 0; i < device_count; ++i)
        if (devices[i] != disk) available -= devices[i]->reserved_slots;
    return available;
}

/* Caller holds registry_lock. Single registration (disk == NULL) checks
 * names and capacity only; partition batches also require a live parent. */
static int check_registry_locked(const block_device_t *disk, const block_device_t *batch, size_t count,
                                 bool replace) {
    bool found = !disk;
    for (size_t i = 0; i < device_count; ++i) {
        const block_device_t *live = devices[i];
        if (live->retired_at || (replace && live->parent == disk)) continue;
        if (live == disk) found = true;
        for (size_t j = 0; j < count; ++j) {
            if (!strcmp(live->name, batch[j].name) ||
                (disk && live->parent == disk && live->partition == batch[j].partition)) return -17;
        }
    }
    if (!found) return -19; /* ENODEV */
    return count > free_slots_locked(disk) ? -28 : 0;
}

static int preflight_batch(const block_device_t *disk, block_device_t *parts, size_t count, bool replace) {
    if (!disk || disk->parent || (!parts && count)) return -22;
    if (count > BLOCK_MAX_DEVICES) return -28;
    for (size_t i = 0; i < count; ++i) {
        block_device_t *part = &parts[i];
        if (part->parent != disk) return -22;
        int rc = prepare_candidate(part);
        if (rc) return rc;
        for (size_t j = 0; j < i; ++j)
            if (part->partition == parts[j].partition || !strcmp(part->name, parts[j].name)) return -17;
    }

    spinlock_acquire(&registry_lock);
    int rc = check_registry_locked(disk, parts, count, replace);
    spinlock_release(&registry_lock);
    return rc;
}

int block_preflight_partitions(const block_device_t *disk, block_device_t *parts, size_t count) {
    return preflight_batch(disk, parts, count, false);
}

/* In private storage, initialize the unpublished device in its final storage
 * once per publication attempt: the wait queue contains self-references. */
static void init_device_runtime(block_device_t *dev) {
    dev->mounted = false;
    dev->mount_writable = false;
    dev->owner = NULL;
    dev->repair_esp = NULL;
    dev->reinstall_phase = 0;
    dev->layout_pid = 0;
    dev->published_write = 0;
    dev->fresh = NULL;
    memset(dev->fresh_operation, 0, sizeof(dev->fresh_operation));
    dev->reinstall_root = dev->reinstall_home = dev->reinstall_esp = NULL;
    dev->replace_map = false;
    dev->retired_at = 0;
    dev->partition_generation = 1;
    dev->write_generation = 1;
    dev->reserved_slots = 0;
    dev->partition_table = PARTITION_INCOMPLETE;
    dev->busy = false;
    wait_queue_init(&dev->available);
}

int block_device_register(block_device_t *dev) {
    int rc = prepare_candidate(dev);
    if (rc) return rc;

    spinlock_acquire(&registry_lock);
    rc = check_registry_locked(NULL, dev, 1, false);
    if (rc) goto out;
    init_device_runtime(dev);
    rc = devfs_register_block_device(dev);
    if (!rc) {
        devices[device_count] = dev;
        __atomic_add_fetch(&device_count, 1, __ATOMIC_RELEASE);
    }
out:
    spinlock_release(&registry_lock);
    if (!rc)
        klog_info("BlockDev: Registered '%s' (%lu sectors, %lu MiB)", dev->name, dev->sector_count,
                  dev->sector_count * dev->sector_size / (1024 * 1024));
    return rc;
}

size_t block_device_get_count(void) {
    return __atomic_load_n(&device_count, __ATOMIC_ACQUIRE);
}

block_device_t *block_device_get_by_index(size_t index) {
    return index < block_device_get_count() ? devices[index] : NULL;
}

block_device_t *block_device_get(const char *name) {
    if (!name) return NULL;
    size_t count = block_device_get_count();
    for (size_t i = 0; i < count; ++i) {
        block_device_t *dev = devices[i];
        size_t retired = __atomic_load_n(&dev->retired_at, __ATOMIC_ACQUIRE);
        if ((!retired || retired > count) && !strcmp(dev->name, name)) return dev;
    }
    return NULL;
}

static block_device_t *disk_of(block_device_t *dev) {
    return dev->parent ? dev->parent : dev;
}

partition_status_t block_partition_status(const block_device_t *disk) {
    spinlock_acquire(&block_namespace_lock);
    partition_status_t status = __atomic_load_n(&disk->partition_table, __ATOMIC_ACQUIRE);
    spinlock_release(&block_namespace_lock);
    return status;
}

static bool stale_partition(const block_device_t *dev) {
    /* Mount and transfer already own the physical I/O slot, excluding publication. */
    return dev->retired_at || (dev->parent &&
        __atomic_load_n(&dev->parent->partition_table, __ATOMIC_ACQUIRE) == PARTITION_STALE);
}

/* Compare half-open ranges in physical bytes, including unaligned raw I/O.
 * The caller holds registry_lock and has already bounded the transfer. */
static bool mounted_range(block_device_t *dev, uint64_t offset, uint64_t size) {
    uint64_t start = dev->start_lba * dev->sector_size + offset;
    for (size_t i = 0; i < device_count; ++i) {
        block_device_t *other = devices[i];
        if (!other->mounted || disk_of(other) != disk_of(dev)) continue;
        uint64_t base = other->start_lba * other->sector_size;
        if (start < base + other->sector_count * other->sector_size && base < start + size) return true;
    }
    return false;
}

bool block_is_mounted(block_device_t *dev) {
    spinlock_acquire(&registry_lock);
    bool mounted = mounted_range(dev, 0, dev->sector_count * dev->sector_size);
    spinlock_release(&registry_lock);
    return mounted;
}

void block_release_mount(block_device_t *dev) {
    spinlock_acquire(&registry_lock);
    dev->mounted = false;
    dev->mount_writable = false;
    spinlock_release(&registry_lock);
}

/* One request owns the hardware slot, including both halves of a partial write. */
static void begin_io(block_device_t *dev) {
    dev = disk_of(dev);
    while (__atomic_exchange_n(&dev->busy, true, __ATOMIC_ACQUIRE)) {
        wait_node_t waiter;
        wait_queue_prepare(&dev->available, &waiter, NULL);
        if (__atomic_load_n(&dev->busy, __ATOMIC_ACQUIRE))
            wait_queue_commit_timeout(&dev->available, &waiter, 0, false);
        else
            wait_queue_cancel(&dev->available, &waiter);
    }
}

static void end_io(block_device_t *dev) {
    dev = disk_of(dev);
    __atomic_store_n(&dev->busy, false, __ATOMIC_RELEASE);
    wait_queue_wake_one(&dev->available);
}

static bool layout_owner(const block_device_t *disk) {
    process_t *proc = sched_get_current_process();
    return !disk->layout_pid || (proc && proc->pid == disk->layout_pid);
}

static bool install_writable(const block_device_t *disk, const block_device_t *dev) {
    if (dev == disk->reinstall_root)
        return disk->reinstall_phase == SZPONT_BLK_RESERVE_RUNTIME ||
               disk->reinstall_phase == SZPONT_BLK_REINSTALL_DEPLOY ||
               disk->reinstall_phase == SZPONT_BLK_FRESH_DEPLOY || disk->reinstall_phase == SZPONT_BLK_FRESH_COMMIT;
    return dev == disk->reinstall_home && disk->reinstall_phase == SZPONT_BLK_FRESH_DEPLOY;
}

bool block_promote_mount(block_device_t *dev) {
    begin_io(dev);
    spinlock_acquire(&registry_lock);
    block_device_t *disk = disk_of(dev);
    bool ok = dev->mounted && !dev->mount_writable && !stale_partition(dev) &&
              !dev->read_only && !disk->read_only && !disk->owner;
    if (ok) dev->mount_writable = true;
    spinlock_release(&registry_lock);
    end_io(dev);
    return ok;
}

bool block_claim_mount_mode(block_device_t *dev, file_descriptor_t *reservation, bool readonly) {
    if (!dev) return false;
    /* Drain any raw writer before reserving its physical range. A mount must
     * not start reading metadata while an earlier alias write is in flight. */
    begin_io(dev);
    spinlock_acquire(&registry_lock);
    block_device_t *disk = disk_of(dev);
    bool available = !stale_partition(dev) && disk->owner == reservation &&
                     !mounted_range(dev, 0, dev->sector_count * dev->sector_size);
    if (reservation) {
        bool mountable = (disk->fresh && disk->reinstall_phase != SZPONT_BLK_FRESH_SEAL &&
                          disk->reinstall_phase != SZPONT_BLK_FRESH_PREPARE &&
                          disk->reinstall_phase != SZPONT_BLK_FRESH_PUBLISH &&
                          disk->reinstall_phase != SZPONT_BLK_FRESH_CLEANUP &&
                          disk->reinstall_phase != SZPONT_BLK_FRESH_ESP &&
                          disk->reinstall_phase != SZPONT_BLK_REINSTALL_ESP) ||
                         disk->reinstall_phase == SZPONT_BLK_RESERVE_REINSTALL ||
                         disk->reinstall_phase == SZPONT_BLK_REINSTALL_DEPLOY ||
                         disk->reinstall_phase == SZPONT_BLK_REINSTALL_FINAL;
        available = available && mountable && layout_owner(disk) &&
                    (dev == disk->reinstall_home || dev == disk->reinstall_root) &&
                    (readonly || install_writable(disk, dev));
    }
    if (available && disk->fresh) {
        const struct szpont_blk_fresh *pin = disk->fresh;
        spinlock_release(&registry_lock);
        available = disk->partition_generation == pin->map.generation &&
                    disk->write_generation == pin->map.write_generation &&
                    !partition_check_install_locked(disk, &pin->map, pin);
        spinlock_acquire(&registry_lock);
    }
    if (available) {
        dev->mounted = true;
        dev->mount_writable = !readonly;
    }
    spinlock_release(&registry_lock);
    end_io(dev);
    return available;
}

/* A block special inode alone need not refer to a registered hardware device. */
static block_device_t *file_device(file_descriptor_t *file) {
    vfs_node_t *node = file->node;
    if (!node || node->flags != VFS_TYPE_BLOCKDEVICE) return NULL;
    block_device_t *dev = block_device_get(node->name);
    return dev == node->device_data ? dev : NULL;
}

static int reservation_access(file_descriptor_t *file, block_device_t *disk) {
    if (!disk) return -25; /* ENOTTY */
    if (disk->parent || disk->partition || disk->start_lba) return -22;
    if (disk->read_only || !disk->write_blocks) return -30;
    int mode = file->flags & 3;
    if (mode != O_WRONLY && mode != O_RDWR) return -9;
    return 0;
}

static bool has_children_locked(const block_device_t *disk) {
    for (size_t i = 0; i < device_count; ++i)
        if (devices[i]->parent == disk && !devices[i]->retired_at) return true;
    return false;
}

/* A non-NULL owner selects runtime publication with the I/O slot held.
 * Boot runs before SysFS exists and installs discovery status separately. */
static int register_batch(const block_device_t *disk, block_device_t *parts, size_t count,
                          file_descriptor_t *owner, uint64_t begin, uint64_t end) {
    const block_device_t *replace = NULL;
    if (owner && disk) {
        spinlock_acquire(&registry_lock);
        if (disk->owner == owner && disk->replace_map && disk->partition_table == PARTITION_STALE)
            replace = disk;
        spinlock_release(&registry_lock);
    }
    int rc = preflight_batch(disk, parts, count, replace != NULL);
    if (rc || !count) return rc;

    block_device_t *children = kmalloc(count * sizeof(*children));
    if (!children) return -12;
    memcpy(children, parts, count * sizeof(*children));
    vfs_node_t *nodes[BLOCK_MAX_DEVICES] = {0}, *trees[BLOCK_MAX_DEVICES] = {0};
    for (size_t i = 0; i < count; ++i) {
        init_device_runtime(&children[i]);
        rc = devfs_prepare_block_node(&children[i], &nodes[i]);
        if (!rc && owner) rc = sysfs_prepare_block_tree(&children[i], &trees[i]);
        if (rc) goto discard;
    }

    block_device_t *parent = children[0].parent;
    spinlock_acquire(&registry_lock);
    spinlock_acquire(&block_namespace_lock);
    rc = check_registry_locked(disk, children, count, replace != NULL);
    if (!rc && owner) {
        if (parent->owner != owner || parent->repair_esp || parent->reinstall_phase || file_device(owner) != parent) rc = -13;
        else if (parent->reserved_slots && parent->reserved_slots != count) rc = -22;
        else if (mounted_range(parent, 0, parent->sector_count * parent->sector_size)) rc = -16;
        else rc = reservation_access(owner, parent);
        if (!rc && replace && (!parent->replace_map || parent->partition_table != PARTITION_STALE)) rc = -13;
        if (!rc && !replace && has_children_locked(parent)) rc = -17;
    }
    if (!rc) rc = devfs_validate_block_nodes_locked(nodes, count, replace);
    if (!rc && owner) rc = sysfs_validate_block_trees_locked(trees, count, replace);
    if (!rc) {
        /* Count is the release point for lock-free registry readers. Directory
         * and status readers cannot pass the namespace lock until then. */
        size_t base = device_count;
        if (replace) {
            /* Never recycle objects held by old descriptors, cached buffers or
             * mount attempts. The append-only registry bounds their lifetime
             * storage and publishes all name changes at the same count. */
            for (size_t i = 0; i < base; ++i)
                if (devices[i]->parent == parent && !devices[i]->retired_at)
                    __atomic_store_n(&devices[i]->retired_at, base + count, __ATOMIC_RELEASE);
            parent->replace_map = false;
        }
        devfs_attach_block_nodes_locked(nodes, count, replace);
        parent->reserved_slots = 0;
        __atomic_store_n(&parent->partition_generation, base + count, __ATOMIC_RELEASE);
        if (owner) {
            if (parent->layout_pid) {
                parent->published_write = parent->write_generation;
                parent->reinstall_phase = SZPONT_BLK_RESCAN_RESERVED;
            }
            sysfs_attach_block_trees_locked(trees, count, replace);
            parent->data_begin = begin;
            parent->data_end = end;
            __atomic_store_n(&parent->partition_table, PARTITION_GPT, __ATOMIC_RELEASE);
        }
        for (size_t i = 0; i < count; ++i) devices[base + i] = &children[i];
        __atomic_store_n(&device_count, base + count, __ATOMIC_RELEASE);
    }
    spinlock_release(&block_namespace_lock);
    spinlock_release(&registry_lock);
    if (!rc) return 0;

discard:
    for (size_t i = 0; i < count; ++i) {
        if (trees[i]) sysfs_discard_block_tree(trees[i]);
        if (nodes[i]) devfs_discard_block_node(nodes[i]);
    }
    kfree(children);
    return rc;
}

int block_register_partitions(const block_device_t *disk, block_device_t *parts, size_t count) {
    return register_batch(disk, parts, count, NULL, 0, 0);
}

int block_publish_reserved_partitions_locked(file_descriptor_t *owner, block_device_t *disk,
                                             block_device_t *parts, size_t count, uint64_t begin, uint64_t end) {
    if (!owner || !disk || !parts || !count || !begin || begin >= end || end >= disk->sector_count)
        return -22;
    if (count > BLOCK_MAX_DEVICES) return -28;
    for (size_t i = 0; i < count; ++i) {
        block_device_t *part = &parts[i];
        if (part->start_lba < begin || part->start_lba >= end || part->sector_count > end - part->start_lba ||
            !part->partuuid[0] || strnlen(part->partuuid, sizeof(part->partuuid)) == sizeof(part->partuuid))
            return -22;
        for (size_t j = 0; j < i; ++j)
            if (!strcmp(part->partuuid, parts[j].partuuid) ||
                (part->start_lba < parts[j].start_lba + parts[j].sector_count &&
                 parts[j].start_lba < part->start_lba + part->sector_count)) return -22;
    }
    return register_batch(disk, parts, count, owner, begin, end);
}

int block_get_reserved_info(file_descriptor_t *file, struct szpont_blk_reserved_info *info) {
    block_device_t *disk = file_device(file);
    spinlock_acquire(&registry_lock);
    int rc = reservation_access(file, disk);
    if (!rc && disk->owner != file) rc = -13; /* EACCES */
    if (!rc) rc = validate_geometry(disk);
    if (!rc) {
        uint64_t bytes = disk->sector_count * disk->sector_size;
        if (bytes != file->node->length)
            rc = -22;
        else
            *info = (struct szpont_blk_reserved_info){disk->sector_size, disk->sector_count, bytes};
    }
    spinlock_release(&registry_lock);
    return rc;
}

int block_rescan_reserved(file_descriptor_t *file) {
    /* The syscall reference keeps the reservation alive even across close.
     * Another alias may still write or rescan, so check children after waiting. */
    struct szpont_blk_reserved_info info;
    int rc = block_get_reserved_info(file, &info);
    if (rc) return rc;
    block_device_t *disk = file_device(file);
    begin_io(disk);
    spinlock_acquire(&registry_lock);
    if (disk->repair_esp || disk->reinstall_phase || !layout_owner(disk)) rc = -13;
    else if (has_children_locked(disk) && !(disk->replace_map && disk->partition_table == PARTITION_STALE))
        rc = -17;
    spinlock_release(&registry_lock);
    if (!rc) rc = partition_scan_reserved_locked(file, disk);
    end_io(disk);
    return rc;
}

/* Both locks held. Count all live ESPs, including read-only ones, before
 * comparing the caller's expectation. Never select an extent by UUID alone. */
static int pin_esp_locked(block_device_t *disk, const struct szpont_blk_esp_repair *pin) {
    static const uint8_t esp_type[16] = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,
                                         0xba,0x4b,0x00,0xa0,0xc9,0x3e,0xc9,0x3b};
    if (disk->partition_table != PARTITION_GPT || disk->write_generation != pin->write_generation)
        return -11;
    const block_device_t *esp = NULL;
    for (size_t i = 0; i < device_count; ++i) {
        const block_device_t *part = devices[i];
        if (!part->parent || part->retired_at) continue;
        if (part->parent == disk && !memcmp(part->gpt_type, esp_type, sizeof(esp_type))) {
            if (esp) return -22;
            esp = part;
        } else if (!memcmp(part->partuuid, pin->partuuid, sizeof(pin->partuuid))) return -22;
    }
    if (!esp || esp->partition != pin->partition || esp->start_lba != pin->start_lba ||
        esp->sector_count != pin->sector_count || memcmp(esp->partuuid, pin->partuuid, sizeof(pin->partuuid)))
        return -11;
    if (esp->read_only) return -30;
    if (esp->start_lba < disk->data_begin || esp->start_lba >= disk->data_end ||
        esp->sector_count > disk->data_end - esp->start_lba) return -22;
    disk->repair_esp = esp;
    return 0;
}

static int reserve_disk(file_descriptor_t *file, bool replace, uint64_t generation, size_t slots,
                        const struct szpont_blk_esp_repair *repair) {
    block_device_t *disk = file_device(file);
    int rc = reservation_access(file, disk);
    if (rc) return rc;

    /* As for mount, drain the hardware slot before checking the registry.
     * The syscall pins file; the disk must not take a circular reference. */
    begin_io(disk);
    spinlock_acquire(&registry_lock);
    bool busy = (disk->owner && (disk->owner != file || disk->repair_esp || disk->reinstall_phase ||
                                 disk->layout_pid || slots || repair)) ||
                mounted_range(disk, 0, disk->sector_count * disk->sector_size);
    if (busy) rc = -16;
    else if (generation && generation != disk->partition_generation) rc = -11; /* EAGAIN: refresh selection */
    else if (repair) rc = pin_esp_locked(disk, repair);
    else if (generation && !slots && (disk->partition_table != PARTITION_GPT ||
             !has_children_locked(disk) || disk->replace_map)) rc = -22;
    else if (slots && !replace && has_children_locked(disk)) rc = -17;
    else if (slots > free_slots_locked(disk)) rc = -28;
    else if (replace) {
        if ((disk->partition_table != PARTITION_GPT && disk->partition_table != PARTITION_MBR) ||
            !has_children_locked(disk)) rc = -22;
        else if (free_slots_locked(disk) < 2) rc = -28;
        for (size_t i = 0; !rc && i < device_count; ++i)
            if (devices[i]->parent == disk && !devices[i]->retired_at && devices[i]->read_only) rc = -30;
    }
    if (!rc) {
        disk->owner = file;
        if (slots) {
            disk->reserved_slots = slots;
            disk->layout_pid = sched_get_current_process()->pid;
        }
        if (replace) disk->replace_map = true;
    }
    spinlock_release(&registry_lock);
    end_io(disk);
    return rc;
}

int block_reserve(file_descriptor_t *file) {
    return reserve_disk(file, false, 0, 0, NULL);
}

int block_reserve_replace(file_descriptor_t *file) {
    return reserve_disk(file, true, 0, 0, NULL);
}

int block_reserve_layout(file_descriptor_t *file, const struct szpont_blk_layout *layout) {
    if (layout->generation && layout->replace == SZPONT_BLK_KEEP_GPT && !layout->partitions)
        return reserve_disk(file, false, layout->generation, 0, NULL);
    if (!layout->generation || layout->replace > 1 || layout->partitions < 2 || layout->partitions > 3)
        return -22;
    return reserve_disk(file, layout->replace, layout->generation, layout->partitions, NULL);
}

int block_reserve_esp_repair(file_descriptor_t *file, const struct szpont_blk_esp_repair *pin) {
    if (!pin->generation || !pin->write_generation || !pin->partition || !pin->sector_count ||
        strnlen(pin->partuuid, sizeof(pin->partuuid)) != 36) return -22;
    return reserve_disk(file, false, pin->generation, 0, pin);
}

/* Match every live view, including duplicate PARTUUIDs on other disks. The
 * hardware slot prevents writes and publication while we check the media. */
static int install_views_locked(block_device_t *disk, const struct szpont_blk_reinstall *pin,
                                block_device_t *views[3], file_descriptor_t *owner) {
    if (disk->owner != owner || mounted_range(disk, 0, disk->sector_count * disk->sector_size)) return -16;
    unsigned count = !pin->home.end_lba ? 2 : 3;
    if (disk->partition_table != PARTITION_GPT || disk->partition_generation != pin->generation ||
        disk->write_generation != pin->write_generation) return -11;
    const struct szpont_blk_extent *roles[] = {&pin->esp, &pin->root, &pin->home};
    for (size_t i = 0; i < device_count; ++i) {
        block_device_t *part = devices[i];
        if (!part->parent || part->retired_at) continue;
        if (part->parent != disk) {
            for (unsigned j = 0; j < count; ++j)
                if (!memcmp(part->partuuid, roles[j]->partuuid, 37)) return -22;
            continue;
        }
        unsigned j = part->partition - 1;
        if (j >= count || views[j] || part->sector_size != disk->sector_size ||
            part->start_lba != roles[j]->start_lba || part->start_lba + part->sector_count != roles[j]->end_lba ||
            memcmp(part->partuuid, roles[j]->partuuid, 37)) return -11;
        if (part->read_only) return -30;
        views[j] = part;
    }
    return views[0] && views[1] && (count == 2 || views[2]) ? 0 : -11;
}

int block_reserve_reinstall(file_descriptor_t *file, const struct szpont_blk_reinstall *pin) {
    block_device_t *disk = file_device(file);
    int rc = reservation_access(file, disk);
    if (rc) return rc;
    if ((file->flags & 3) != O_RDWR || !pin->generation || !pin->write_generation || !pin->home.end_lba) return -22;
    block_device_t *views[3] = {0};
    begin_io(disk);
    spinlock_acquire(&registry_lock);
    rc = install_views_locked(disk, pin, views, NULL);
    spinlock_release(&registry_lock);
    /* Never flush old data into a new transaction. Busy/dirty cache entries
     * make admission fail before even the recovery record can be written. */
    if (!rc) rc = binvalidate(disk);
    for (unsigned i = 0; !rc && i < 3; ++i) rc = binvalidate(views[i]);
    if (!rc) rc = partition_check_install_locked(disk, pin, NULL);
    if (!rc) {
        spinlock_acquire(&registry_lock);
        memset(views, 0, sizeof(views));
        rc = install_views_locked(disk, pin, views, NULL);
        if (!rc) {
            disk->owner = file;
            disk->reinstall_esp = views[0];
            disk->reinstall_root = views[1];
            disk->reinstall_home = views[2];
            disk->reinstall_phase = SZPONT_BLK_RESERVE_REINSTALL;
        }
        spinlock_release(&registry_lock);
    }
    end_io(disk);
    return rc;
}

/* The mounted view pins the reservation and prevents phase changes. */
unsigned long block_fresh_mount(block_device_t *dev, uint8_t operation[16]) {
    block_device_t *disk = disk_of(dev);
    unsigned long phase = 0;
    spinlock_acquire(&registry_lock);
    if (dev->mounted && disk->fresh && (dev == disk->reinstall_root || dev == disk->reinstall_home) &&
        memcmp(disk->fresh_operation, (uint8_t[16]){0}, 16)) {
        memcpy(operation, disk->fresh_operation, 16);
        phase = disk->reinstall_phase;
    }
    spinlock_release(&registry_lock);
    return phase;
}

static int fresh_record_locked(block_device_t *disk, const struct szpont_blk_fresh *pin, unsigned long phase,
                               uint8_t operation[16]) {
    _Static_assert(sizeof(struct szpont_fresh_header) <= 512, "fresh header sector");
    struct szpont_fresh_header *h = kmalloc(disk->sector_size);
    if (!h) return -12;
    uint64_t lba = pin->map.esp.start_lba - SZPONT_REINSTALL_JOURNAL_BYTES / disk->sector_size;
    int rc = block_read_locked(disk, lba, 1, h);
    if (!rc) {
        struct szpont_blk_fresh identity = *pin;
        identity.map.generation = identity.map.write_generation = 0;
        bool preparing = h->phase == SZPONT_FRESH_PREPARING;
        bool copying = h->phase == SZPONT_FRESH_COPYING;
        bool committing = h->phase == SZPONT_FRESH_COMMITTING;
        bool need_copy = phase == SZPONT_BLK_FRESH_START || phase == SZPONT_BLK_FRESH_SEAL ||
                         phase == SZPONT_BLK_FRESH_RESUME;
        bool need_prepare = phase == SZPONT_BLK_FRESH_PREPARE || phase == SZPONT_BLK_FRESH_PUBLISH ||
                            (phase == SZPONT_BLK_FRESH_ESP && disk->reinstall_phase == SZPONT_BLK_FRESH_PREPARE);
        bool valid = need_prepare ? preparing : need_copy ? copying :
                     (phase == SZPONT_BLK_FRESH_RECLAIM || phase == SZPONT_BLK_FRESH_ESP) ? copying || committing : committing;
        if (!valid || memcmp(h->magic, SZPONT_FRESH_MAGIC, 8) || h->reserved ||
            !memcmp(h->operation, (uint8_t[16]){0}, 16) || memcmp(&identity, &h->identity, sizeof(identity))) rc = -22;
        else if (phase == SZPONT_BLK_FRESH_START || phase == SZPONT_BLK_FRESH_RECLAIM || phase == SZPONT_BLK_FRESH_PREPARE)
            memcpy(operation, h->operation, 16);
        else if (memcmp(h->operation, disk->fresh_operation, 16)) rc = -11;
    }
    memset(h, 0, disk->sector_size);
    kfree(h);
    return rc;
}

int block_fresh_transition(file_descriptor_t *file, unsigned long phase, const struct szpont_blk_fresh *pin) {
    block_device_t *disk = file_device(file);
    int rc = reservation_access(file, disk);
    if (rc) return rc;
    bool runtime = phase == SZPONT_BLK_RESERVE_RUNTIME || phase == SZPONT_BLK_RESERVE_RUNTIME_ESP;
    bool reclaim = phase == SZPONT_BLK_FRESH_RECLAIM || phase == SZPONT_BLK_FRESH_PREPARE || runtime;
    bool start = phase == SZPONT_BLK_FRESH_START;
    uint8_t operation[16] = {0};
    if ((file->flags & 3) != O_RDWR || !!pin != (phase == SZPONT_BLK_FRESH_DEPLOY || reclaim || start)) return -22;
    file_descriptor_t *owner = reclaim ? NULL : file;
    struct szpont_blk_fresh *copy = NULL;
    if (pin) {
        copy = kmalloc(sizeof(*copy));
        if (!copy) return -12;
        *copy = *pin;
    }
    block_device_t *views[3] = {0};
    begin_io(disk);
    spinlock_acquire(&registry_lock);
    unsigned long old = disk->reinstall_phase;
    if (reclaim) {
        if (disk->owner || old || !pin->map.generation || !pin->map.write_generation) rc = -16;
    } else if (disk->owner != file || !disk->layout_pid || !layout_owner(disk)) rc = -13;
    else if (pin) {
        if (old != SZPONT_BLK_RESCAN_RESERVED || pin->map.write_generation != disk->published_write) rc = -11;
    } else {
        pin = disk->fresh;
        if (!pin || !((old == SZPONT_BLK_FRESH_RECLAIM && (phase == SZPONT_BLK_FRESH_RESUME ||
                       phase == SZPONT_BLK_FRESH_ESP ||
                       phase == SZPONT_BLK_FRESH_COMMIT || phase == SZPONT_BLK_FRESH_FINAL)) ||
                      (old == SZPONT_BLK_FRESH_PREPARE && phase == SZPONT_BLK_FRESH_ESP) ||
                      ((old == SZPONT_BLK_FRESH_PREPARE || old == SZPONT_BLK_FRESH_ESP) &&
                       phase == SZPONT_BLK_FRESH_PUBLISH) ||
                      (old == SZPONT_BLK_FRESH_PUBLISH && phase == SZPONT_BLK_FRESH_RESUME) ||
                      (old == SZPONT_BLK_FRESH_DEPLOY && phase == SZPONT_BLK_FRESH_SEAL) ||
                      (old == SZPONT_BLK_FRESH_SEAL && phase == SZPONT_BLK_FRESH_COMMIT) ||
                      (old == SZPONT_BLK_FRESH_FINAL && phase == SZPONT_BLK_FRESH_CLEANUP) ||
                      ((old == SZPONT_BLK_FRESH_DEPLOY || old == SZPONT_BLK_FRESH_COMMIT) &&
                       phase == SZPONT_BLK_FRESH_FINAL))) rc = -22;
    }
    if (!rc) rc = install_views_locked(disk, &pin->map, views, owner);
    spinlock_release(&registry_lock);
    if (!rc) rc = binvalidate(disk);
    for (unsigned i = 0; !rc && i < 3 && views[i]; ++i) rc = binvalidate(views[i]);
    if (!rc) rc = partition_check_install_locked(disk, &pin->map, pin);
    if (!rc && runtime) {
        /* The private Ext2 replay tag is scoped to this root. Never adopt
         * a fresh/reinstall transaction, including a partially cleared one. */
        uint8_t *record = kmalloc(SZPONT_REINSTALL_JOURNAL_BYTES);
        if (!record) rc = -12;
        else {
            size_t sectors = SZPONT_REINSTALL_JOURNAL_BYTES / disk->sector_size;
            rc = block_read_locked(disk, pin->map.esp.start_lba - sectors, sectors, record);
            for (size_t i = 0; !rc && i < SZPONT_REINSTALL_JOURNAL_BYTES; ++i)
                if (record[i]) rc = -11;
            kfree(record);
            memcpy(operation, pin->root_uuid, sizeof(operation));
        }
    } else if (!rc && phase != SZPONT_BLK_FRESH_DEPLOY && phase != SZPONT_BLK_FRESH_FINAL)
        rc = fresh_record_locked(disk, pin, phase, operation);
    if (!rc) {
        spinlock_acquire(&registry_lock);
        memset(views, 0, sizeof(views));
        rc = install_views_locked(disk, &pin->map, views, owner);
        if (!rc) {
            if (copy) {
                disk->owner = file;
                disk->layout_pid = sched_get_current_process()->pid;
                disk->fresh = copy;
                memcpy(disk->fresh_operation, operation, 16);
                copy = NULL;
                disk->reinstall_esp = views[0];
                disk->reinstall_root = views[1];
                disk->reinstall_home = views[2];
            }
            disk->reinstall_phase = start || phase == SZPONT_BLK_FRESH_RESUME ? SZPONT_BLK_FRESH_DEPLOY : phase;
        }
        spinlock_release(&registry_lock);
    }
    end_io(disk);
    kfree(copy);
    return rc;
}

int block_reinstall_transition(file_descriptor_t *file, unsigned long phase) {
    block_device_t *disk = file_device(file);
    int rc = reservation_access(file, disk);
    if (rc) return rc;
    begin_io(disk);
    spinlock_acquire(&registry_lock);
    unsigned long old = disk->reinstall_phase;
    if (disk->owner != file || !layout_owner(disk) || !old || disk->partition_table != PARTITION_GPT) rc = -13;
    else if (mounted_range(disk, 0, disk->sector_count * disk->sector_size)) rc = -16;
    else if ((old == SZPONT_BLK_RESERVE_RUNTIME_ESP && phase == SZPONT_BLK_REINSTALL_ESP) ||
             (old == SZPONT_BLK_RESERVE_REINSTALL &&
              (phase == SZPONT_BLK_REINSTALL_FORMAT || phase == SZPONT_BLK_REINSTALL_FINAL)) ||
             (old == SZPONT_BLK_REINSTALL_FORMAT && phase == SZPONT_BLK_REINSTALL_DEPLOY) ||
             (old == SZPONT_BLK_REINSTALL_DEPLOY && phase == SZPONT_BLK_REINSTALL_FINAL) ||
             (old == SZPONT_BLK_REINSTALL_FINAL &&
              (phase == SZPONT_BLK_REINSTALL_CLEANUP || phase == SZPONT_BLK_REINSTALL_ESP)))
        disk->reinstall_phase = phase;
    else rc = -22;
    spinlock_release(&registry_lock);
    end_io(disk);
    return rc;
}

void block_release_reservation(file_descriptor_t *file) {
    block_device_t *disk = file_device(file);
    if (!disk || disk->parent) return;
    struct szpont_blk_fresh *fresh = NULL;
    spinlock_acquire(&registry_lock);
    if (disk->owner == file) {
        fresh = disk->fresh;
        disk->fresh = NULL;
        memset(disk->fresh_operation, 0, sizeof(disk->fresh_operation));
        disk->layout_pid = 0;
        disk->published_write = 0;
        disk->owner = NULL;
        disk->repair_esp = NULL;
        disk->reinstall_phase = 0;
        disk->reinstall_root = disk->reinstall_home = disk->reinstall_esp = NULL;
        disk->reserved_slots = 0;
        disk->replace_map = false;
    }
    spinlock_release(&registry_lock);
    kfree(fresh);
}

static int transfer(block_device_t *dev, uint64_t lba, uint32_t count, uint8_t *buf, bool writing) {
    if (dev->retired_at) return -19;
    if (!buf || lba > dev->sector_count || count > dev->sector_count - lba) return -22;
    if (writing && dev->read_only) return -30;
    if (writing && stale_partition(dev)) return -30;
    bool raw_write = writing && !dev->parent;
    lba += dev->start_lba;
    dev = disk_of(dev);
    while (count) {
        uint32_t n = MIN(count, dev->max_sectors);
        if (raw_write && (lba < dev->data_begin || lba + n > dev->data_end)) {
            /* Do not strand a mounted child's writeback. The hardware slot
             * excludes new mounts until the entire request completes. */
            spinlock_acquire(&registry_lock);
            bool child_mounted = !dev->mounted && mounted_range(dev, 0, dev->sector_count * dev->sector_size);
            spinlock_release(&registry_lock);
            if (child_mounted) return -16;
            /* A failed command may already have changed some sectors. */
            __atomic_store_n(&dev->partition_table, PARTITION_STALE, __ATOMIC_RELEASE);
        }
        /* Count even failed commands: a prefix may have reached the medium. */
        if (writing) __atomic_add_fetch(&dev->write_generation, 1, __ATOMIC_RELEASE);
        int rc = writing ? dev->write_blocks(dev, lba, n, buf) : dev->read_blocks(dev, lba, n, buf);
        if (rc) return rc == -1 ? -5 : rc;
        count -= n;
        lba += n;
        buf += n * dev->sector_size;
    }
    return 0;
}

int block_read_locked(block_device_t *dev, uint64_t lba, uint32_t count, void *buffer) {
    return transfer(dev, lba, count, buffer, false);
}

int block_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buffer) {
    if (!dev) return -19;
    begin_io(dev);
    int rc = block_read_locked(dev, lba, count, buffer);
    end_io(dev);
    return rc;
}

static int write_sectors(block_device_t *dev, uint64_t lba, uint32_t count, const void *buffer, bool writeback) {
    if (!dev) return -19;
    if (lba > dev->sector_count || count > dev->sector_count - lba) return -22;
    begin_io(dev);
    /* Writeback may write its own mounted view, never a mounted alias. */
    spinlock_acquire(&registry_lock);
    block_device_t *disk = disk_of(dev);
    bool private_write = writeback && install_writable(disk, dev) && dev->mounted && dev->mount_writable;
    bool busy = (disk->owner && !private_write) || (dev->mounted && !dev->mount_writable) ||
                (!dev->mounted && mounted_range(dev, lba * dev->sector_size, (uint64_t)count * dev->sector_size));
    spinlock_release(&registry_lock);
    int rc = busy ? -16 : transfer(dev, lba, count, (uint8_t *)buffer, true);
    if (!rc && private_write && disk->fresh) disk->fresh->map.write_generation = disk->write_generation;
    end_io(dev);
    return rc;
}

int block_write(block_device_t *dev, uint64_t lba, uint32_t count, const void *buffer) {
    return write_sectors(dev, lba, count, buffer, false);
}

int block_writeback(block_device_t *dev, uint64_t lba, uint32_t count, const void *buffer) {
    return write_sectors(dev, lba, count, buffer, true);
}

int block_flush(block_device_t *dev) {
    if (!dev) return -19;
    dev = disk_of(dev);
    if (dev->read_only || !dev->flush) return 0; /* synchronous, uncached devices */
    begin_io(dev);
    int rc = dev->flush(dev);
    end_io(dev);
    if (rc) klog_error("BlockDev: flush callback for %s returned %d", dev->name, rc);
    return rc;
}

static bool inside(uint64_t start, size_t size, uint64_t first, uint64_t end) {
    return start >= first && start < end && size <= end - start;
}

/* Check physical bytes before any splitting or sector read-modify-write.
 * GPT bounds are sector aligned, so every touched sector is also contained. */
static int check_raw_write(block_device_t *dev, file_descriptor_t *file, off_t offset, size_t size) {
    if (!dev || offset < 0) return -22;
    uint64_t capacity = dev->sector_count * dev->sector_size;
    if ((uint64_t)offset >= capacity || size > capacity - offset) return -28;
    block_device_t *disk = disk_of(dev);
    spinlock_acquire(&registry_lock);
    const block_device_t *esp = disk->repair_esp;
    int rc = 0;
    if ((disk->owner && disk->owner != file) || mounted_range(dev, offset, size)) rc = -16;
    else if (disk->layout_pid && !layout_owner(disk)) rc = -13;
    else if (disk->reinstall_phase == SZPONT_BLK_REINSTALL_ESP || disk->reinstall_phase == SZPONT_BLK_FRESH_ESP) {
        uint64_t first = disk->reinstall_esp->start_lba * disk->sector_size;
        uint64_t end = first + disk->reinstall_esp->sector_count * disk->sector_size;
        if (!file || dev != disk || !inside(offset, size, first, end)) rc = -13;
    } else if (disk->layout_pid && disk->reinstall_phase) {
        bool seal = disk->reinstall_phase == SZPONT_BLK_FRESH_SEAL || disk->reinstall_phase == SZPONT_BLK_FRESH_PUBLISH;
        bool clear = disk->reinstall_phase == SZPONT_BLK_FRESH_CLEANUP;
        if (!disk->fresh || dev != disk || (!seal && !clear) ||
            offset != (off_t)(disk->reinstall_esp->start_lba * disk->sector_size - SZPONT_REINSTALL_JOURNAL_BYTES) ||
            size != (seal ? disk->sector_size : 4096)) rc = -13;
    }
    else if (disk->reinstall_phase) {
        uint64_t first = disk->reinstall_esp->start_lba * disk->sector_size;
        uint64_t root = disk->reinstall_root->start_lba * disk->sector_size;
        uint64_t home = disk->reinstall_home->start_lba * disk->sector_size;
        bool format = disk->reinstall_phase == SZPONT_BLK_REINSTALL_FORMAT;
        bool journal = !(offset % disk->sector_size) && !(size % disk->sector_size) &&
                       inside(offset, size, first - SZPONT_REINSTALL_JOURNAL_BYTES, first);
        bool allowed = (journal && (format || disk->reinstall_phase == SZPONT_BLK_REINSTALL_CLEANUP)) ||
                       (format && (inside(offset, size, first, root) || inside(offset, size, root, home)));
        if (dev != disk || !file || !allowed) rc = -13;
    } else if (esp) {
        uint64_t start = dev->start_lba * dev->sector_size + offset;
        uint64_t first = esp->start_lba * disk->sector_size;
        uint64_t end = first + esp->sector_count * disk->sector_size;
        if (start < first || start >= end || size > end - start) rc = -13;
    }
    spinlock_release(&registry_lock);
    return rc;
}

int block_file_write_begin(file_descriptor_t *file, off_t offset, size_t size) {
    block_device_t *dev = file_device(file);
    if (!dev) return -19;
    if ((file->flags & 3) == O_RDONLY) return -9;
    begin_io(dev);
    int rc = check_raw_write(dev, file, offset, size);
    if (rc) end_io(dev);
    return rc;
}

void block_file_write_end(file_descriptor_t *file) {
    end_io(file->node->device_data);
}

static ssize_t byte_io(block_device_t *dev, off_t offset, size_t size, uint8_t *buf, bool writing,
                       file_descriptor_t *file) {
    if (!dev || !buf || offset < 0) return -22;
    if (!size) return 0;
    if (writing && dev->read_only) return -30;
    const size_t sector = dev->sector_size;
    uint64_t capacity = dev->sector_count * sector;
    if ((uint64_t)offset >= capacity) return writing ? -28 : 0;
    if (writing && size > capacity - offset) return -28;
    size = MIN(size, capacity - offset);
    uint8_t *scratch = NULL;
    if ((offset % sector) || (size % sector)) {
        scratch = kmalloc(sector);
        if (!scratch) return -12;
    }
    /* A file writer already holds the slot for the entire staged request. */
    if (!file) begin_io(dev);
    size_t done = 0;
    int rc = 0;
    if (writing) {
        rc = check_raw_write(dev, file, offset, size);
        if (!rc && (dev->reinstall_phase == SZPONT_BLK_FRESH_SEAL ||
                    dev->reinstall_phase == SZPONT_BLK_FRESH_PUBLISH)) {
            bool publish = dev->reinstall_phase == SZPONT_BLK_FRESH_PUBLISH;
            /* Only the checksum and phase may change, once. */
            struct szpont_fresh_header *h = kmalloc(sector);
            if (!h) rc = -12;
            else {
                rc = block_read_locked(dev, offset / sector, 1, h);
                if (!rc && h->phase != (publish ? SZPONT_FRESH_PREPARING : SZPONT_FRESH_COPYING)) rc = -13;
                if (!rc) {
                    h->phase = publish ? SZPONT_FRESH_COPYING : SZPONT_FRESH_COMMITTING;
                    memcpy(h->checksum, buf, 32);
                    if (memcmp(h, buf, sector)) rc = -13;
                }
                memset(h, 0, sector);
                kfree(h);
            }
        }
        if (!rc && dev->reinstall_phase == SZPONT_BLK_FRESH_CLEANUP) {
            for (size_t i = 0; i < size; ++i) if (buf[i]) { rc = -13; break; }
        }
        if (rc) {
            if (!file) end_io(dev);
            kfree(scratch);
            return rc;
        }
    }
    while (done < size) {
        uint64_t lba = (offset + done) / sector;
        size_t skip = (offset + done) % sector;
        size_t bytes = MIN(size - done, sector - skip);
        if (bytes == sector) {
            uint32_t n = MIN((size - done) / sector, dev->max_sectors);
            bytes = n * sector;
            rc = transfer(dev, lba, n, buf + done, writing);
        } else {
            rc = transfer(dev, lba, 1, scratch, false);
            if (rc) break;
            if (writing) {
                memcpy(scratch + skip, buf + done, bytes);
                rc = transfer(dev, lba, 1, scratch, true);
            } else {
                memcpy(buf + done, scratch + skip, bytes);
            }
        }
        if (rc) break;
        done += bytes;
    }
    if (writing && done && dev->fresh) dev->fresh->map.write_generation = dev->write_generation;
    if (!file) end_io(dev);
    kfree(scratch);
    return done ? (ssize_t)done : rc;
}

ssize_t block_read_bytes(block_device_t *dev, off_t offset, size_t size, void *buf) {
    return byte_io(dev, offset, size, buf, false, NULL);
}

ssize_t block_write_bytes(block_device_t *dev, off_t offset, size_t size, const void *buf) {
    return byte_io(dev, offset, size, (uint8_t *)buf, true, NULL);
}

ssize_t block_file_write_locked(file_descriptor_t *file, off_t offset, size_t size, const void *buf) {
    return byte_io(file_device(file), offset, size, (uint8_t *)buf, true, file);
}

ssize_t block_file_write(file_descriptor_t *file, off_t offset, size_t size, const void *buf) {
    if (!size) return 0;
    int rc = block_file_write_begin(file, offset, size);
    if (rc) return rc;
    ssize_t result = block_file_write_locked(file, offset, size, buf);
    block_file_write_end(file);
    return result;
}
