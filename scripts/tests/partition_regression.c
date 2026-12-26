/* Hosted production block/partition/waitqueue code. POSIX files replace the
 * disk controller, and condition variables provide scheduler blocking. */
#define _POSIX_C_SOURCE 200809L
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "userland/lib/libszpontinstall/install_gpt_io.h"
#include "userland/lib/libszpontinstall/install_fat32.h"
#include "userland/lib/libszpontinstall/install_ext2.h"
#include "userland/lib/libszpontinstall/install_deploy.h"
#include "userland/lib/libszpontinstall/install_engine.h"
#include <kernel/spinlock.h>
/* Host threads have no interrupt flag. Keep the real waitqueue locking. */
#define spinlock_acquire_irqsave(lock, flags) do { *(flags) = 0; spinlock_acquire(lock); } while (0)
#define spinlock_release_irqrestore(lock, flags) do { (void)(flags); spinlock_release(lock); } while (0)
#define sched_yield kernel_sched_yield
#include "kernel/src/drivers/block.c"
#include "kernel/src/fs/fdtable.c"
#include "kernel/src/drivers/partition.c"
#include "kernel/src/sched/waitqueue.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)

static unsigned allocation, fail_alloc, released;
static uint64_t fail_lba = UINT64_MAX;
static bool fail_registration;
void *kmalloc(size_t n) { return ++allocation == fail_alloc ? NULL : malloc(n); }
void *kcalloc(size_t n, size_t size) { return ++allocation == fail_alloc ? NULL : calloc(n, size); }
void kfree(void *p) { if (p) ++released; free(p); }
int ksnprintf(char *out, size_t size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(out, size, fmt, args);
    va_end(args);
    return n;
}
void klog(log_level_t level, const char *fmt, ...) {
    (void)level;
    va_list args;
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
}

static vfs_node_t published[BLOCK_MAX_DEVICES];
static size_t published_count, publication_attempts;
static block_device_t *register_during_prepare;

static int check_publication(block_device_t *dev) {
    CHECK(!dev->mounted && !dev->owner && !dev->busy);
    CHECK(dev->partition_table == PARTITION_INCOMPLETE && list_is_empty(&dev->available.waiters));
    CHECK(block_device_get_count() == published_count && !block_device_get(dev->name));
    if (fail_registration && dev->partition == 2) return -28;
    if (published_count == BLOCK_MAX_DEVICES) return -28;
    for (size_t i = 0; i < published_count; ++i)
        if (!strcmp(published[i].name, dev->name)) return -17;
    return 0;
}

static void fill_node(vfs_node_t *node, block_device_t *dev) {
    strcpy(node->name, dev->name);
    node->flags = VFS_TYPE_BLOCKDEVICE;
    node->length = dev->sector_count * dev->sector_size;
    node->device_data = dev;
}

int devfs_register_block_device(block_device_t *dev) {
    ++publication_attempts;
    int rc = check_publication(dev);
    if (rc) return rc;
    fill_node(&published[published_count++], dev);
    return 0;
}

int devfs_prepare_block_node(block_device_t *dev, vfs_node_t **out) {
    *out = kcalloc(1, sizeof(**out));
    if (!*out) return -ENOMEM;
    fill_node(*out, dev);
    if (register_during_prepare) {
        CHECK(!block_device_register(register_during_prepare));
        register_during_prepare = NULL;
    }
    return 0;
}

void devfs_discard_block_node(vfs_node_t *node) { kfree(node); }

int devfs_validate_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace) {
    CHECK(!replace);
    ++publication_attempts;
    CHECK(count && count <= BLOCK_MAX_DEVICES - published_count);
    for (size_t i = 0; i < count; ++i) {
        int rc = check_publication(nodes[i]->device_data);
        if (rc) return rc;
    }
    return 0;
}

void devfs_attach_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace) {
    CHECK(!replace);
    for (size_t i = 0; i < count; ++i) {
        published[published_count++] = *nodes[i];
        kfree(nodes[i]);
        nodes[i] = NULL;
    }
}

/* Boot must never touch SysFS. */
int sysfs_prepare_block_tree(block_device_t *dev, vfs_node_t **out) { (void)dev; (void)out; abort(); }
void sysfs_discard_block_tree(vfs_node_t *tree) { (void)tree; abort(); }
int sysfs_validate_block_trees_locked(vfs_node_t **trees, size_t n, const block_device_t *replace) {
    (void)trees; (void)n; (void)replace; abort();
}
void sysfs_attach_block_trees_locked(vfs_node_t **trees, size_t n, const block_device_t *replace) {
    (void)trees; (void)n; (void)replace; abort();
}

typedef struct {
    thread_t kernel;
    pthread_mutex_t lock;
    pthread_cond_t wake;
    bool initialized;
} host_thread_t;
static _Thread_local host_thread_t current;
static pthread_mutex_t gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t gate_wake = PTHREAD_COND_INITIALIZER;
static unsigned sleepers;

thread_t *sched_get_current_thread(void) {
    if (!current.initialized) {
        CHECK(!pthread_mutex_init(&current.lock, NULL));
        CHECK(!pthread_cond_init(&current.wake, NULL));
        current.initialized = true;
    }
    return &current.kernel;
}
void sched_unblock_thread(thread_t *thread) {
    host_thread_t *host = (host_thread_t *)thread;
    CHECK(!pthread_mutex_lock(&host->lock));
    CHECK(!pthread_cond_signal(&host->wake));
    CHECK(!pthread_mutex_unlock(&host->lock));
}
bool sched_block_on_waitq_timeout(volatile bool *woken, uint64_t ms, bool timed) {
    host_thread_t *host = (host_thread_t *)sched_get_current_thread();
    struct timespec deadline;
    CHECK(!clock_gettime(CLOCK_REALTIME, &deadline));
    deadline.tv_sec += ms / 1000;
    deadline.tv_nsec += (ms % 1000) * 1000000;
    deadline.tv_sec += deadline.tv_nsec / 1000000000;
    deadline.tv_nsec %= 1000000000;
    CHECK(!pthread_mutex_lock(&host->lock));
    CHECK(!pthread_mutex_lock(&gate));
    ++sleepers;
    CHECK(!pthread_cond_broadcast(&gate_wake));
    CHECK(!pthread_mutex_unlock(&gate));
    while (!__atomic_load_n(woken, __ATOMIC_ACQUIRE)) {
        int rc = timed ? pthread_cond_timedwait(&host->wake, &host->lock, &deadline)
                       : pthread_cond_wait(&host->wake, &host->lock);
        if (rc == ETIMEDOUT) break;
        CHECK(!rc);
    }
    bool ready = __atomic_load_n(woken, __ATOMIC_ACQUIRE);
    CHECK(!pthread_mutex_unlock(&host->lock));
    return ready;
}

static int disk_fd;
static bool fail_after_sector;
static bool delay_write, write_entered, release_write;
static int file_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buf) {
    if (lba <= fail_lba && fail_lba - lba < count) return -5;
    size_t length = count * dev->sector_size;
    return pread(disk_fd, buf, length, lba * dev->sector_size) == (ssize_t)length ? 0 : -5;
}
static int file_write(block_device_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    CHECK(!pthread_mutex_lock(&gate));
    if (delay_write) {
        write_entered = true;
        CHECK(!pthread_cond_broadcast(&gate_wake));
        while (!release_write) CHECK(!pthread_cond_wait(&gate_wake, &gate));
    }
    CHECK(!pthread_mutex_unlock(&gate));
    size_t length = count * dev->sector_size;
    if (fail_after_sector) {
        CHECK(count > 1 && block_partition_status(dev) == PARTITION_STALE);
        CHECK(pwrite(disk_fd, buf, dev->sector_size, lba * dev->sector_size) == (ssize_t)dev->sector_size);
        fail_after_sector = false;
        return -EIO;
    }
    return pwrite(disk_fd, buf, length, lba * dev->sector_size) == (ssize_t)length ? 0 : -5;
}
static int file_flush(block_device_t *dev) {
    (void)dev;
    return fsync(disk_fd) ? -5 : 0;
}

static block_device_t *mount_target;
static bool mount_claimed;
static int reserve_result;
static process_t opener;
static unsigned char original[4096];
static void *writer(void *arg) {
    block_device_t *disk = arg;
    CHECK(block_write_bytes(disk, mount_target->start_lba * disk->sector_size, disk->sector_size, original) == (ssize_t)disk->sector_size);
    return NULL;
}
static void *mounter(void *arg) {
    (void)arg;
    mount_claimed = block_claim_mount(mount_target);
    return NULL;
}

static void *reserver(void *arg) {
    (void)arg;
    file_descriptor_t *pin = fd_get(&opener, 3);
    CHECK(pin);
    reserve_result = block_reserve(pin);
    return pin; /* Transfer the syscall reference to the joining thread. */
}

static void wait_for_sleepers(unsigned count) {
    CHECK(!pthread_mutex_lock(&gate));
    while (sleepers < count) CHECK(!pthread_cond_wait(&gate_wake, &gate));
    CHECK(!pthread_mutex_unlock(&gate));
}

/* Queue both claimants behind a paused physical write in both FIFO orders.
 * Close and reuse the descriptor while the reservation syscall sleeps. */
static void reservation_race(block_device_t *disk, bool mount_first) {
    file_descriptor_t owner = {.node = published, .flags = O_RDWR, .refcount = 1};
    file_descriptor_t replacement = {.node = published, .flags = O_WRONLY, .refcount = 1};
    opener.fds[3] = &owner;
    delay_write = true;
    sleepers = 0;
    write_entered = release_write = false;
    pthread_t writing, mounting, reserving;
    CHECK(!pthread_create(&writing, NULL, writer, disk));
    CHECK(!pthread_mutex_lock(&gate));
    while (!write_entered) CHECK(!pthread_cond_wait(&gate_wake, &gate));
    CHECK(!pthread_mutex_unlock(&gate));
    if (mount_first) CHECK(!pthread_create(&mounting, NULL, mounter, NULL));
    else CHECK(!pthread_create(&reserving, NULL, reserver, NULL));
    wait_for_sleepers(1);
    if (mount_first) CHECK(!pthread_create(&reserving, NULL, reserver, NULL));
    else CHECK(!pthread_create(&mounting, NULL, mounter, NULL));
    wait_for_sleepers(2);
    CHECK(!block_is_mounted(disk) && !disk->owner);
    CHECK(fd_take(&opener, 3) == &owner);
    CHECK(__atomic_sub_fetch(&owner.refcount, 1, __ATOMIC_ACQ_REL) == 1);
    opener.fds[3] = &replacement;
    CHECK(!pthread_mutex_lock(&gate));
    release_write = true;
    CHECK(!pthread_cond_broadcast(&gate_wake));
    CHECK(!pthread_mutex_unlock(&gate));
    void *pin;
    CHECK(!pthread_join(writing, NULL) && !pthread_join(mounting, NULL) && !pthread_join(reserving, &pin));
    CHECK(pin == &owner && mount_claimed == mount_first && reserve_result == (mount_first ? -16 : 0));
    off_t base = mount_target->start_lba * disk->sector_size;
    CHECK(block_file_write(&replacement, base, 1, original) == -16);
    CHECK(block_reserve(&replacement) == -16);
    struct szpont_blk_reserved_info info;
    CHECK(block_get_reserved_info(&replacement, &info) == -EACCES);
    CHECK(block_get_reserved_info(pin, &info) == (mount_first ? -EACCES : 0));
    if (mount_first) {
        CHECK(block_write_bytes(disk, base, 1, original) == -16);
        block_release_mount(mount_target);
    } else {
        CHECK(!block_claim_mount(disk) && !block_claim_mount(mount_target));
        CHECK(block_write(mount_target, 0, 1, original) == -16);
        CHECK(block_write_bytes(disk, 0, 1, original) == -16);
        CHECK(block_file_write(pin, base, 1, original) == 1);
    }
    CHECK(__atomic_sub_fetch(&owner.refcount, 1, __ATOMIC_ACQ_REL) == 0);
    block_release_reservation(pin);
    CHECK(!block_reserve(&replacement));
    block_release_reservation(fd_take(&opener, 3));
}

static void stale_layout(block_device_t *disk, block_device_t *part, const char *target) {
    file_descriptor_t owner = {.node = published, .flags = O_RDWR};
    size_t sector = disk->sector_size;
    uint8_t buf[2 * 4096];
    uint64_t lba = 0;
    if (!strcmp(target, "primary") || !strcmp(target, "driver-error")) lba = 1;
    else if (!strcmp(target, "entries")) lba = 2;
    else if (!strcmp(target, "backup-entries")) lba = disk->sector_count - 2;
    else if (!strcmp(target, "backup")) lba = disk->sector_count - 1;
    else CHECK(!strcmp(target, "pmbr") || !strcmp(target, "partial"));

    CHECK(block_partition_status(disk) == PARTITION_GPT);
    CHECK(!block_read(disk, lba, 1, buf));
    CHECK(block_claim_mount(part));
    CHECK(block_write(disk, lba, 1, buf) == -EBUSY);
    block_release_mount(part);
    CHECK(block_partition_status(disk) == PARTITION_GPT);
    /* Rewrite identical bytes to preserve the fixture. Even a short write
     * before a failed read-modify-write must invalidate the boot snapshot. */
    if (!strcmp(target, "driver-error")) {
        CHECK(!block_read(disk, lba + 1, 1, buf + sector));
        fail_after_sector = true;
        CHECK(block_write(disk, lba, 2, buf) == -EIO);
        CHECK(!fail_after_sector);
    } else if (!strcmp(target, "partial")) {
        CHECK(!block_reserve(&owner));
        fail_lba = 1;
        CHECK(block_file_write(&owner, 0, sector + 1, buf) == (ssize_t)sector);
        fail_lba = UINT64_MAX;
        block_release_reservation(&owner);
    } else if (lba == 0) {
        CHECK(block_write_bytes(disk, 446, 1, buf + 446) == 1);
    } else {
        CHECK(!block_write(disk, lba, 1, buf));
    }
}

static void reject_registration(block_device_t *dev, int error) {
    block_device_t *before[BLOCK_MAX_DEVICES];
    size_t count = block_device_get_count(), attempts = publication_attempts;
    for (size_t i = 0; i < count; ++i) before[i] = block_device_get_by_index(i);
    CHECK(block_device_register(dev) == error);
    CHECK(publication_attempts == attempts + (fail_registration ? 1 : 0));
    CHECK(block_device_get_count() == count && published_count == count);
    for (size_t i = 0; i < count; ++i) {
        CHECK(block_device_get_by_index(i) == before[i] && published[i].device_data == before[i]);
        CHECK(block_device_get(published[i].name) == before[i]);
    }
}

static void registration_cases(void) {
    block_device_init();
    file_descriptor_t owner = {0};
    block_device_t disk = {.name = "ro", .sector_size = 4096, .sector_count = 100, .max_sectors = 7,
                           .read_blocks = file_read, .mounted = true, .busy = true, .owner = &owner,
                           .partition_table = PARTITION_STALE};
    CHECK(!block_device_register(&disk) && disk.read_only);
    block_device_t part = {.name = "ro1", .parent = &disk, .partition = 1, .start_lba = 10,
                           .sector_count = 90, .sector_size = 512, .max_sectors = 1};
    CHECK(!block_device_register(&part) && part.read_only);
    CHECK(part.sector_size == disk.sector_size && part.max_sectors == disk.max_sectors);
    CHECK(published[1].length == 90 * disk.sector_size && block_device_get("ro1") == &part);

    const block_device_t valid = {.name = "rw", .sector_size = 512, .sector_count = 100,
                                  .max_sectors = 3, .read_blocks = file_read, .write_blocks = file_write};
    reject_registration(NULL, -EINVAL);
    block_device_t bad = valid;
    bad.name[0] = 0;
    reject_registration(&bad, -EINVAL);
    memset(bad.name, 'x', sizeof(bad.name));
    reject_registration(&bad, -EINVAL);
    bad = valid;
    bad.read_blocks = NULL;
    reject_registration(&bad, -EINVAL);
    bad = valid;
    bad.start_lba = 1;
    reject_registration(&bad, -EINVAL);
    bad = valid;
    bad.max_sectors = 0;
    reject_registration(&bad, -EINVAL);
    bad = valid;
    bad.sector_size = 768;
    reject_registration(&bad, -EINVAL);
    bad = valid;
    bad.sector_count = 0;
    reject_registration(&bad, -EINVAL);
    bad.sector_count = INT64_MAX / bad.sector_size + 1;
    reject_registration(&bad, -EINVAL);

    block_device_t child = {.name = "ro2", .parent = &part, .partition = 2, .start_lba = 1, .sector_count = 1};
    reject_registration(&child, -EINVAL);
    child.parent = &disk;
    child.start_lba = disk.sector_count;
    reject_registration(&child, -EINVAL);
    child.start_lba--;
    child.sector_count = 2;
    reject_registration(&child, -EINVAL);
    child.sector_count = 1;
    fail_registration = true;
    reject_registration(&child, -ENOSPC);
    fail_registration = false;
    CHECK(!block_device_register(&child) && block_device_get("ro2") == &child);

    bad = valid;
    strcpy(bad.name, disk.name);
    reject_registration(&bad, -EEXIST);
    block_device_t extra[BLOCK_MAX_DEVICES];
    for (size_t i = 3; i < BLOCK_MAX_DEVICES; ++i) {
        extra[i] = valid;
        snprintf(extra[i].name, sizeof(extra[i].name), "disk%zu", i);
        CHECK(!block_device_register(&extra[i]) && !extra[i].read_only);
    }
    CHECK(block_device_get_count() == BLOCK_MAX_DEVICES);
    reject_registration(&bad, -EEXIST); /* Name conflict takes precedence over capacity. */
    bad = valid;
    reject_registration(&bad, -ENOSPC);
}

static int preflight_partitions(block_device_t *disk, partition_result_t *result) {
    int rc = select_partitions(disk, result);
    return rc ? rc : block_preflight_partitions(disk, result->parts, result->count);
}

static void batch_cases(void) {
    block_device_init();
    block_device_t disk = {.name = "disk0", .sector_size = 4096, .sector_count = 100,
                           .max_sectors = 7, .read_blocks = file_read};
    block_device_t other = {.name = "disk0p12", .sector_size = 512, .sector_count = 100,
                            .max_sectors = 3, .read_blocks = file_read, .write_blocks = file_write};
    CHECK(!block_device_register(&disk) && !block_device_register(&other));
    CHECK(block_claim_mount(&disk));
    file_descriptor_t owner = {.node = &published[1], .flags = O_RDWR};
    CHECK(!block_reserve(&owner));

    block_device_t parts[2] = {
        {.parent = &disk, .partition = 1, .start_lba = 1, .sector_count = 10},
        {.parent = &disk, .partition = 11, .start_lba = 90, .sector_count = 10},
    };
    partition_result_t result = {.parts = parts, .capacity = 2, .count = 2, .status = PARTITION_GPT};
    CHECK(!preflight_partitions(&disk, &result));
    CHECK(!strcmp(parts[0].name, "disk0p1") && !strcmp(parts[1].name, "disk0p11"));
    CHECK(parts[1].read_only && parts[1].sector_size == 4096 && parts[1].max_sectors == 7);
    CHECK(!block_preflight_partitions(&disk, NULL, 0));
    CHECK(block_preflight_partitions(&disk, NULL, 1) == -EINVAL);
    CHECK(block_preflight_partitions(&disk, parts, BLOCK_MAX_DEVICES + 1) == -ENOSPC);
    block_device_t valid = parts[1], detached = disk;
    parts[1].parent = &detached;
    CHECK(block_preflight_partitions(&detached, parts + 1, 1) == -ENODEV);
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EINVAL);
    parts[1].parent = &other;
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EINVAL);
    parts[1] = valid;
    parts[1].sector_count++;
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EINVAL);
    parts[1] = valid;
    memset(parts[1].name, 'x', sizeof(parts[1].name));
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EINVAL);
    strcpy(parts[1].name, parts[0].name);
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EEXIST);
    parts[1] = valid;
    parts[1].partition = 1;
    CHECK(block_preflight_partitions(&disk, parts, 2) == -EEXIST);
    parts[1].partition = 12; /* Only the last generated name conflicts. */
    CHECK(preflight_partitions(&disk, &result) == -EEXIST);
    register_partitions(&disk, &result);
    CHECK(result.status == PARTITION_INCOMPLETE && !block_device_get("disk0p1"));
    CHECK(!allocation && publication_attempts == 2 && published_count == 2 && block_device_get_count() == 2);
    CHECK(block_device_get_by_index(0) == &disk && published[0].device_data == &disk && disk.mounted);
    CHECK(block_device_get_by_index(1) == &other && published[1].device_data == &other && other.owner == &owner);
    CHECK(!parts[0].available.waiters.next && !parts[1].available.waiters.next);

    block_device_t long_disk = {.sector_size = 512, .sector_count = 100, .max_sectors = 1,
                                .read_blocks = file_read};
    memset(long_disk.name, 'x', sizeof(long_disk.name) - 2);
    CHECK(!block_device_register(&long_disk));
    parts[0].parent = parts[1].parent = &long_disk;
    result.status = PARTITION_GPT;
    CHECK(preflight_partitions(&long_disk, &result) == -ENAMETOOLONG);
    CHECK(strlen(parts[0].name) == BLOCK_DEV_NAME_LEN - 1);
    register_partitions(&long_disk, &result);
    CHECK(result.status == PARTITION_INCOMPLETE && !allocation && publication_attempts == 3);
    parts[0].parent = &disk;

    block_device_t extra[BLOCK_MAX_DEVICES];
    for (size_t i = 3; i < BLOCK_MAX_DEVICES - 1; ++i) {
        extra[i] = (block_device_t){.sector_size = 512, .sector_count = 100, .max_sectors = 1,
                                    .read_blocks = file_read};
        snprintf(extra[i].name, sizeof(extra[i].name), "extra%zu", i);
        if (i == BLOCK_MAX_DEVICES - 2) register_during_prepare = &extra[i];
        else CHECK(!block_device_register(&extra[i]));
    }
    parts[1] = valid;
    result.status = PARTITION_GPT;
    /* A competing registration takes one of the last two slots after preflight. */
    CHECK(block_register_partitions(&disk, parts, 2) == -ENOSPC);
    CHECK(!register_during_prepare && published_count == BLOCK_MAX_DEVICES - 1);
    CHECK(block_device_get_count() == published_count && allocation == released);
    unsigned before = allocation;
    CHECK(preflight_partitions(&disk, &result) == -ENOSPC);
    register_partitions(&disk, &result);
    CHECK(allocation == before && publication_attempts == BLOCK_MAX_DEVICES - 1);
    /* One free slot is enough for a sparse primary plus an extended container. */
    parts[0].partition = 0;
    parts[1].partition = 4;
    result.status = PARTITION_MBR;
    register_partitions(&disk, &result);
    block_device_t *child = block_device_get("disk0p4");
    CHECK(child && child->partition == 4 && result.status == PARTITION_INCOMPLETE);
    strcpy(parts[0].name, "alias");
    CHECK(block_preflight_partitions(&disk, parts, 1) == -EEXIST);
    kfree(child);
}

static void discovery_scratch(void) {
    block_device_t first = {.name = "disk0", .sector_size = 512, .sector_count = 1000};
    block_device_t second = {.sector_size = 4096, .sector_count = 100};
    block_device_t slots[2] = {0};
    slots[1].partition = 99; /* Guard immediately beyond the supplied capacity. */
    partition_result_t result;
    partition_result_init(&result, slots, 1);
    partition_result_reset(&result, &first);
    CHECK(result.data_begin == 34 && result.data_end == 967);

    uint8_t sector[512] = {0};
    mbr_entry_t *entries = (mbr_entry_t *)(sector + 446);
    sector[440] = 1;
    entries[0] = (mbr_entry_t){.type = 0x83, .first = 1, .count = 10};
    entries[1] = (mbr_entry_t){.type = 0x83, .first = 11, .count = 10};
    scan_table(&first, sector, &result);
    CHECK(result.status == PARTITION_INCOMPLETE && result.count == 1 && slots[1].partition == 99);
    CHECK(result.data_begin == 1 && slots[0].parent == &first && slots[0].partuuid[0]);
    slots[0].read_only = true;
    CHECK(name_partition(&slots[0]));

    partition_result_reset(&result, &second);
    CHECK(result.data_begin == 6 && result.data_end == 95 && !result.count);
    CHECK(!slots[0].parent && !slots[0].name[0] && !slots[0].partuuid[0] && !slots[0].read_only);
    CHECK(!add_partition(&second, &result, 1, 10, 100));
    CHECK(result.status == PARTITION_REJECTED && !result.count);
    second.sector_count = 3;
    partition_result_reset(&result, &second);
    CHECK(result.status == PARTITION_INCOMPLETE && result.data_begin == 6 && !result.data_end);
    CHECK(add_partition(&second, &result, 1, 1, 2) == slots && slots[0].parent == &second);
}

static void check_identity(const block_device_t *dev, const block_device_t *expected) {
    CHECK(dev->parent == expected->parent && dev->partition == expected->partition);
    CHECK(dev->start_lba == expected->start_lba && dev->sector_count == expected->sector_count);
    CHECK(dev->read_only == expected->read_only);
    CHECK(!strcmp(dev->partuuid, expected->partuuid) && !strcmp(dev->name, expected->name));
}

typedef struct {
    block_device_t disk, slots[4], gpt[4], mbr[4];
    uint64_t first, end;
    uint8_t sector[4096];
    partition_result_t result;
} discovery_t;

static void discover(discovery_t *test, const char *path, partition_status_t status, size_t count) {
    size_t registered = block_device_get_count(), nodes = published_count;
    block_device_t *devices[5], before[5];
    CHECK(registered == nodes && registered <= 5 && block_device_get_by_index(0) == &test->disk);
    for (size_t i = 0; i < registered; ++i) {
        devices[i] = block_device_get_by_index(i);
        before[i] = *devices[i];
    }
    bool mounted = block_is_mounted(&test->disk);
    fprintf(stderr, "discover %s: %s (lba=%llu alloc=%u)\n", path, partition_status_name(status),
            (unsigned long long)fail_lba, fail_alloc);
    disk_fd = open(path, O_RDONLY);
    CHECK(disk_fd >= 0);
    bool valid = scan_disk(&test->disk, test->sector, &test->result);
    CHECK(!close(disk_fd));
    fail_lba = UINT64_MAX;
    fail_alloc = 0;

    CHECK(block_device_get_count() == registered && published_count == nodes);
    CHECK(block_is_mounted(&test->disk) == mounted);
    for (size_t i = 0; i < registered; ++i) {
        block_device_t *dev = devices[i];
        CHECK(block_device_get_by_index(i) == dev && block_device_get(before[i].name) == dev);
        CHECK(published[i].device_data == dev && !strcmp(published[i].name, before[i].name));
        CHECK(dev->partition_table == before[i].partition_table);
        CHECK(dev->data_begin == before[i].data_begin && dev->data_end == before[i].data_end);
        CHECK(dev->owner == before[i].owner && dev->mounted == before[i].mounted);
        check_identity(dev, &before[i]);
    }

    partition_result_t *result = &test->result;
    CHECK(valid == (status == PARTITION_GPT || status == PARTITION_GPT_DEGRADED || status == PARTITION_MBR));
    CHECK(result->status == status && result->count == count);
    CHECK(result->parts == test->slots && result->capacity == 4);
    bool gpt_range = status != PARTITION_MBR && count != 0;
    uint64_t blocks = 16384 / test->disk.sector_size;
    CHECK(result->data_begin == (gpt_range ? test->first : 2 + blocks));
    CHECK(result->data_end == (gpt_range ? test->end : test->disk.sector_count - blocks - 1));
    const block_device_t *expected = status == PARTITION_MBR ? test->mbr : test->gpt;
    const block_device_t empty = {0};
    for (size_t i = 0; i < 4; ++i)
        check_identity(&test->slots[i], i < count ? &expected[i] : &empty);
    if (valid) {
        unsigned before_alloc = allocation;
        CHECK(preflight_partitions(&test->disk, result) == (registered == 1 ? 0 : -EEXIST));
        CHECK(allocation == before_alloc && publication_attempts == (registered == 1 ? 1 : 2));
        CHECK(test->slots[0].read_only == expected[0].read_only);
    }
}

static void discovery_images(int argc, char **argv) {
    CHECK(argc >= 13 && (argc - 13) % 2 == 0);
    const char *gpt = argv[3], *mbr = argv[4];
    struct stat st;
    CHECK(!stat(gpt, &st));
    discovery_t test = {0};
    block_device_t *disk = &test.disk;
    disk->sector_size = strtoul(argv[2], NULL, 10);
    CHECK(disk->sector_size == 512 || disk->sector_size == 4096);
    disk->sector_count = st.st_size / disk->sector_size;
    disk->max_sectors = 3;
    disk->read_blocks = file_read;
    disk->write_blocks = file_write;
    strcpy(disk->name, "disk0");
    test.first = strtoull(argv[5], NULL, 10);
    test.end = strtoull(argv[6], NULL, 10);
    const unsigned start[] = {1, 10, 43, 45}, length[] = {8, 32, 1, 1};
    size_t mib = 1048576 / disk->sector_size;
    for (unsigned i = 0; i < 6; ++i) {
        unsigned index = i < 2 ? i : i - 2;
        block_device_t *part = i < 2 ? &test.gpt[index] : &test.mbr[index];
        part->parent = disk;
        part->partition = index + 1;
        part->start_lba = start[index] * mib;
        part->sector_count = length[index] * mib;
        CHECK(strlen(argv[7 + i]) < sizeof(part->partuuid));
        strcpy(part->partuuid, argv[7 + i]);
    }
    block_device_init();
    CHECK(!block_device_register(disk));
    partition_result_init(&test.result, test.slots, 4);
    file_descriptor_t owner = {.node = published, .flags = O_RDWR};
    CHECK(!block_reserve(&owner));
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned repeat = 0; repeat < 2; ++repeat) discover(&test, mbr, PARTITION_MBR, 4);
        fail_lba = 0;
        discover(&test, mbr, PARTITION_IO_ERROR, 0);
        discover(&test, mbr, PARTITION_MBR, 4);
        for (unsigned repeat = 0; repeat < 2; ++repeat) discover(&test, gpt, PARTITION_GPT, 2);
        uint64_t last = disk->sector_count - 1;
        const uint64_t reads[] = {0, 1, 2, last - 1, last};
        for (size_t i = 0; i < sizeof(reads) / sizeof(*reads); ++i) {
            fail_lba = reads[i];
            discover(&test, gpt, PARTITION_IO_ERROR, 0);
            discover(&test, gpt, PARTITION_GPT, 2);
        }
        for (unsigned copy = 1; copy <= 2; ++copy) {
            fail_alloc = allocation + copy;
            discover(&test, gpt, PARTITION_INCOMPLETE, 0);
            discover(&test, gpt, PARTITION_GPT, 2);
        }
        for (int i = 13; i < argc; i += 2) {
            const char *change = argv[i];
            bool partial = !strcmp(change, "overlap") || !strcmp(change, "outside");
            test.gpt[0].read_only = !strcmp(change, "readonly");
            partition_status_t status = test.gpt[0].read_only ? PARTITION_GPT :
                                        !strcmp(change, "backup-crc") ? PARTITION_GPT_DEGRADED : PARTITION_REJECTED;
            /* A bad second entry leaves only the first in private scratch. */
            size_t count = status != PARTITION_REJECTED ? 2 : (partial ? 1 : 0);
            discover(&test, argv[i + 1], status, count);
            if (test.gpt[0].read_only) {
                fail_lba = 0;
                discover(&test, gpt, PARTITION_IO_ERROR, 0);
                discover(&test, mbr, PARTITION_MBR, 4);
                test.gpt[0].read_only = false;
            }
            discover(&test, gpt, PARTITION_GPT, 2);
        }
        if (pass) break;
        /* Keep the same parent and scratch, now with live MBR children. */
        block_release_reservation(&owner);
        disk_fd = open(mbr, O_RDONLY);
        CHECK(disk_fd >= 0);
        block_scan_partitions();
        CHECK(!close(disk_fd));
        CHECK(disk->partition_table == PARTITION_MBR && block_device_get_count() == 5);
        CHECK(block_claim_mount(block_device_get_by_index(1)));
    }
    block_release_mount(block_device_get_by_index(1));
    kfree(block_device_get_by_index(1)); /* One allocation per disk's batch. */
}

static void reserved_geometry(block_device_t *disk, uint64_t bytes) {
    _Static_assert(sizeof(struct szpont_blk_reserved_info) == 24, "reserved info ABI");
    struct szpont_blk_reserved_info info;
    file_descriptor_t file = {.node = published, .flags = O_WRONLY};
    size_t sector = disk->sector_size;
    uint64_t count = disk->sector_count;
    CHECK(block_get_reserved_info(&file, &info) == -EACCES);
    CHECK(!block_reserve(&file));
    CHECK(!block_get_reserved_info(&file, &info));
    CHECK(info.logical_sector_size == sector && info.sector_count == bytes / sector && info.capacity_bytes == bytes);
    disk->read_only = true;
    CHECK(block_get_reserved_info(&file, &info) == -EROFS);
    disk->read_only = false;
    const size_t invalid[] = {0, 256, 768, 8192, UINT64_MAX};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i) {
        disk->sector_size = invalid[i];
        CHECK(block_get_reserved_info(&file, &info) == -EINVAL);
    }
    disk->sector_size = sector;
    disk->sector_count = 0;
    CHECK(block_get_reserved_info(&file, &info) == -EINVAL);
    disk->sector_count = count + 1; /* inconsistent with devfs */
    CHECK(block_get_reserved_info(&file, &info) == -EINVAL);
    disk->sector_count = INT64_MAX / sector + 1;
    CHECK(block_get_reserved_info(&file, &info) == -EOVERFLOW);
    disk->sector_count = UINT64_MAX / sector + 1 + count; /* wraps to the published length */
    CHECK(block_get_reserved_info(&file, &info) == -EOVERFLOW);
    disk->sector_count = count;
    CHECK(!block_get_reserved_info(&file, &info));
    block_release_reservation(&file);
    CHECK(block_get_reserved_info(&file, &info) == -EACCES);
}

static int fixture_entropy(void *buf, size_t n) {
    for (size_t i = 0; i < n; i++) ((uint8_t *)buf)[i] = (uint8_t)i;
    return 0;
}

static void replace_with_gpt(block_device_t *disk) {
    layout_t p;
    uint8_t buf[INSTALL_GPT_MAX];
    CHECK(!install_layout(disk->sector_size, disk->sector_count, &p));
    size_t primary = p.usable_start * p.sector;
    size_t backup = (p.total - p.usable_end) * p.sector;
    CHECK(primary + backup <= sizeof(buf));
    CHECK(!install_gpt(p, buf, primary + backup, fixture_entropy));

    partition_status_t before = block_partition_status(disk);
    CHECK(before == PARTITION_UNRECOGNIZED || before == PARTITION_MBR);
    CHECK(!block_write(disk, p.usable_end - 1, 1, original));
    CHECK(block_partition_status(disk) == before);
    /* The installer's first backup-table command already invalidates the map. */
    CHECK(!block_write(disk, p.usable_end, 1, buf + primary));
    CHECK(block_partition_status(disk) == PARTITION_STALE);
    CHECK(!block_write(disk, p.usable_end + 1, p.total - p.usable_end - 1, buf + primary + p.sector));
    CHECK(!block_write(disk, 0, p.usable_start, buf));
}

static void check_stale_map(block_device_t *disk, block_device_t **snapshot, size_t count) {
    uint8_t buf[4096];
    for (unsigned pass = 0; pass < 3; ++pass) {
        if (pass) block_scan_partitions();
        CHECK(block_partition_status(disk) == PARTITION_STALE);
        CHECK(block_device_get_count() == count && published_count == count);
        for (size_t i = 0; i < count; ++i) {
            block_device_t *dev = snapshot[i];
            CHECK(block_device_get_by_index(i) == dev && published[i].device_data == dev);
            CHECK(block_device_get(published[i].name) == dev);
            if (dev == disk) continue;
            CHECK(dev->parent == disk && !block_claim_mount(dev));
            CHECK(!block_read(dev, 0, 1, buf));
            CHECK(block_write(dev, 0, 1, buf) == -EROFS);
            CHECK(block_write_bytes(dev, 0, 1, buf) == -EROFS);
        }
    }
}

static int entropy_failure(void *buf, size_t n) {
    memset(buf, 0x55, n / 2);
    return -1;
}

static int repeated_entropy(void *buf, size_t n) {
    memset(buf, 0x77, n);
    return 0;
}

/* Only the installer I/O translation unit redirects these calls. Exercise real
 * positional transfers, checking their order and both durability barriers. */
static layout_t plan;
static unsigned step, calls;
typedef enum {
    WRITE_BACKUP_TABLE, WRITE_BACKUP_HEADER, SYNC_BACKUP, VERIFY_BACKUP_EARLY,
    WRITE_PRIMARY_TABLE, WRITE_PRIMARY_HEADER, WRITE_MBR, SYNC_PRIMARY,
    VERIFY_PRIMARY, VERIFY_BACKUP_FINAL, GPT_DONE
} gpt_phase_t;
static gpt_phase_t phase;
static struct gpt_failure {
    gpt_phase_t phase;
    gpt_io_result_t result;
    off_t at;
    bool zero;
} fault;
static bool retry;
static int device_fd = -1;
static struct szpont_blk_reserved_info geometry;
static bool reserved, rescanned;
static const char *cli_case;
static bool wizard;
static unsigned writes, uuid_requests, buffers, releases, target_checks;
static unsigned fat_buffers, fat_releases, fail_write_stage;
static bool installing, deployed, esp_synced, esp_verified;

/* A real minimum-size root exceeds the small host manifest. Constrain only
 * the free counts returned to the CLI after validating the actual plan. */
ext2_result_t real_ext2_geometry(layout_t plan, ext2_geometry_t *out);
ext2_result_t install_ext2_geometry(layout_t plan, ext2_geometry_t *out) {
    ext2_result_t rc = real_ext2_geometry(plan, out);
    if (cli_case && rc == EXT2_OK) {
        CHECK(reserved && !writes && plan.total == geometry.sector_count);
        if (strstr(cli_case, "-blocks")) out->free_blocks = install_ext2_reserved_blocks(*out) + 1;
        if (strstr(cli_case, "-inodes")) out->free_inodes = 1;
    }
    return rc;
}

/* Stop at the mount boundary, after the whole-disk descriptor is closed. */
int install_deploy(const install_manifest_t *manifest, const char *device, const install_root_t *root,
                   bool commit, install_target_t *target, deploy_progress_t progress, void *context) {
    CHECK(commit && *target == TARGET_PRIVATE);
    CHECK(installing && manifest && rescanned && !deployed && !strcmp(device, "/dev/root"));
    CHECK(fcntl(device_fd, F_GETFD) == -1 && errno == EBADF && root->ext2_uuid[0] == 0xff);
    CHECK(strlen(root->partuuid) == 36);
    deployed = true;
    progress(context, COPY_SYSTEM, 42, 0, 2);
    progress(context, COPY_SYSTEM, 0, 2, 2);
    progress(context, VERIFY_SYSTEM, 42, 0, 2);
    if (!strcmp(cli_case, "install-deploy")) return -1;
    progress(context, WRITE_COMMIT, 0, 0, 0);
    progress(context, VERIFY_COMMIT, 0, 0, 0);
    return 0;
}

/* Only the hosted installer sees this /dev path and effective UID. */
static uid_t effective_uid;
uid_t test_geteuid(void) { return effective_uid; }

int test_open(const char *path, int flags, ...) {
    if (flags == O_RDWR) {
        CHECK(!strcmp(path, wizard ? "/dev/sdb" : "/dev/sda") && device_fd == -1);
        /* The wizard also prepares filesystems before reservation. Start the
         * write-phase assertions only when it opens the confirmed disk. */
        if (wizard) cli_case = "install-write-gpt";
        if (installing || !strncmp(cli_case, "deploy-", 7)) {
            struct stat st;
            CHECK(!lstat("mountdir", &st) && S_ISDIR(st.st_mode) && (st.st_mode & 07777) == 0700);
        }
        device_fd = wizard ? open("install.img", flags) : dup(STDIN_FILENO);
        return device_fd;
    }
    CHECK(flags == (O_RDONLY | O_NONBLOCK));
    if (reserved && !strcmp(path, "block/sdc1/parent")) {
        bool resolving = rescanned && fcntl(device_fd, F_GETFD) == -1 && errno == EBADF;
        if (strstr(cli_case, "-inventory") || (rescanned && !strcmp(cli_case, "install-publish")) ||
            (resolving && !strcmp(cli_case, "install-resolve"))) {
            errno = EIO;
            return -1;
        }
        if (resolving && !strcmp(cli_case, "install-orphan")) {
            errno = ENOENT;
            return -1;
        }
    }
    return open(path, flags);
}

/* Redirect allocations separately for each filesystem. */
void *test_fat_calloc(size_t count, size_t size) {
    if (cli_case) {
        CHECK(reserved && count * size >= 1024 * 1024);
        if (++fat_buffers == 1) CHECK(!writes);
        else CHECK(installing && fat_buffers == 2 && target_checks == 4 && writes);
        if (!strcmp(cli_case, "fat-allocation")) return NULL;
    }
    return calloc(count, size);
}

void test_fat_free(void *p) {
    if (cli_case && p) ++fat_releases;
    free(p);
}

/* Redirect only install_ext2.o, independently of GPT and FAT32 entropy. */
int test_ext_entropy(void *buf, size_t n) {
    CHECK(n == 16);
    if (cli_case) {
        CHECK(reserved && !writes && ++uuid_requests == 1);
        if (!strcmp(cli_case, "entropy")) return -1;
    }
    memset(buf, 0xff, n);
    return 0;
}

void *test_ext_malloc(size_t n) {
    if (cli_case) {
        CHECK(reserved && !writes && ++buffers == 1 && n >= 17 * 4096);
        if (!strcmp(cli_case, "allocation")) return NULL;
    }
    return malloc(n);
}

void test_ext_free(void *p) {
    if (cli_case && p) ++releases;
    free(p);
}

int installer_main(int argc, char **argv);

static void observe(void *context, const install_result_t *r, uint64_t bytes, unsigned done, unsigned total) {
    static const install_stage_t expected[] = {
        STAGE_REQUEST, STAGE_PLAN, STAGE_TARGET, STAGE_SOURCE, STAGE_BOOT_SOURCE,
        STAGE_MOUNTPOINT, STAGE_RESERVE, STAGE_REVALIDATE, STAGE_PREFLIGHT,
        STAGE_GPT, STAGE_FAT32, STAGE_EXT2, STAGE_ESP, STAGE_PUBLISH, STAGE_CLOSE,
        STAGE_RESOLVE, STAGE_COPY, STAGE_COPY, STAGE_VERIFY, STAGE_COMMIT, STAGE_VERIFY_COMMIT
    };
    unsigned *index = context;
    if (r->stage == STAGE_CLEANUP) {
        CHECK(*index == (!strcmp(cli_case, "install-reserve") ? 7 :
                         !strcmp(cli_case, "install-write-gpt") ? 10 :
                         !strcmp(cli_case, "install-deploy") ? 19 : 21));
        *index = 0;
        return;
    }
    CHECK(*index < sizeof(expected) / sizeof(*expected) && expected[*index] == r->stage);
    if (*index == 16) CHECK(bytes == 42 && !done && total == 2 && !strcmp(r->root_path, "/dev/root"));
    if (*index == 17) CHECK(done == 2 && total == 2);
    (*index)++;
}

static void inspect_attr(const char *path, const char *value) {
    FILE *file = fopen(path, "w");
    CHECK(file && fprintf(file, "%s\n", value) > 0 && !fclose(file));
}

static void inspect_inventory(install_mode_t mode) {
    install_request_t request = {.mode = mode, .disk = "/dev/sda"};
    install_error_t unmatched = mode == INSTALL_VERIFY ? INSTALL_VERIFICATION : INSTALL_OK;
    install_result_t r = install_run(&request, NULL, NULL);
    CHECK(r.error == unmatched && r.inspection == INSPECT_UNRECOGNIZED && r.state == DISK_UNCHANGED);
    request.confirm_erase = request.disk;
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_INVALID_REQUEST);
    request.confirm_erase = NULL;
    CHECK(!mkdir("block/sda/model", 0700));
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_ENUMERATION);
    CHECK(!rmdir("block/sda/model"));
    inspect_attr("block/sda/mounted", "1");
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_UNSAFE);
    inspect_attr("block/sda/mounted", "0");
    inspect_attr("block/sda/partition_table", "stale");
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_UNSAFE);
    inspect_attr("block/sda/partition_table", "mbr");
    r = install_run(&request, NULL, NULL);
    CHECK(r.error == unmatched && r.inspection == INSPECT_OTHER_LAYOUT);
    inspect_attr("block/sda/partition_table", "gpt");
    inspect_attr("esp/partuuid", "aaaaaaaa-1111-2222-3333-444444444444");
    inspect_attr("root/partuuid", "aaaaaaaa-1111-2222-3333-444444444444");
    CHECK(!rename("esp", "block/esp") && !rename("root", "block/root"));
    r = install_run(&request, NULL, NULL);
    CHECK(r.error == INSTALL_ROOT && r.inspection == INSPECT_UNKNOWN && strstr(r.detail, "ambiguous"));
    inspect_attr("block/root/mounted", "1");
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_UNSAFE);
    inspect_attr("block/root/mounted", "0");
    inspect_attr("block/root/start", "2048");
    r = install_run(&request, NULL, NULL);
    CHECK(r.error == unmatched && r.inspection == INSPECT_OTHER_LAYOUT);
    inspect_attr("block/root/start", "1050624");
    request.disk = "/dev/root";
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_UNSAFE);
    CHECK(!rename("block/esp", "esp") && !rename("block/root", "root"));
    inspect_attr("block/sda/partition_table", "unrecognized");
    CHECK(device_fd == -1 && !reserved && !writes && !rescanned && !deployed);
}

static void engine_sequence(void) {
    if (!strcmp(cli_case, "install")) {
        inspect_inventory(INSTALL_INSPECT);
        inspect_inventory(INSTALL_VERIFY);
    }
    install_request_t request = {.mode = INSTALL_UEFI, .disk = "/dev/sda", .confirm_erase = "/dev/sdb"};
    install_result_t r = install_run(&request, NULL, NULL);
    CHECK(r.error == INSTALL_INVALID_REQUEST && r.stage == STAGE_REQUEST && r.state == DISK_UNCHANGED);
    request.disk = request.confirm_erase = "/dev/../sda";
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_INVALID_REQUEST);
    request.disk = request.confirm_erase = "/dev/sda";
    effective_uid = 1000;
    r = install_run(&request, NULL, NULL);
    CHECK(r.error == INSTALL_PERMISSION && r.state == DISK_UNCHANGED);
    effective_uid = 0;
    request.mode = INSTALL_PREFLIGHT;
    CHECK(install_run(&request, NULL, NULL).error == INSTALL_INVALID_REQUEST);
    CHECK(device_fd == -1 && !writes && !reserved);
    request.mode = INSTALL_UEFI;
    unsigned index = 0;
    r = install_run(&request, observe, &index);
    CHECK(!index && device_fd >= 0 && fcntl(device_fd, F_GETFD) == -1 && errno == EBADF);
    CHECK(access("mountdir", F_OK) < 0 && errno == ENOENT);
    CHECK(fat_buffers == fat_releases && buffers == releases);
    if (!strcmp(cli_case, "install-reserve")) {
        CHECK(r.error == INSTALL_RESERVATION && r.stage == STAGE_RESERVE && r.state == DISK_UNCHANGED && !writes);
    } else if (!strcmp(cli_case, "install-write-gpt")) {
        CHECK(r.error == INSTALL_GPT_IO && r.stage == STAGE_GPT && r.state == DISK_INCOMPLETE && writes);
    } else if (!strcmp(cli_case, "install-deploy")) {
        CHECK(r.error == INSTALL_DEPLOYMENT && r.stage == STAGE_VERIFY && r.state == DISK_INCOMPLETE);
    } else {
        CHECK(r.error == INSTALL_OK && r.state == DISK_INSTALL_VERIFIED && r.stage == STAGE_VERIFY_COMMIT);
        CHECK(deployed && esp_verified);
    }
}

static void installer_sequence(const char *scenario, uint64_t sector, uint64_t total) {
    bool engine = !strncmp(scenario, "engine-", 7);
    if (engine) scenario += 7;
    geometry = (struct szpont_blk_reserved_info){sector, total, total * sector};
    if (!strcmp(scenario, "wizard-write-gpt")) {
        wizard = installing = true;
        fail_write_stage = 1;
        char *args[] = {"szpontinstall", "--interactive", NULL};
        CHECK(installer_main(2, args) == 1);
        CHECK(reserved && writes && target_checks == 1 && !rescanned && !deployed);
        return;
    }
    cli_case = scenario;
    bool gpt = !strcmp(scenario, "gpt");
    installing = !strncmp(scenario, "install", 7);
    bool success = !strcmp(scenario, "success") || !strcmp(scenario, "wrong-uuid") ||
                   !strcmp(scenario, "existing");
    bool ext_prepare = !gpt && strcmp(scenario, "fat-allocation") != 0;
    if (strstr(scenario, "write-gpt")) fail_write_stage = 1;
    if (strstr(scenario, "write-fat")) fail_write_stage = 2;
    if (strstr(scenario, "write-ext")) fail_write_stage = 3;
    if (engine) {
        engine_sequence();
        return;
    }
    char *args[] = {"szpontinstall", installing ? "--install" : gpt ? "--write-gpt" : "--prepare-disk",
                    "--disk", "/dev/sda", "--confirm-erase", "/dev/sda", NULL};
    if (strstr(scenario, "-blocks") || strstr(scenario, "-inodes") || strstr(scenario, "-inventory")) {
        if (!installing) args[1] = "--deploy";
        CHECK(installer_main(6, args) == 1);
        CHECK(reserved && !target_checks && !writes && !rescanned && !deployed);
        if (strstr(scenario, "-inventory")) CHECK(!fat_buffers && !uuid_requests);
        CHECK(fcntl(device_fd, F_GETFD) == -1 && errno == EBADF);
        return;
    }
    if (installing) {
        CHECK(installer_main(6, args) == (strcmp(scenario, "install") != 0));
        if (!strcmp(scenario, "install-reserve")) {
            CHECK(!reserved && !writes && !rescanned && !deployed);
            return;
        }
        if (fail_write_stage) {
            CHECK(reserved && writes && target_checks == fail_write_stage && !rescanned && !deployed);
            return;
        }
        CHECK(reserved && writes && target_checks == 4 && fat_buffers == 2 && fat_releases == 2 && releases == 1);
        CHECK(rescanned == (strcmp(scenario, "install-esp") != 0));
        CHECK(deployed == (!strcmp(scenario, "install") || !strcmp(scenario, "install-deploy")));
        return;
    }
    CHECK(installer_main(6, args) == !(gpt || success));
    CHECK(rescanned == success);
    CHECK(reserved && fat_buffers == !gpt && fat_releases == ext_prepare);
    CHECK(uuid_requests == ext_prepare && releases == (success || fail_write_stage));
    CHECK(buffers == (ext_prepare && strcmp(scenario, "entropy") != 0));
    CHECK(target_checks == (success ? 3 : gpt ? 1 : fail_write_stage));
    CHECK((writes != 0) == (gpt || success || fail_write_stage));
    printf("installer writes=%u\n", writes);
}

static bool formatting;
typedef enum {
    FAT_WRITE_METADATA, FAT_SYNC_METADATA, FAT_VERIFY_EARLY,
    FAT_WRITE_BOOT, FAT_SYNC_BOOT, FAT_VERIFY_FINAL, FAT_DONE
} fat_phase_t;
static fat_phase_t fat_phase;
static struct fat_failure {
    fat_phase_t phase;
    fat32_result_t result;
    off_t at;
    bool zero;
} fat_fault;
static off_t esp, metadata_end, verified;
static bool populating, short_write, synced, fail_sync;
static bool checking_esp;
static off_t esp_eof = -1;
static off_t corrupt_at = -1;
static bool ext_format;
static off_t root_base, ext_end;
static struct ext_failure {
    unsigned barrier;
    ext2_result_t result;
    bool zero;
} ext_fault;

/* The image is sparse. Require complete, contiguous transfers inside each
 * metadata range and no accesses to the intervening free blocks. */
static void ext_advance(ssize_t n) {
    CHECK(n > 0);
    verified += n;
    if (verified == ext_end || verified == root_base + 4096) return;
    off_t group = (verified - root_base) >> 27;
    off_t start = root_base + (group << 27);
    bool copy = group <= 1 || group == 3 || group == 5 || group == 7 || group == 9 ||
                group == 25 || group == 27 || group == 49;
    off_t end = start + (514 + 2 * copy + (group == 0)) * 4096;
    CHECK(verified <= end);
    if (verified == end) verified = start + (1 << 27);
}

/* Expose a sparse host file as a block target only to install_io.o. */
int test_fstat(int fd, struct stat *st) {
    int rc = fstat(fd, st);
    if (!rc && fd == device_fd) st->st_mode = S_IFBLK;
    return rc;
}

int test_ioctl(int fd, unsigned long request, ...) {
    CHECK(!checking_esp);
    if (cli_case && request == SZPONT_BLK_RESERVE) {
        CHECK(fd == device_fd && !reserved);
        if (!strcmp(cli_case, "install-reserve")) return -1;
        reserved = true;
        return 0;
    }
    if (cli_case && request == SZPONT_BLK_RESCAN_RESERVED) {
        CHECK(fd == device_fd && reserved && !rescanned && target_checks == (installing ? 4 : 3));
        CHECK(!installing || esp_verified);
        rescanned = true;
        if (!strcmp(cli_case, "install-rescan")) return -1;
        if (!strcmp(cli_case, "existing")) {
            errno = EEXIST;
            return -1;
        }
        /* Publish the staged SysFS fixture using GUIDs from the actual disk. */
        for (int i = 0; i < 2; i++) {
            uint8_t guid[16];
            char uuid[37];
            CHECK(pread(fd, guid, 16, 2 * geometry.logical_sector_size + 128 * i + 16) == 16);
            if (i == 1 && !strcmp(cli_case, "wrong-uuid")) guid[0] ^= 1;
            format_guid(uuid, guid);
            FILE *attr = fopen(i ? "root/partuuid" : "esp/partuuid", "w");
            CHECK(attr && fprintf(attr, "%s\n", uuid) > 0 && !fclose(attr));
        }
        CHECK(!rename("esp", "block/esp") && !rename("root", "block/root"));
        FILE *table = fopen("block/sda/partition_table", "w");
        CHECK(table && fprintf(table, "gpt\n") > 0 && !fclose(table));
        return 0;
    }
    CHECK(fd == device_fd && request == SZPONT_BLK_GET_RESERVED_INFO);
    ++target_checks;
    if (!reserved) {
        errno = EACCES;
        return -1;
    }
    va_list args;
    va_start(args, request);
    *va_arg(args, struct szpont_blk_reserved_info *) = geometry;
    va_end(args);
    return 0;
}

static bool interrupt_io(void) {
    ++calls;
    if (retry && calls % 2) {
        errno = EINTR;
        return true;
    }
    errno = EIO;
    return false;
}

ssize_t test_pwrite(int fd, const void *buf, size_t n, off_t pos) {
    CHECK(!checking_esp);
    if (populating) {
        CHECK(pos >= esp && (uint64_t)pos + n <= plan.root_start * plan.sector);
        CHECK(!(pos % plan.sector) && !(n % plan.sector));
        ++writes;
        return pwrite(fd, buf, short_write ? n - 1 : n, pos);
    }
    if (cli_case) {
        ++writes;
        CHECK(fd == device_fd && reserved && !rescanned);
        if (fail_write_stage && target_checks == fail_write_stage) {
            if (wizard && geometry.logical_sector_size == 4096) CHECK(!mkdir("mountdir/busy", 0700));
            errno = EIO;
            return -1;
        }
        return pwrite(fd, buf, n, pos);
    }
    uint64_t s = plan.sector;
    if (ext_format) {
        CHECK(n && n <= 65536 && step <= 1);
        if (step == 1 && verified == ext_end) verified = root_base;
        CHECK(pos == verified && pos >= root_base && pos + (off_t)n <= ext_end);
        if (step) CHECK(pos + (off_t)n <= root_base + 4096);
        if (interrupt_io()) return -1;
        if (step == ext_fault.barrier && ext_fault.result == EXT2_WRITE) return ext_fault.zero ? 0 : -1;
        ssize_t done = pwrite(fd, buf, retry && n > 3001 ? 3001 : n, pos);
        ext_advance(done);
        return done;
    }
    if (formatting) {
        CHECK(fat_phase == FAT_WRITE_METADATA || fat_phase == FAT_WRITE_BOOT);
        CHECK(n && pos == verified);
        CHECK(pos >= esp && (uint64_t)pos + n <= plan.root_start * s);
        CHECK(pos + (off_t)n == (fat_phase == FAT_WRITE_BOOT ? esp + (off_t)s : metadata_end));
        if (interrupt_io()) return -1;
        if (fat_fault.phase == fat_phase) return fat_fault.zero ? 0 : -1;
        ssize_t done = pwrite(fd, buf, retry && n > 317 ? 317 : n, pos);
        CHECK(done > 0);
        verified += done;
        if (done == (ssize_t)n) ++fat_phase;
        return done;
    }
    uint64_t ends[] = {
        [WRITE_BACKUP_TABLE] = (plan.total - 1) * s, [WRITE_BACKUP_HEADER] = plan.total * s,
        [WRITE_PRIMARY_TABLE] = plan.usable_start * s, [WRITE_PRIMARY_HEADER] = 2 * s,
        [WRITE_MBR] = s
    };
    CHECK(phase <= WRITE_MBR && ends[phase] && (uint64_t)pos + n == ends[phase]);
    if (interrupt_io()) return -1;
    if (fault.phase == phase) return fault.zero ? 0 : -1;
    ssize_t done = pwrite(fd, buf, retry && n > 317 ? 317 : n, pos);
    if (done == (ssize_t)n) ++phase;
    return done;
}

int test_fsync(int fd) {
    CHECK(!checking_esp);
    if (populating) {
        synced = true;
        return fail_sync ? -1 : fsync(fd);
    }
    if (installing && target_checks == 4) esp_synced = true;
    if (cli_case) return fsync(fd);
    if (ext_format) {
        CHECK(step <= 1 && verified == (step ? root_base + 4096 : ext_end));
        if (interrupt_io() || (step == ext_fault.barrier && ext_fault.result == EXT2_SYNC)) return -1;
        verified = step ? root_base : root_base + 4096;
        ++step;
        return fsync(fd);
    }
    if (formatting) {
        CHECK(fat_phase == FAT_SYNC_METADATA || fat_phase == FAT_SYNC_BOOT);
        if (interrupt_io() || fat_fault.phase == fat_phase) return -1;
        verified = fat_phase == FAT_SYNC_METADATA ? esp + (off_t)plan.sector : esp;
        ++fat_phase;
        if (fat_fault.phase == fat_phase && (fat_fault.result == FAT32_EARLY_MISMATCH ||
                                             fat_fault.result == FAT32_MISMATCH)) {
            uint8_t byte;
            CHECK(pread(fd, &byte, 1, fat_fault.at) == 1);
            byte ^= 1;
            CHECK(pwrite(fd, &byte, 1, fat_fault.at) == 1);
        }
        return fsync(fd);
    }
    CHECK(phase == SYNC_BACKUP || phase == SYNC_PRIMARY);
    if (interrupt_io() || fault.phase == phase) return -1;
    if (phase == SYNC_PRIMARY && fault.phase == VERIFY_BACKUP_FINAL &&
        fault.result == GPT_IO_BACKUP_MISMATCH) {
        /* Damage the actual backup after the early check has passed. */
        uint8_t byte;
        CHECK(pread(fd, &byte, 1, fault.at) == 1);
        byte ^= 1;
        CHECK(pwrite(fd, &byte, 1, fault.at) == 1);
    }
    verified = phase == SYNC_BACKUP ? plan.usable_end * plan.sector : 0;
    ++phase;
    return fsync(fd);
}

ssize_t test_pread(int fd, void *buf, size_t n, off_t pos) {
    if (populating || checking_esp) {
        CHECK(pos >= esp && (uint64_t)pos + n <= plan.root_start * plan.sector);
        if (esp_eof >= 0) {
            if (pos >= esp_eof) return 0;
            if (n > (size_t)(esp_eof - pos)) n = esp_eof - pos;
        }
        ssize_t got = pread(fd, buf, n, pos);
        if (synced && pos <= corrupt_at && corrupt_at < pos + got)
            ((uint8_t *)buf)[corrupt_at - pos] ^= 1;
        return got;
    }
    if (installing && esp_synced) {
        CHECK(fd == device_fd && reserved && !rescanned);
        ssize_t got = pread(fd, buf, n, pos);
        if (got >= 10 && !memcmp(buf, "timeout: 3", 10)) {
            esp_verified = true;
            if (!strcmp(cli_case, "install-esp")) {
                errno = EIO;
                return -1;
            }
        }
        return got;
    }
    if (cli_case) return pread(fd, buf, n, pos);
    if (ext_format) {
        CHECK(step && step <= 2 && pos == verified && pos + (off_t)n <= ext_end);
        if (interrupt_io()) return -1;
        if (step == ext_fault.barrier && ext_fault.result == EXT2_READ) return ext_fault.zero ? 0 : -1;
        ssize_t done = pread(fd, buf, retry && n > 2017 ? 2017 : n, pos);
        ext_advance(done);
        if (step == ext_fault.barrier && ext_fault.result == EXT2_MISMATCH && verified == ext_end)
            ((uint8_t *)buf)[done - 1] ^= 1;
        return done;
    }
    if (formatting) {
        CHECK(fat_phase == FAT_VERIFY_EARLY || fat_phase == FAT_VERIFY_FINAL);
        CHECK(n && pos == verified && pos + (off_t)n <= metadata_end);
        if (interrupt_io()) return -1;
        if (fat_fault.phase == fat_phase && (fat_fault.result == FAT32_EARLY_READ ||
                                             fat_fault.result == FAT32_READ)) {
            if (pos == fat_fault.at) return fat_fault.zero ? 0 : -1;
            CHECK(pos < fat_fault.at);
            if (pos + (off_t)n > fat_fault.at) n = fat_fault.at - pos;
        }
        ssize_t done = pread(fd, buf, retry && n > 193 ? 193 : n, pos);
        CHECK(done > 0);
        verified += done;
        if (verified == metadata_end) {
            if (fat_phase == FAT_VERIFY_EARLY) verified = esp;
            ++fat_phase;
        }
        return done;
    }
    CHECK(phase == VERIFY_BACKUP_EARLY || phase == VERIFY_PRIMARY || phase == VERIFY_BACKUP_FINAL);
    off_t end = (phase == VERIFY_PRIMARY ? plan.usable_start : plan.total) * plan.sector;
    CHECK(pos == verified && n && pos + (off_t)n <= end);
    if (interrupt_io()) return -1;
    if (fault.phase == phase && (fault.result == GPT_IO_BACKUP_READ || fault.result == GPT_IO_PRIMARY_READ)) {
        if (pos == fault.at) return fault.zero ? 0 : -1;
        CHECK(pos < fault.at);
        if (pos + (off_t)n > fault.at) n = fault.at - pos;
    }
    ssize_t done = pread(fd, buf, retry && n > 193 ? 193 : n, pos);
    CHECK(done > 0);
    verified += done;
    if (fault.phase == phase && phase != VERIFY_BACKUP_FINAL && pos <= fault.at && fault.at < verified)
        ((uint8_t *)buf)[fault.at - pos] ^= 1;
    if (verified == end) {
        if (phase == VERIFY_PRIMARY) verified = plan.usable_end * plan.sector;
        ++phase;
    }
    return done;
}

static void format_esp(uint64_t sector, uint64_t total) {
    int fd = STDIN_FILENO;
    off_t before = lseek(fd, 0, SEEK_CUR);
    formatting = true;
    CHECK(!install_layout(sector, total, &plan));
    fat32_geometry_t g;
    CHECK(install_fat32_geometry(plan, &g) == FAT32_OK);
    esp = plan.esp_start * sector;
    metadata_end = esp + g.metadata_sectors * sector;
    layout_t bad = plan;
    bad.sector = 0;
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_INVALID_PLAN);
    bad = plan;
    bad.esp_start = 1;
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_INVALID_PLAN);
    bad = plan;
    bad.root_start = UINT64_MAX;
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_INVALID_PLAN);
    bad.root_start = plan.esp_start + 256 * 1024 * 1024 / sector;
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_CLUSTER_COUNT);
    CHECK(!install_layout(sector, UINT64_MAX / sector, &bad));
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_INVALID_PLAN);
    CHECK(!install_layout(sector, total + 1, &bad));
    CHECK(install_fat32_write(fd, bad, 1) == FAT32_INVALID_TARGET);
    CHECK(install_fat32_write_disk(fd, plan, 1) == FAT32_INVALID_TARGET);
    device_fd = fd;
    CHECK(install_fat32_write(fd, plan, 1) == FAT32_INVALID_TARGET);
    CHECK(install_fat32_write_disk(fd, plan, 1) == FAT32_RESERVATION_FAILED);
    reserved = true;
    geometry = (struct szpont_blk_reserved_info){sector, total, total * sector - 1};
    CHECK(install_fat32_write_disk(fd, plan, 1) == FAT32_INVALID_TARGET);
    geometry.capacity_bytes++;
    CHECK(!calls);

    off_t info = esp + sector, backup = esp + 6 * sector;
    off_t fat1 = esp + 32 * sector, fat2 = fat1 + g.fat_sectors * sector;
    const struct fat_failure failures[] = {
        {FAT_WRITE_METADATA, FAT32_WRITE, 0, false},
        {FAT_WRITE_METADATA, FAT32_WRITE, 0, true},
        {FAT_SYNC_METADATA, FAT32_SYNC, 0, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_READ, info, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_READ, metadata_end - 1, true},
        {FAT_VERIFY_EARLY, FAT32_EARLY_MISMATCH, info, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_MISMATCH, backup, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_MISMATCH, fat1, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_MISMATCH, fat2, false},
        {FAT_VERIFY_EARLY, FAT32_EARLY_MISMATCH, metadata_end - 1, false},
        {FAT_WRITE_BOOT, FAT32_BOOT_WRITE, 0, false},
        {FAT_SYNC_BOOT, FAT32_BOOT_SYNC, 0, false},
        {FAT_VERIFY_FINAL, FAT32_READ, esp, false},
        {FAT_VERIFY_FINAL, FAT32_READ, metadata_end - 1, true},
        {FAT_VERIFY_FINAL, FAT32_MISMATCH, esp, false},
        {FAT_VERIFY_FINAL, FAT32_MISMATCH, metadata_end - 1, false}
    };
    uint8_t sentinel[4096], actual[4096];
    memset(sentinel, 0xa5, sizeof(sentinel));
    for (int disk = 1; disk >= 0; --disk) {
        device_fd = disk ? fd : -1;
        fat32_result_t (*write_esp)(int, layout_t, uint32_t) = disk ? install_fat32_write_disk : install_fat32_write;
        retry = false;
        for (size_t i = 0; i < sizeof(failures) / sizeof(*failures); ++i) {
            fat_fault = failures[i];
            fat_phase = FAT_WRITE_METADATA;
            verified = info;
            CHECK(pwrite(fd, sentinel, sector, esp) == (ssize_t)sector);
            CHECK(write_esp(fd, plan, 1) == fat_fault.result);
            if (fat_fault.phase <= FAT_VERIFY_EARLY) {
                CHECK(pread(fd, actual, sector, esp) == (ssize_t)sector);
                CHECK(!memcmp(sentinel, actual, sector));
            }
        }
        retry = true;
        calls = 0;
        fat_fault.phase = FAT_DONE;
        fat_phase = FAT_WRITE_METADATA;
        verified = info;
        CHECK(write_esp(fd, plan, disk ? 42 : 43) == FAT32_OK);
        CHECK(fat_phase == FAT_DONE && calls > 100 && lseek(fd, 0, SEEK_CUR) == before);
    }
}

static int sample_read(void *source, uint64_t offset, uint8_t *buf, size_t n) {
    if (!source) return -1;
    for (size_t i = 0; i < n; ++i) buf[i] = *(uint8_t *)source + offset + i + offset / 4096;
    return 0;
}

static uint8_t seeds[] = {1, 2, 3, 4};
static esp_file_t sample_files[] = {
    {"boot/limine/limine.conf", 197, sample_read, seeds},
    {"boot/initramfs.tar", 8192, sample_read, seeds + 1},
    {"EFI/BOOT/BOOTX64.EFI", 4097, sample_read, seeds + 2},
    {"boot/szpontos-kernel", 65535, sample_read, seeds + 3}
};

static void verify_esp(uint64_t sector, uint64_t total, const char *expected) {
    int fd = STDIN_FILENO;
    checking_esp = true;
    CHECK((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDONLY);
    CHECK(!install_layout(sector, total, &plan));
    esp = plan.esp_start * sector;
    off_t before = lseek(fd, 0, SEEK_CUR);
    const char *path = "stale";
    if (!strcmp(expected, "source")) sample_files[1].source = NULL;
    esp_result_t result = install_esp_verify(fd, plan, sample_files, 4, &path);
    if (!strcmp(expected, "ok")) CHECK(result == ESP_OK && !path);
    else if (!strcmp(expected, "metadata")) CHECK(result == ESP_MISMATCH && !path);
    else if (!strcmp(expected, "read")) CHECK(result == ESP_READ && !path);
    else if (!strcmp(expected, "source")) CHECK(result == ESP_SOURCE_READ && !path);
    else CHECK(result == ESP_MISMATCH && path && !strcmp(path, expected));
    CHECK(lseek(fd, 0, SEEK_CUR) == before);
}

static void populate_esp(uint64_t sector, uint64_t total) {
    int fd = STDIN_FILENO;
    populating = true;
    CHECK(!install_layout(sector, total, &plan));
    fat32_geometry_t g;
    fat32_context_t *ctx;
    CHECK(install_fat32_geometry(plan, &g) == FAT32_OK);
    CHECK(install_fat32_prepare(plan, 43, &ctx) == FAT32_OK);
    esp = plan.esp_start * sector;
    size_t len = g.metadata_sectors * sector;
    uint8_t *empty = malloc(len);
    CHECK(empty && pread(fd, empty, len, esp) == (ssize_t)len);
    esp_file_t *files = sample_files;
    esp_file_t saved = files[0];
    CHECK(install_esp_validate(ctx, files, 4) == ESP_OK);
    files[0].path = "boot/../limine.conf";
    CHECK(install_esp_validate(ctx, files, 4) == ESP_INVALID_FILES);
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_INVALID_FILES);
    files[0] = files[1];
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_INVALID_FILES);
    files[0] = saved;
    files[0].size = UINT64_MAX;
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_INVALID_FILES);
    files[0].size = (uint64_t)(g.clusters - 24) * 4096; /* one cluster too many */
    CHECK(install_esp_validate(ctx, files, 4) == ESP_NO_SPACE);
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_NO_SPACE);
    files[0] = saved;
    device_fd = fd;
    CHECK(install_esp_populate_disk(fd, ctx, files, 4) == ESP_RESERVATION_FAILED);
    reserved = true;
    geometry = (struct szpont_blk_reserved_info){sector, total, total * sector - 1};
    CHECK(install_esp_populate_disk(fd, ctx, files, 4) == ESP_INVALID_TARGET);
    geometry.capacity_bytes++;
    device_fd = -1;
    CHECK(pwrite(fd, "!", 1, esp + 13) == 1);
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_NOT_EMPTY);
    CHECK(pwrite(fd, empty, len, esp) == (ssize_t)len && !writes);
    files[2].source = NULL;
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_SOURCE_READ && !writes);
    files[2].source = seeds + 2;
    short_write = true;
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_WRITE && writes == 1);
    short_write = false;
    fail_sync = true;
    CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_SYNC);
    fail_sync = false;
    off_t fat = esp + 32 * sector, root = esp + len - 4096;
    off_t faults[] = {esp + 7 * sector + 488, fat + 28, fat + g.fat_sectors * sector + 28,
                      root, root + 3 * 4096 + 97, root + 6 * 4096};
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
        CHECK(pwrite(fd, empty, len, esp) == (ssize_t)len);
        synced = false;
        corrupt_at = faults[i];
        CHECK(install_esp_populate(fd, ctx, files, 4) == ESP_MISMATCH);
    }
    corrupt_at = -1;
    CHECK(pwrite(fd, empty, len, esp) == (ssize_t)len);
    device_fd = fd;
    CHECK(install_esp_populate_disk(fd, ctx, files, 4) == ESP_OK);
    writes = 0;
    CHECK(install_esp_populate_disk(fd, ctx, files, 4) == ESP_NOT_EMPTY && !writes);
    install_fat32_release(ctx);
    free(empty);
}

static void io_faults(layout_t p, uint8_t *buf, size_t size) {
    FILE *file = tmpfile();
    CHECK(file);
    int fd = fileno(file);
    off_t bytes = p.total * p.sector;
    CHECK(!ftruncate(fd, bytes - 1));
    CHECK(install_gpt_write(fd, p, buf, size) == GPT_IO_INVALID_IMAGE);
    CHECK(!ftruncate(fd, bytes));
    layout_t bad = p;
    bad.usable_end--;
    CHECK(install_gpt_write(fd, bad, buf, size) == GPT_IO_INVALID_PLAN);
    bad.sector = 0;
    CHECK(install_gpt_write(fd, bad, buf, size) == GPT_IO_INVALID_PLAN);
    CHECK(!install_layout(p.sector, INT64_MAX / p.sector + 1, &bad));
    CHECK(install_gpt_write(fd, bad, buf, size) == GPT_IO_INVALID_PLAN);
    CHECK(install_gpt_write(fd, p, buf, size - 1) == GPT_IO_INVALID_PLAN);
    CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_INVALID_DEVICE);
    device_fd = fd;
    CHECK(install_gpt_write(fd, p, buf, size) == GPT_IO_INVALID_IMAGE);
    CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_RESERVATION_FAILED);
    reserved = true;
    geometry = (struct szpont_blk_reserved_info){p.sector, p.total, bytes};
    geometry.logical_sector_size = 0;
    CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_GEOMETRY_MISMATCH);
    geometry.logical_sector_size = p.sector;
    geometry.sector_count = UINT64_MAX;
    CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_GEOMETRY_MISMATCH);
    geometry.sector_count = p.total;
    geometry.capacity_bytes--;
    CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_GEOMETRY_MISMATCH);
    geometry.capacity_bytes++;
    size_t corrupt[] = {510, p.sector + 16, 2 * p.sector, p.usable_start * p.sector, size - p.sector + 16};
    for (unsigned i = 0; i < sizeof(corrupt)/sizeof(*corrupt); i++) {
        buf[corrupt[i]] ^= 1;
        CHECK(install_gpt_write_disk(fd, p, buf, size) == GPT_IO_INVALID_PLAN);
        buf[corrupt[i]] ^= 1;
    }
    CHECK(!calls);
    off_t backup = p.usable_end * p.sector, header = bytes - p.sector;
    const struct gpt_failure failures[] = {
        {WRITE_BACKUP_TABLE, GPT_IO_BACKUP_TABLE, 0, false},
        {WRITE_BACKUP_TABLE, GPT_IO_BACKUP_TABLE, 0, true},
        {WRITE_BACKUP_HEADER, GPT_IO_BACKUP_HEADER, 0, false},
        {SYNC_BACKUP, GPT_IO_BACKUP_SYNC, 0, false},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_READ, backup, false},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_READ, backup + 8192, true},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_READ, header, false},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_READ, bytes - 1, true},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_MISMATCH, backup, false},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_MISMATCH, header - 1, false},
        {VERIFY_BACKUP_EARLY, GPT_IO_BACKUP_MISMATCH, bytes - 1, false},
        {WRITE_PRIMARY_TABLE, GPT_IO_PRIMARY_TABLE, 0, false},
        {WRITE_PRIMARY_HEADER, GPT_IO_PRIMARY_HEADER, 0, false},
        {WRITE_MBR, GPT_IO_MBR, 0, false},
        {SYNC_PRIMARY, GPT_IO_PRIMARY_SYNC, 0, false},
        {VERIFY_PRIMARY, GPT_IO_PRIMARY_READ, 0, false},
        {VERIFY_PRIMARY, GPT_IO_PRIMARY_READ, 0, true},
        {VERIFY_PRIMARY, GPT_IO_PRIMARY_MISMATCH, 0, false},
        {VERIFY_BACKUP_FINAL, GPT_IO_BACKUP_READ, header, false},
        {VERIFY_BACKUP_FINAL, GPT_IO_BACKUP_MISMATCH, bytes - 1, false}
    };
    size_t len = p.usable_start * p.sector;
    uint8_t original[INSTALL_GPT_MAX], primary[INSTALL_GPT_MAX];
    for (size_t j = 0; j < len; ++j) original[j] = 1 + j % 255;
    retry = true;
    for (int disk = 0; disk <= 1; ++disk) {
        device_fd = disk ? fd : -1;
        for (size_t i = 0; i < sizeof(failures)/sizeof(*failures); ++i) {
            phase = WRITE_BACKUP_TABLE;
            calls = 0;
            fault = failures[i];
            CHECK(pwrite(fd, original, len, 0) == (ssize_t)len);
            gpt_io_result_t result = disk ? install_gpt_write_disk(fd, p, buf, size)
                                          : install_gpt_write(fd, p, buf, size);
            CHECK(result == fault.result);
            if (fault.phase <= VERIFY_BACKUP_EARLY) {
                CHECK(pread(fd, primary, len, 0) == (ssize_t)len);
                CHECK(!memcmp(primary, original, len));
            }
        }
    }
    device_fd = -1;
    CHECK(!fclose(file));
    fault.phase = GPT_DONE;
    phase = WRITE_BACKUP_TABLE;
    calls = 0;
}

/* Near-UINT64_MAX layouts are checked in memory only. */
static void generate(uint64_t sector, uint64_t total, bool write_image) {
    layout_t p;
    CHECK(!install_layout(sector, total, &p));
    size_t size = (p.usable_start + (total - p.usable_end)) * sector;
    uint8_t buf[INSTALL_GPT_MAX + 1];
    CHECK(size < sizeof(buf));
    memset(buf, 0xa5, sizeof(buf));
    CHECK(install_gpt(p, buf, size - 1, fixture_entropy));
    CHECK(install_gpt(p, buf, size, entropy_failure));
    CHECK(install_gpt(p, buf, size, repeated_entropy));
    layout_t bad = p;
    bad.sector = 0;
    CHECK(install_gpt(bad, buf, size, fixture_entropy));
    bad = p;
    bad.total = UINT64_MAX / sector + 1;
    CHECK(install_gpt(bad, buf, size, fixture_entropy));
    bad = p;
    bad.root_end = p.usable_end + 1;
    CHECK(install_gpt(bad, buf, size, fixture_entropy));
    bad = p;
    bad.root_start = p.esp_start;
    CHECK(install_gpt(bad, buf, size, fixture_entropy));
    for (size_t i = 0; i < sizeof(buf); i++) CHECK(buf[i] == 0xa5);
    CHECK(!install_gpt(p, buf, size, fixture_entropy));
    CHECK(buf[size] == 0xa5);
    if (write_image) {
        plan = p;
        io_faults(p, buf, size);
        retry = true;
        off_t before = lseek(STDIN_FILENO, 0, SEEK_CUR);
        CHECK(install_gpt_write(STDIN_FILENO, p, buf, size) == GPT_IO_OK);
        CHECK(phase == GPT_DONE && calls > 100 && lseek(STDIN_FILENO, 0, SEEK_CUR) == before);
        phase = WRITE_BACKUP_TABLE;
        calls = 0;
        device_fd = STDIN_FILENO;
        CHECK(install_gpt_write_disk(STDIN_FILENO, p, buf, size) == GPT_IO_OK);
        CHECK(phase == GPT_DONE && calls > 100 && lseek(STDIN_FILENO, 0, SEEK_CUR) == before);
    }
    CHECK(fwrite(buf, 1, size, stdout) == size);
}

static void ext2_prefixes(uint64_t sector, uint64_t bytes) {
    layout_t plan;
    CHECK(!install_layout(sector, (9ULL << 30) / sector, &plan));
    ext2_geometry_t g;
    CHECK(install_ext2_geometry(plan, &g) == EXT2_OK);
    CHECK(g.blocks == 2097152 && g.groups == 64 && g.inodes_per_group == 8192);
    layout_t bad = plan;
    bad.root_end--;
    CHECK(install_ext2_geometry(bad, &g) == EXT2_INVALID_PLAN);
    bad = plan;
    bad.usable_start++;
    CHECK(install_ext2_geometry(bad, &g) == EXT2_INVALID_PLAN);
    bad = plan;
    bad.total = UINT64_MAX;
    CHECK(install_ext2_geometry(bad, &g) == EXT2_OVERFLOW);
    CHECK(install_ext2_size(UINT64_MAX, &g) == EXT2_OVERFLOW);
    CHECK(install_ext2_size(1ULL << 44, &g) == EXT2_OVERFLOW);
    CHECK(install_ext2_size(4096, &g) == EXT2_INVALID_GEOMETRY);
    CHECK(install_ext2_size((1ULL << 27) + 4096, &g) == EXT2_INVALID_GEOMETRY);
    CHECK(install_ext2_size((1ULL << 37) + 4096, &g) == EXT2_INVALID_GEOMETRY);
    CHECK(install_ext2_size(bytes - 1, &g) == EXT2_INVALID_GEOMETRY);
    CHECK(g.blocks == 2097152 && g.groups == 64);
    if (bytes != (8ULL << 30)) CHECK(install_ext2_size(bytes, &g) == EXT2_OK);

    uint8_t buf[12 * 4096], sentinel[sizeof(buf)];
    memset(sentinel, 0xa5, sizeof(sentinel));
    memcpy(buf, sentinel, sizeof(buf));
    CHECK(install_ext2_generate(g, g.groups, buf, sizeof(buf)) == EXT2_INVALID_GEOMETRY);
    ext2_geometry_t forged = g;
    forged.descriptor_blocks = UINT32_MAX;
    CHECK(install_ext2_generate(forged, 0, buf, sizeof(buf)) == EXT2_INVALID_GEOMETRY);
    CHECK(!memcmp(buf, sentinel, sizeof(buf)));
    for (uint32_t i = 0; i < g.groups; ++i) {
        ext2_group_t group;
        CHECK(install_ext2_group(g, i, &group) == EXT2_OK);
        CHECK(group.first == i * 32768 && group.first + group.blocks <= g.blocks);
        CHECK(group.inode_table + g.inode_table_blocks < group.first + group.blocks);
        CHECK(group.super_offset == (group.first == group.block_bitmap ? UINT64_MAX :
              (i ? (uint64_t)group.first * 4096 : 1024)));
        size_t n = (group.inode_table - group.first) * 4096;
        CHECK(n > 0 && n < sizeof(buf));
        memcpy(buf, sentinel, sizeof(buf));
        CHECK(install_ext2_generate(g, i, buf, n - 1) == EXT2_SHORT_BUFFER);
        CHECK(!memcmp(buf, sentinel, sizeof(buf)));
        CHECK(install_ext2_generate(g, i, buf, n) == EXT2_OK);
        CHECK(!memcmp(buf + n, sentinel + n, sizeof(buf) - n));
        CHECK(fwrite(buf, 1, n, stdout) == n);
    }
}

static void format_root(uint64_t sector, uint64_t total) {
    int fd = STDIN_FILENO;
    off_t before = lseek(fd, 0, SEEK_CUR);
    CHECK(!install_layout(sector, total, &plan));
    root_base = plan.root_start * sector;
    ext_end = plan.root_end * sector;
    ext_format = true;
    layout_t bad = plan;
    bad.root_start++;
    CHECK(install_ext2_write(fd, bad) == EXT2_INVALID_PLAN);
    CHECK(install_ext2_write_disk(fd, bad) == EXT2_INVALID_PLAN);
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_INVALID_TARGET);
    CHECK(install_ext2_write_disk(-1, plan) == EXT2_INVALID_ACCESS);
    CHECK(install_ext2_write(-1, plan) == EXT2_INVALID_TARGET);
    device_fd = fd;
    CHECK(install_ext2_write(fd, plan) == EXT2_INVALID_TARGET);
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_RESERVATION_FAILED);
    reserved = true;
    geometry = (struct szpont_blk_reserved_info){sector, total, total * sector};
    geometry.logical_sector_size *= 2;
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_GEOMETRY_MISMATCH);
    geometry.logical_sector_size = sector;
    geometry.sector_count--;
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_GEOMETRY_MISMATCH);
    geometry.sector_count++;
    geometry.capacity_bytes--;
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_GEOMETRY_MISMATCH);
    geometry.capacity_bytes++;
    int flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0 && !fcntl(fd, F_SETFL, flags | O_APPEND));
    CHECK(install_ext2_write_disk(fd, plan) == EXT2_INVALID_ACCESS);
    CHECK(!fcntl(fd, F_SETFL, flags));
    device_fd = -1;
    FILE *short_image = tmpfile();
    CHECK(short_image && !ftruncate(fileno(short_image), total * sector - 1));
    CHECK(install_ext2_write(fileno(short_image), plan) == EXT2_INVALID_TARGET);
    fclose(short_image);
    CHECK(!calls);

    const struct ext_failure failures[] = {
        {0, EXT2_WRITE, false}, {0, EXT2_WRITE, true}, {0, EXT2_SYNC, false},
        {1, EXT2_READ, false}, {1, EXT2_READ, true}, {1, EXT2_MISMATCH, false},
        {1, EXT2_WRITE, false}, {1, EXT2_SYNC, false},
        {2, EXT2_READ, false}, {2, EXT2_MISMATCH, false}
    };
    uint8_t sentinel[4096], actual[4096];
    memset(sentinel, 0xa5, sizeof(sentinel));
    for (int disk = 0; disk <= 1; ++disk) {
        device_fd = disk ? fd : -1;
        ext2_result_t (*write_root)(int, layout_t) = disk ? install_ext2_write_disk : install_ext2_write;
        retry = false;
        for (size_t i = 0; i < sizeof(failures) / sizeof(*failures); ++i) {
            ext_fault = failures[i];
            step = 0;
            verified = root_base + 4096;
            CHECK(pwrite(fd, sentinel, sizeof(sentinel), root_base) == sizeof(sentinel));
            CHECK(write_root(fd, plan) == ext_fault.result && step == ext_fault.barrier);
            if (step < 2 && !(step == 1 && ext_fault.result == EXT2_SYNC)) {
                CHECK(pread(fd, actual, sizeof(actual), root_base) == sizeof(actual));
                CHECK(!memcmp(sentinel, actual, sizeof(actual)));
            }
        }
        ext_fault.result = EXT2_OK;
        retry = true;
        calls = step = 0;
        verified = root_base + 4096;
        CHECK(write_root(fd, plan) == EXT2_OK);
        CHECK(step == 2 && verified == ext_end && lseek(fd, 0, SEEK_CUR) == before);
    }
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "batch")) {
        batch_cases();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "registration")) {
        registration_cases();
        return 0;
    }
    if (argc > 1 && !strcmp(argv[1], "discover")) {
        discovery_images(argc, argv);
        return 0;
    }
    if (argc == 5 && !strcmp(argv[1], "installer")) {
        installer_sequence(argv[2], strtoull(argv[3], NULL, 10), strtoull(argv[4], NULL, 10));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "format-root")) {
        format_root(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "ext2")) {
        ext2_prefixes(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
        return 0;
    }
    if (argc == 6 && !strcmp(argv[1], "verify-esp")) {
        esp_eof = strtoll(argv[5], NULL, 10);
        verify_esp(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10), argv[4]);
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "populate")) {
        populate_esp(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
        return 0;
    }
    if (argc == 4 && !strcmp(argv[1], "fat32")) {
        format_esp(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10));
        return 0;
    }
    if (argc == 4 && (!strcmp(argv[1], "generate") || !strcmp(argv[1], "write"))) {
        generate(strtoull(argv[2], NULL, 10), strtoull(argv[3], NULL, 10), !strcmp(argv[1], "write"));
        return 0;
    }
    CHECK(argc == 8);
    discovery_scratch();
    FILE *image = fopen(argv[1], !strcmp(argv[5], "readonly") ? "rb" : "r+b");
    CHECK(image && fseek(image, 0, SEEK_END) == 0);
    off_t size = ftell(image);
    disk_fd = fileno(image);
    block_device_t disk = {.sector_size = strtoul(argv[2], NULL, 10), .max_sectors = 3,
                           .read_blocks = file_read, .write_blocks = file_write, .flush = file_flush};
    strcpy(disk.name, "disk0");
    disk.sector_count = size / disk.sector_size;
    block_device_init();
    CHECK(!block_device_register(&disk));
    reserved_geometry(&disk, size);
    if (!strncmp(argv[7], "alloc:", 6)) fail_alloc = strtoul(argv[7] + 6, NULL, 10);
    if (!strncmp(argv[7], "read:", 5)) fail_lba = strtoul(argv[7] + 5, NULL, 10);
    fail_registration = !strcmp(argv[7], "register");
    block_scan_partitions();
    CHECK(!strcmp(partition_status_name(disk.partition_table), argv[6]));
    size_t expected = strtoul(argv[3], NULL, 10);
    CHECK(block_device_get_count() == expected + 1 && published_count == expected + 1);
    if (fail_registration || (fail_alloc >= 5 && fail_alloc <= 7)) {
        CHECK(!expected && allocation == released + (fail_alloc != 0));
        CHECK(publication_attempts == (fail_registration ? 2 : 1));
        fail_registration = false;
        fail_alloc = 0;
        block_scan_partitions();
        CHECK(disk.partition_table == PARTITION_GPT && block_device_get_count() == 3 && published_count == 3);
        CHECK(!strcmp(block_device_get_by_index(2)->partuuid, argv[4]));
        expected = 2;
    }
    for (size_t i = 1; i <= expected; ++i) {
        block_device_t *dev = block_device_get_by_index(i);
        CHECK(dev == published[i].device_data && dev->parent == &disk);
        CHECK(dev->partition > block_device_get_by_index(i - 1)->partition);
        CHECK(dev->sector_count * disk.sector_size == published[i].length);
        CHECK(list_is_empty(&dev->available.waiters));
    }
    CHECK(!block_is_mounted(&disk));
    if (expected == 1) CHECK(block_device_get("disk0p1"));
    if (expected >= 2) {
        block_device_t *part = block_device_get("disk0p1"), *neighbor = block_device_get("disk0p2");
        CHECK(part && neighbor && !strcmp(neighbor->partuuid, argv[4]));
        CHECK(part->sector_size == disk.sector_size && part->parent == &disk);
        if (!strncmp(argv[7], "installer:", 10)) {
            uint64_t mib = 1048576 / disk.sector_size;
            CHECK(!strcmp(part->partuuid, argv[7] + 10));
            CHECK(part->start_lba == mib && part->sector_count == 512 * mib);
            CHECK(neighbor->start_lba == 513 * mib && neighbor->sector_count == 8192 * mib);
            CHECK(!part->read_only && !neighbor->read_only);
        }
        CHECK(block_claim_mount(part));
        CHECK(block_is_mounted(&disk) && block_is_mounted(part) && !block_is_mounted(neighbor));
        CHECK(block_claim_mount(neighbor));
        block_release_mount(part);
        CHECK(block_is_mounted(&disk) && !block_is_mounted(part) && block_is_mounted(neighbor));
        block_release_mount(neighbor);
        CHECK(!block_is_mounted(&disk));
        CHECK(block_claim_mount(&disk) && block_is_mounted(part) && block_is_mounted(neighbor));
        file_descriptor_t file = {.node = published, .flags = O_RDWR};
        CHECK(block_reserve(&file) == -16);
        block_release_mount(&disk);
        disk.read_only = true;
        CHECK(block_reserve(&file) == -30);
        disk.read_only = false;
        CHECK(!block_is_mounted(part) && !block_is_mounted(neighbor));
        static unsigned char data[132 * 1024], readback[132 * 1024];
        memset(data, 0x5a, sizeof(data));
        if (part->read_only) {
            CHECK(block_write_bytes(part, 0, 1, data) == -30);
            CHECK(block_write(part, 0, 1, data) == -30);
        } else if (strcmp(argv[5], "readonly")) {
            uint64_t length = part->sector_count * part->sector_size;
            CHECK(block_write_bytes(part, length - sizeof(data) + 1, sizeof(data), data) == -28);
            CHECK(block_write(part, part->sector_count, 1, data) == -22);
            CHECK(block_write_bytes(part, length - sizeof(data) - 1, sizeof(data), data) == sizeof(data));
            for (unsigned end = 0; end < 2; ++end) {
                off_t offset = end ? length - part->sector_size : 0;
                CHECK(!block_write(part, offset / part->sector_size, 1, data));
                CHECK(!block_read(&disk, part->start_lba + offset / part->sector_size, 1, readback));
                CHECK(!memcmp(data, readback, part->sector_size));
            }
            CHECK(!block_flush(part));
            CHECK(block_claim_mount(neighbor) && !block_claim_mount(&disk));
            off_t base = neighbor->start_lba * disk.sector_size;
            CHECK(block_write_bytes(&disk, base - 1, 2, data) == -16);
            CHECK(block_write_bytes(neighbor, 0, 1, data) == -16);
            CHECK(block_write(&disk, neighbor->start_lba, 1, data) == -16);
            CHECK(block_write_bytes(part, 0, disk.sector_size, data) == (ssize_t)disk.sector_size);
            block_release_mount(neighbor);

            mount_target = neighbor;
            CHECK(!block_read(neighbor, 0, 1, original));
            reservation_race(&disk, true);
            reservation_race(&disk, false);
            CHECK(!strcmp(partition_status_name(block_partition_status(&disk)), argv[6]));
        }
    }
    if (!strncmp(argv[7], "stale:", 6)) {
        block_device_t *snapshot[BLOCK_MAX_DEVICES];
        for (size_t i = 0; i <= expected; ++i) snapshot[i] = block_device_get_by_index(i);
        if (!strcmp(argv[7], "stale:replace")) replace_with_gpt(&disk);
        else {
            CHECK(expected == 2);
            stale_layout(&disk, snapshot[1], argv[7] + 6);
        }
        check_stale_map(&disk, snapshot, expected + 1);
    }
    kfree(block_device_get_by_index(1));
    CHECK(!fclose(image));
    puts("PARTITION_HOST_PASS");
    return 0;
}
