/* Exercise one live registry and both production namespaces across retries. */
#include <pthread.h>
#include <stdatomic.h>
#define sched_yield kernel_sched_yield
#include "sysfs_host.h"
#include "kernel/src/fs/devfs.c"
#include "kernel/src/drivers/block.c"
#include "kernel/src/drivers/partition.c"

static file_descriptor_t owner;
static bool lose_reservation;

void *kmalloc(size_t size) {
    if (lose_reservation) block_release_reservation(&owner);
    return kzalloc(size);
}

/* No competing hardware I/O in this fixture. */
void wait_queue_init(wait_queue_t *q) { spinlock_init(&q->lock); list_init(&q->waiters); }
void wait_queue_wake_one(wait_queue_t *q) { assert(list_is_empty(&q->waiters)); }
void wait_queue_prepare(wait_queue_t *q, wait_node_t *n, volatile bool *w) {
    (void)q; (void)n; (void)w; abort();
}
void wait_queue_cancel(wait_queue_t *q, wait_node_t *n) { (void)q; (void)n; abort(); }
bool wait_queue_commit_timeout(wait_queue_t *q, wait_node_t *n, uint64_t ms, bool timed) {
    (void)q; (void)n; (void)ms; (void)timed; abort();
}
static int read_disk(block_device_t *d, uint64_t lba, uint32_t count, void *buf) {
    (void)d; (void)lba; (void)count; (void)buf; abort();
}
static int write_disk(block_device_t *d, uint64_t lba, uint32_t count, const void *buf) {
    (void)d; (void)lba; (void)count; (void)buf; abort();
}

static block_device_t disk = {.name = "sda", .sector_count = 100000, .sector_size = 4096,
    .max_sectors = 32, .read_blocks = read_disk, .write_blocks = write_disk};
static const block_device_t layout[] = {
    {.name = "sda1", .parent = &disk, .partition = 1, .start_lba = 256, .sector_count = 16384,
     .partuuid = "12345678-9abc-def0-1234-56789abcdef1"},
    {.name = "sda2", .parent = &disk, .partition = 2, .start_lba = 16640, .sector_count = 80000,
     .partuuid = "12345678-9abc-def0-1234-56789abcdef2"},
};
static block_device_t scratch[2];

static int publish(void) {
    return block_publish_reserved_partitions(&owner, &disk, scratch, 2, 6, 99995);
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

int main(void) {
    static vfs_node_t root;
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
    puts("PASS runtime GPT: atomic registry, DevFS and SysFS publication, rollback and retry");
    return 0;
}
