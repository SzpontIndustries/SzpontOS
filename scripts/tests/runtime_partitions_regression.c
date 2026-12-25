/* Exercise one live registry and both production namespaces across retries. */
#include <pthread.h>
#include <stdatomic.h>
#define sched_yield kernel_sched_yield
#include "sysfs_host.h"
#include "kernel/src/fs/devfs.c"
#include "kernel/src/drivers/block.c"
#include "kernel/src/drivers/partition.c"
#define spinlock_acquire_irqsave(lock, flags) do { *(flags) = 0; spinlock_acquire(lock); } while (0)
#define spinlock_release_irqrestore(lock, flags) do { (void)(flags); spinlock_release(lock); } while (0)
#include "kernel/src/fs/fdtable.c"

static file_descriptor_t owner;
static bool lose_reservation;
static uint8_t *media;
static uint64_t fail_lba = UINT64_MAX;
static unsigned reads, releases;

void *kmalloc(size_t size) {
    if (lose_reservation) block_release_reservation(&owner);
    return kzalloc(size);
}

/* No competing hardware I/O in this fixture. */
void wait_queue_init(wait_queue_t *q) { spinlock_init(&q->lock); list_init(&q->waiters); }
void wait_queue_wake_one(wait_queue_t *q) { assert(list_is_empty(&q->waiters)); ++releases; }
void wait_queue_prepare(wait_queue_t *q, wait_node_t *n, volatile bool *w) {
    (void)q; (void)n; (void)w; abort();
}
void wait_queue_cancel(wait_queue_t *q, wait_node_t *n) { (void)q; (void)n; abort(); }
bool wait_queue_commit_timeout(wait_queue_t *q, wait_node_t *n, uint64_t ms, bool timed) {
    (void)q; (void)n; (void)ms; (void)timed; abort();
}
static int read_disk(block_device_t *d, uint64_t lba, uint32_t count, void *buf) {
    assert(media && d->busy && count <= d->max_sectors);
    ++reads;
    if (lba <= fail_lba && fail_lba - lba < count) return -EIO;
    memcpy(buf, media + lba * d->sector_size, count * d->sector_size);
    return 0;
}
static int write_disk(block_device_t *d, uint64_t lba, uint32_t count, const void *buf) {
    assert(media && d->busy && count <= d->max_sectors);
    memcpy(media + lba * d->sector_size, buf, count * d->sector_size);
    return 0;
}

static block_device_t disk = {.name = "sda", .sector_count = 100000, .sector_size = 4096,
    .max_sectors = 32, .read_blocks = read_disk, .write_blocks = write_disk};
static const block_device_t layout[] = {
    {.name = "sda1", .parent = &disk, .partition = 1, .start_lba = 256, .sector_count = 16384,
     .gpt_type = {0x28,0x73,0x2a,0xc1,0x1f,0xf8,0xd2,0x11,0xba,0x4b,0,0xa0,0xc9,0x3e,0xc9,0x3b},
     .partuuid = "12345678-9abc-def0-1234-56789abcdef1"},
    {.name = "sda2", .parent = &disk, .partition = 2, .start_lba = 16640, .sector_count = 80000,
     .partuuid = "12345678-9abc-def0-1234-56789abcdef2"},
};
static block_device_t scratch[2];

static int publish(void) {
    begin_io(&disk);
    int rc = block_publish_reserved_partitions_locked(&owner, &disk, scratch, 2, 6, 99995);
    end_io(&disk);
    return rc;
}

static void reject(int error) {
    static devfs_entry_t before[MAX_DEVFS_ENTRIES];
    memcpy(before, g_devices, sizeof(before));
    sysfs_data_t sys = *(sysfs_data_t *)g_block_dir->device_data;
    size_t allocated = live, n = g_device_count;
    assert(publish() == error);
    assert(live == allocated && block_device_get_count() == 1 && block_device_get("sda") == &disk);
    assert(n == g_device_count && !memcmp(before, g_devices, sizeof(before)));
    assert(!memcmp(&sys, g_block_dir->device_data, sizeof(sys)));
    assert(disk.data_begin == 34 && disk.data_end == 99000 && !disk.busy);
    attr(lookup(g_block_dir, "sda"), "partition_table", "stale\n");
}

static atomic_bool ready, done;
static void *reader(void *unused) {
    (void)unused;
    vfs_dirent_t *held = devfs_readdir(g_devfs_root, 0);
    atomic_store(&ready, true);
    /* Once any first child is observable, all later reads must see both. */
    while (!devfs_finddir(g_devfs_root, "sda1") && !lookup(g_block_dir, "sda1") &&
           block_device_get_count() == 1 && block_partition_status(&disk) == PARTITION_STALE) {}
    assert(block_device_get_count() == 3 && block_device_get("sda2"));
    assert(devfs_finddir(g_devfs_root, "sda2") && lookup(g_block_dir, "sda2"));
    assert(block_partition_status(&disk) == PARTITION_GPT);
    while (!atomic_load(&done)) {}
    assert(!strcmp(held->name, "sda"));
    return NULL;
}

/* Copy only the two metadata regions through the reserved raw write path. */
static void write_map(const char *path) {
    FILE *image = fopen(path, "rb");
    assert(image);
    uint8_t buf[32768];
    for (int i = 0; i < 2; ++i) {
        size_t offset = i ? owner.node->length - sizeof(buf) : 0;
        assert(!fseek(image, offset, SEEK_SET) && fread(buf, sizeof(buf), 1, image) == 1);
        assert(block_file_write(&owner, offset, sizeof(buf), buf) == sizeof(buf));
    }
    assert(!fclose(image) && disk.partition_table == PARTITION_STALE);
}

static void rescan_failure(int error) {
    size_t allocated = live;
    unsigned before = releases;
    assert(block_rescan_reserved(&owner) == error);
    assert(releases == before + 1 && !disk.busy && disk.owner == &owner);
    assert(live == allocated && block_device_get_count() == 1);
    assert(!devfs_finddir(g_devfs_root, "sda1") && !lookup(g_block_dir, "sda2"));
    assert(disk.partition_table == PARTITION_STALE && disk.data_begin == 34 && disk.data_end == 99000);
}

static void rescan(int argc, char **argv) {
    static process_t proc;
    media = calloc(1, owner.node->length);
    assert(media && block_rescan_reserved(&owner) == -EACCES);
    owner.refcount = 1;
    proc.fds[3] = &owner;
    assert(!block_reserve(&owner));
    proc.fds[4] = fd_get(&proc, 3);
    assert(fd_take(&proc, 3) == &owner && --owner.refcount == 1);
    file_descriptor_t other = {.node = owner.node, .flags = O_RDWR};
    assert(block_rescan_reserved(&other) == -EACCES && !reads);
    for (int i = 4; i < argc; ++i) {
        write_map(argv[i]);
        rescan_failure(-EINVAL);
    }
    write_map(argv[3]);
    uint64_t last = disk.sector_count - 1;
    const uint64_t faults[] = {0, 1, 2, last - 1, last};
    for (size_t i = 0; i < sizeof(faults) / sizeof(*faults); ++i) {
        fail_lba = faults[i];
        rescan_failure(-EIO);
    }
    fail_lba = UINT64_MAX;
    for (size_t i = 1; i <= 6; ++i) {
        fail_at = attempts + i;
        rescan_failure(-ENOMEM);
    }
    fail_at = 0;
    file_descriptor_t *pin = fd_get(&proc, 4);
    assert(pin && fd_take(&proc, 4) == pin && --pin->refcount == 1);
    unsigned before = releases;
    assert(!block_rescan_reserved(pin) && releases == before + 1);
    assert(block_device_get_count() == 3 && disk.partition_table == PARTITION_GPT);
    block_device_t *child = block_device_get("sda1");
    assert(child && child->start_lba * disk.sector_size == 1048576);
    assert(block_device_get("sda2")->start_lba * disk.sector_size == 10 * 1048576);
    assert(lookup(g_block_dir, "sda1") && lookup(g_block_dir, "sda2"));
    file_descriptor_t part = {.node = devfs_finddir(g_devfs_root, "sda1"), .flags = O_RDWR};
    assert(part.node->device_data == child && block_rescan_reserved(&part) == -EINVAL);
    assert(!block_claim_mount(child) && block_reserve(&other) == -EBUSY);
    before = reads;
    assert(block_rescan_reserved(pin) == -EEXIST);
    assert(block_reserve_replace(&other) == -EBUSY);
    assert(!block_reserve_replace(pin) && block_rescan_reserved(pin) == -EEXIST);
    block_release_reservation(pin);
    assert(!block_reserve(pin));
    write_map(argv[3]);
    assert(block_rescan_reserved(pin) == -EEXIST && reads == before);
    assert(block_device_get_count() == 3 && block_device_get("sda1") == child);
    assert(!--pin->refcount);
    block_release_reservation(pin);
    assert(!disk.owner && !block_claim_mount(child) && disk.partition_table == PARTITION_STALE);
    assert(!block_reserve(&other) && block_rescan_reserved(&other) == -EEXIST);
    block_release_reservation(&other);
    free(media);
    printf("PASS reserved GPT rescan %zu: ownership, rollback, retry and stale aliases\n", disk.sector_size);
}

int main(int argc, char **argv) {
    static vfs_node_t root;
    if (argc > 1) {
        disk.sector_size = strtoul(argv[1], NULL, 10);
        disk.sector_count = strtoull(argv[2], NULL, 10);
        disk.max_sectors = 3;
    }
    g_devfs_root = &root;
    block_device_init();
    assert(!block_device_register(&disk));
    disk.partition_table = PARTITION_STALE;
    disk.data_begin = 34;
    disk.data_end = 99000;
    vfs_node_t *sys = sysfs_init();
    assert(lookup(lookup(sys, "class"), "block") == g_block_dir);
    owner.node = devfs_finddir(&root, "sda");
    owner.flags = O_RDWR;
    if (argc > 1) {
        rescan(argc, argv);
        return 0;
    }
    assert(!block_reserve(&owner));
    memcpy(scratch, layout, sizeof(layout));

    lose_reservation = true;
    size_t start = attempts;
    reject(-EACCES);
    size_t allocations = attempts - start;
    lose_reservation = false;
    assert(!disk.owner && !block_reserve(&owner));
    for (size_t i = 1; i <= allocations; i++) {
        fail_at = attempts + i;
        reject(-ENOMEM);
    }
    fail_at = 0;
    disk.mounted = true;
    reject(-EBUSY);
    block_release_mount(&disk);
    assert(!devfs_register_device("sda2", kzalloc(sizeof(vfs_node_t))));
    reject(-EEXIST);
    assert(!devfs_unregister_device("sda2"));
    sysfs_data_t *dir = g_block_dir->device_data;
    assert(sysfs_create_dir(g_block_dir, "sda2"));
    reject(-EEXIST);
    sysfs_free_tree(dir->children[--dir->child_count].node);
    for (size_t i = 1; i < SYSFS_MAX_CHILDREN - 1; ++i) {
        char name[32];
        snprintf(name, sizeof(name), "f%zu", i);
        assert(sysfs_create_dir(g_block_dir, name));
    }
    reject(-ENOSPC);
    while (dir->child_count > 1) sysfs_free_tree(dir->children[--dir->child_count].node);

    pthread_t thread;
    assert(!pthread_create(&thread, NULL, reader, NULL));
    while (!atomic_load(&ready)) {}
    assert(!publish());
    memset(scratch, 0, sizeof(scratch));
    assert(!strcmp(devfs_readdir(&root, 2)->name, "sda2"));
    assert(!strcmp(g_block_dir->ops->readdir(g_block_dir, 4)->name, "sda2"));
    atomic_store(&done, true);
    assert(!pthread_join(thread, NULL));
    assert(disk.data_begin == 6 && disk.data_end == 99995 && disk.owner == &owner);
    attr(lookup(g_block_dir, "sda"), "partition_table", "gpt\n");
    for (size_t i = 0; i < 2; ++i) {
        const block_device_t *p = &layout[i];
        block_device_t *child = block_device_get_by_index(i + 1);
        vfs_node_t *node = devfs_finddir(&root, p->name), *tree = lookup(g_block_dir, p->name);
        assert(child == block_device_get(p->name) && node->device_data == child);
        assert(child->parent == &disk && child->partition == i + 1 && child->sector_size == 4096);
        assert(child->start_lba == p->start_lba && child->sector_count == p->sector_count);
        assert(node->length == p->sector_count * 4096 && !strcmp(child->partuuid, p->partuuid));
        assert(((sysfs_data_t *)lookup(tree, "mounted")->device_data)->arg == child);
        attr(tree, "parent", "sda\n");
        attr(tree, "partition", i ? "2\n" : "1\n");
        attr(tree, "start", i ? "133120\n" : "2048\n");
        attr(tree, "size", i ? "640000\n" : "131072\n");
        char uuid[40];
        snprintf(uuid, sizeof(uuid), "%s\n", p->partuuid);
        attr(tree, "partuuid", uuid);
    }
    /* Even disjoint names and numbers cannot extend an existing map. */
    memcpy(scratch, layout, sizeof(layout));
    strcpy(scratch[0].name, "sda3"); scratch[0].partition = 3;
    strcpy(scratch[1].name, "sda4"); scratch[1].partition = 4;
    size_t allocated = live;
    assert(publish() == -EEXIST && live == allocated && block_device_get_count() == 3);
    assert(g_device_count == 3 && dir->child_count == 3 && disk.owner == &owner);
    assert(devfs_unregister_device("sda1") == -EBUSY);
    block_release_reservation(&owner);
    assert(block_claim_mount(block_device_get("sda2")));
    attr(lookup(g_block_dir, "sda2"), "mounted", "1\n");
    assert(block_reserve_replace(&owner) == -EBUSY);
    block_release_mount(block_device_get("sda2"));

    struct szpont_blk_esp_repair repair = {.generation = disk.partition_generation,
        .write_generation = disk.write_generation, .partition = 1, .start_lba = layout[0].start_lba,
        .sector_count = layout[0].sector_count};
    strcpy(repair.partuuid, layout[0].partuuid);
    ++repair.generation;
    assert(block_reserve_esp_repair(&owner, &repair) == -EAGAIN && !disk.owner);
    --repair.generation;
    assert(!block_reserve_esp_repair(&owner, &repair));
    assert(block_reserve(&owner) == -EBUSY && block_reserve_replace(&owner) == -EBUSY);
    assert(block_rescan_reserved(&owner) == -EACCES && !block_claim_mount(block_device_get("sda2")));
    off_t end = layout[1].start_lba * disk.sector_size;
    media = calloc(1, end + disk.sector_size);
    uint8_t value = 42;
    assert(media && block_file_write(&owner, 0, 1, &value) == -EACCES);
    assert(block_file_write_begin(&owner, end - 131072, 131073) == -EACCES);
    assert(block_file_write(&owner, end - 1, 2, &value) == -EACCES);
    assert(block_write_bytes(block_device_get("sda1"), 0, 1, &value) == -EBUSY);
    assert(disk.write_generation == repair.write_generation && !reads && !disk.busy);
    assert(block_file_write(&owner, end - 1, 1, &value) == 1 && media[end - 1] == value && !media[end]);
    block_release_reservation(&owner);
    free(media);
    media = NULL;

    /* A new map reuses one name, removes another and adds a third. Failed
     * staging must leave both namespaces intact. Never retarget old opens. */
    block_device_t *old = block_device_get("sda1");
    vfs_node_t *held = devfs_finddir(&root, "sda1");
    old->read_only = true;
    assert(block_reserve_replace(&owner) == -EROFS && !disk.owner);
    old->read_only = false;
    assert(!block_reserve_replace(&owner));
    scratch[0] = layout[0];
    scratch[0].start_lba++;
    scratch[0].sector_count--;
    assert(publish() == -EEXIST); /* no metadata write yet */
    disk.partition_table = PARTITION_STALE;
    fail_at = attempts + 2;
    assert(publish() == -ENOMEM && disk.replace_map);
    assert(block_device_get("sda1") == old && devfs_finddir(&root, "sda1") == held);
    assert(lookup(g_block_dir, "sda2") && !lookup(g_block_dir, "sda4"));
    fail_at = 0;
    assert(!publish() && !disk.replace_map && disk.partition_table == PARTITION_GPT);
    assert(g_device_count == 3 && dir->child_count == 3);
    assert(!lookup(g_block_dir, "sda2") && !devfs_finddir(&root, "sda2") && !block_device_get("sda2"));
    assert(lookup(g_block_dir, "sda4") && devfs_finddir(&root, "sda4") && block_device_get("sda4"));
    attr(lookup(g_block_dir, "sda1"), "start", "2056\n");
    assert(block_device_get("sda1") != old && devfs_finddir(&root, "sda1") != held);
    block_release_reservation(&owner);
    uint8_t buf[4096];
    assert(held->ops->read(held, 0, sizeof(buf), buf) == -ENODEV);
    assert(held->ops->write(held, 0, sizeof(buf), buf) == -ENODEV);
    assert(!block_claim_mount(old) && block_claim_mount(block_device_get("sda1")));
    puts("PASS runtime GPT: atomic registry, DevFS and SysFS publication, rollback and retry");
    return 0;
}
