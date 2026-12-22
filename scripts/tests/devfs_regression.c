/* Exercise the production DevFS namespace without bringing up hardware. */
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include "kernel/src/fs/devfs.c"

spinlock_t block_namespace_lock = SPINLOCK_INIT;
thread_t *sched_get_current_thread(void) { static thread_t self; return &self; }
block_device_t *block_device_get(const char *name) { (void)name; return NULL; }

static size_t live, attempts;
static bool fail_alloc;

void *kzalloc(size_t size) {
    attempts++;
    if (fail_alloc) return NULL;
    void *p = calloc(1, size);
    assert(p);
    live++;
    return p;
}

void kfree(void *p) {
    assert(p && live);
    live--;
    free(p);
}

ssize_t block_read_bytes(block_device_t *dev, off_t offset, size_t size, void *buf) {
    assert(dev && !offset && buf);
    return size;
}

ssize_t block_write_bytes(block_device_t *dev, off_t offset, size_t size, const void *buf) {
    assert(dev && !offset && buf);
    return size;
}

int block_flush(block_device_t *dev) {
    assert(dev);
    return 0;
}

static void expect_rejection(vfs_node_t **nodes, int error) {
    static devfs_entry_t before[MAX_DEVFS_ENTRIES];
    size_t count = g_device_count, allocated = live, calls = attempts;
    vfs_node_t *first = nodes[0], *second = nodes[1];
    memcpy(before, g_devices, sizeof(before));
    assert(devfs_publish_block_nodes(nodes, 2) == error);
    assert(nodes[0] == first && nodes[1] == second);
    assert(live == allocated && attempts == calls);
    assert(g_device_count == count && !memcmp(before, g_devices, sizeof(before)));
    assert(!devfs_finddir(g_devfs_root, first->name));
}

int main(void) {
    static vfs_node_t root, original, replacement, filler[MAX_DEVFS_ENTRIES];
    g_devfs_root = &root;
    assert(!devfs_register_device("tty", &original));
    assert(!devfs_register_device("tty", &replacement));
    assert(replacement.permissions == 0666 && g_device_count == 1);

    block_device_t a = {.name = "sda", .sector_size = 4096, .sector_count = 3000000};
    block_device_t b = {.name = "sdb", .sector_size = 512, .sector_count = 7, .read_only = true};
    block_device_t conflict = {.name = "tty"};
    vfs_node_t *nodes[2];
    assert(!devfs_prepare_block_node(&a, &nodes[0]));
    vfs_node_t *first = nodes[0];
    assert(first->flags == VFS_TYPE_BLOCKDEVICE && first->device_data == &a);
    assert(first->length == 12288000000ULL && first->permissions == 0660);
    assert(!first->uid && !first->gid && !strcmp(first->name, a.name));
    char byte = 0;
    assert(first->ops->read(first, 0, 1, &byte) == 1);
    assert(first->ops->write(first, 0, 1, &byte) == 1);
    assert(!first->ops->fsync(first));
    fail_alloc = true;
    assert(devfs_prepare_block_node(&b, &nodes[1]) == -ENOMEM && !nodes[1]);
    assert(devfs_register_block_device(&b) == -ENOMEM);
    fail_alloc = false;
    assert(live == 1 && g_device_count == 1 && !devfs_finddir(&root, "sda"));
    assert(devfs_finddir(&root, "tty") == &replacement);
    assert(!strcmp(devfs_readdir(&root, 0)->name, "tty") && !devfs_readdir(&root, 1));

    assert(!devfs_prepare_block_node(&conflict, &nodes[1]));
    expect_rejection(nodes, -EEXIST);
    devfs_discard_block_node(nodes[1]);
    assert(!devfs_prepare_block_node(&a, &nodes[1]));
    expect_rejection(nodes, -EEXIST);
    devfs_discard_block_node(nodes[1]);
    devfs_discard_block_node(nodes[0]);
    assert(!live);

    assert(!devfs_prepare_block_node(&a, &nodes[0]));
    assert(!devfs_prepare_block_node(&b, &nodes[1]));
    first = nodes[0];
    vfs_node_t *second = nodes[1];
    assert(second->permissions == 0440 && second->length == 3584 && second->device_data == &b);
    size_t calls = attempts;
    assert(!devfs_publish_block_nodes(nodes, 2));
    assert(!nodes[0] && !nodes[1] && attempts == calls && live == 2);
    assert(g_device_count == 3 && devfs_finddir(&root, "sda") == first);
    assert(devfs_finddir(&root, "sdb") == second && !strcmp(devfs_readdir(&root, 2)->name, "sdb"));
    assert(devfs_register_block_device(&a) == -EEXIST && live == 2);
    assert(devfs_finddir(&root, "sda") == first);
    assert(!devfs_unregister_device("sda") && !devfs_unregister_device("sdb") && !live);

    /* One free slot: reject the pair, then fill the slot through the wrapper. */
    for (size_t i = 1; i < MAX_DEVFS_ENTRIES - 1; i++) {
        char name[32];
        snprintf(name, sizeof(name), "f%zu", i);
        assert(!devfs_register_device(name, &filler[i]));
    }
    assert(!devfs_prepare_block_node(&a, &nodes[0]));
    assert(!devfs_prepare_block_node(&b, &nodes[1]));
    expect_rejection(nodes, -ENOSPC);
    devfs_discard_block_node(nodes[0]);
    devfs_discard_block_node(nodes[1]);
    assert(!devfs_register_block_device(&a));
    assert(devfs_register_block_device(&b) == -ENOSPC && live == 1);
    assert(devfs_finddir(&root, "sda")->device_data == &a && !devfs_finddir(&root, "sdb"));
    assert(!devfs_unregister_device("sda") && !live);
    puts("PASS DevFS: detached block nodes, ownership, collisions and capacity");
    return 0;
}
