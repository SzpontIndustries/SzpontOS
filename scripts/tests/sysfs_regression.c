/* Exercise production SysFS initialization, VFS reads and block publication. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#define strdup test_strdup
#include "kernel/src/fs/sysfs.c"
#undef strdup

static size_t live, attempts, fail_at;

void *kzalloc(size_t size) {
    if (++attempts == fail_at) return NULL;
    void *p = calloc(1, size);
    assert(p);
    live++;
    return p;
}

char *test_strdup(const char *s) {
    char *copy = kzalloc(strlen(s) + 1);
    return copy ? strcpy(copy, s) : NULL;
}

void kfree(void *p) {
    assert(p && live);
    live--;
    free(p);
}

int ksnprintf(char *buf, size_t size, const char *fmt, ...) {
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, size, fmt, args);
    va_end(args);
    return n;
}

void klog(log_level_t level, const char *fmt, ...) { (void)level; (void)fmt; }
uint32_t smp_get_cpu_count(void) { return 1; }
pci_device_t *pci_get_device_list(void) { return NULL; }
netif_t *netif_get_list(void) { return NULL; }
bool i915_is_active(void) { return false; }
i915_device_t *i915_get_device(void) { return NULL; }
bool virtio_gpu_is_active(void) { return false; }
pci_device_t *virtio_gpu_get_pci_dev(void) { return NULL; }
int virtio_gpu_get_irq_vector(void) { return 0; }
uint64_t virtio_gpu_get_irq_count(void) { return 0; }
uint64_t virtio_gpu_get_wait_sleeps(void) { return 0; }
uint64_t virtio_gpu_get_present_count(void) { return 0; }

static block_device_t devices[] = {
    {.name = "sda", .sector_size = 512, .sector_count = 100, .model = "ATA disk", .partition_table = PARTITION_GPT},
    {.name = "sda1", .sector_size = 512, .sector_count = 20, .parent = &devices[0], .partition = 1,
     .start_lba = 7, .read_only = true, .partuuid = "12345678-9abc-def0-1234-56789abcdef0"},
};
size_t block_device_get_count(void) { return 2; }
block_device_t *block_device_get_by_index(size_t i) { assert(i < 2); return &devices[i]; }
bool block_is_mounted(block_device_t *dev) { return dev->mounted; }
partition_status_t block_partition_status(const block_device_t *dev) { return dev->partition_table; }
const char *partition_status_name(partition_status_t status) {
    assert(status == PARTITION_GPT || status == PARTITION_STALE);
    return status == PARTITION_GPT ? "gpt" : "stale";
}

static vfs_node_t *lookup(vfs_node_t *dir, const char *name) {
    assert(dir && dir->flags == VFS_TYPE_DIRECTORY && dir->permissions == 0555);
    return dir->ops->finddir(dir, name);
}

static void attr(vfs_node_t *dir, const char *name, const char *expected) {
    vfs_node_t *file = lookup(dir, name);
    assert(file && file->flags == VFS_TYPE_FILE && file->permissions == 0444);
    char buf[64] = {0};
    assert(file->ops->read(file, 0, sizeof(buf), buf) == (ssize_t)strlen(expected));
    assert(!strcmp(buf, expected));
}

static void check_attrs(vfs_node_t *blocks, bool large) {
    vfs_node_t *disk = lookup(blocks, devices[0].name), *part = lookup(blocks, devices[1].name);
    attr(disk, "size", large ? "800\n" : "100\n");
    attr(part, "size", large ? "160\n" : "20\n");
    attr(part, "start", large ? "56\n" : "7\n");
    attr(lookup(disk, "queue"), "logical_block_size", large ? "4096\n" : "512\n");
    attr(lookup(part, "queue"), "logical_block_size", large ? "4096\n" : "512\n");
    attr(disk, "ro", "0\n");
    attr(part, "ro", "1\n");
    attr(disk, "model", "ATA disk\n");
    attr(part, "parent", "sda\n");
    attr(part, "partition", "1\n");
    attr(part, "partuuid", "12345678-9abc-def0-1234-56789abcdef0\n");
    assert(!lookup(part, "model") && !lookup(part, "partition_table") && !lookup(disk, "parent"));
    attr(part, "mounted", "0\n");
    attr(disk, "partition_table", "gpt\n");
    devices[1].mounted = true;
    devices[0].partition_table = PARTITION_STALE;
    attr(part, "mounted", "1\n");
    attr(disk, "mounted", "0\n");
    attr(disk, "partition_table", "stale\n");
    devices[1].mounted = false;
    devices[0].partition_table = PARTITION_GPT;
}

static void reject(vfs_node_t **trees, int error) {
    sysfs_data_t before = *(sysfs_data_t *)g_block_dir->device_data;
    vfs_node_t *a = trees[0], *b = trees[1];
    size_t calls = attempts, allocated = live;
    assert(sysfs_publish_block_trees(trees, 2) == error);
    assert(trees[0] == a && trees[1] == b && attempts == calls && live == allocated);
    assert(!memcmp(&before, g_block_dir->device_data, sizeof(before)));
}

int main(void) {
    vfs_node_t *trees[2];
    size_t start = attempts;
    for (size_t i = 0; i < 2; i++) assert(!sysfs_prepare_block_tree(&devices[i], &trees[i]));
    size_t allocations = attempts - start;
    assert(sysfs_publish_block_trees(trees, 2) == -ENODEV);
    for (size_t i = 0; i < 2; i++) sysfs_discard_block_tree(trees[i]);
    assert(!live);

    vfs_node_t *root = sysfs_init();
    vfs_node_t *blocks = lookup(lookup(root, "class"), "block");
    check_attrs(blocks, false);
    sysfs_free_tree(root);
    assert(!live);

    /* Fail every allocation in boot enumeration, including every strdup. */
    devices[0].sector_size = devices[1].sector_size = 4096;
    g_block_dir = blocks = sysfs_create_dir(NULL, "block");
    assert(sysfs_create_dir(blocks, "existing"));
    size_t baseline = live;
    for (size_t i = 1; i <= allocations; i++) {
        fail_at = attempts + i;
        assert(sysfs_populate_blocks() == -ENOMEM);
        assert(live == baseline && lookup(blocks, "existing") && !blocks->ops->readdir(blocks, 3));
    }
    fail_at = 0;
    block_device_t bad = {0};
    const char *invalid[] = {"", ".", "..", "a/b"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); i++) {
        strcpy(bad.name, invalid[i]);
        assert(sysfs_prepare_block_tree(&bad, trees) == -EINVAL && !trees[0]);
    }
    memset(bad.name, 'x', sizeof(bad.name));
    assert(sysfs_prepare_block_tree(&bad, trees) == -EINVAL && !trees[0]);
    assert(live == baseline);
    assert(!sysfs_prepare_block_tree(&devices[0], &trees[0]));
    assert(!sysfs_prepare_block_tree(&devices[0], &trees[1]));
    reject(trees, -EEXIST);
    sysfs_discard_block_tree(trees[1]);
    strcpy(bad.name, "existing");
    assert(!sysfs_prepare_block_tree(&bad, &trees[1]));
    reject(trees, -EEXIST);
    sysfs_discard_block_tree(trees[1]);
    assert(!sysfs_prepare_block_tree(&devices[1], &trees[1]));
    strcpy(trees[1]->name, "..");
    reject(trees, -EINVAL);
    strcpy(trees[1]->name, "sda1");
    assert(!lookup(blocks, "sda") && !lookup(blocks, "sda1"));
    vfs_node_t *disk = trees[0], *part = trees[1];
    size_t calls = attempts;
    assert(!sysfs_publish_block_trees(trees, 2));
    assert(!trees[0] && !trees[1] && calls == attempts);
    assert(lookup(blocks, "sda") == disk && lookup(blocks, "sda1") == part);
    check_attrs(blocks, true);

    for (size_t i = 3; i < SYSFS_MAX_CHILDREN - 1; i++) {
        char name[32];
        snprintf(name, sizeof(name), "f%zu", i);
        assert(sysfs_create_dir(blocks, name));
    }
    block_device_t a = {.name = "sdb"}, b = {.name = "sdc"};
    assert(!sysfs_prepare_block_tree(&a, &trees[0]));
    assert(!sysfs_prepare_block_tree(&b, &trees[1]));
    reject(trees, -ENOSPC);
    assert(!sysfs_publish_block_trees(trees, 1) && !trees[0]);
    assert(sysfs_publish_block_trees(&trees[1], 1) == -ENOSPC);
    assert(lookup(blocks, "sdb") && !lookup(blocks, "sdc"));
    sysfs_discard_block_tree(trees[1]);
    sysfs_free_tree(blocks);
    assert(!live);
    puts("PASS SysFS: boot attributes, detached trees, allocation rollback and batch publication");
    return 0;
}
