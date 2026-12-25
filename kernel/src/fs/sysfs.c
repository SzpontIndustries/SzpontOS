/*
 * SzpontOS - SysFS (System & Device Virtual Filesystem) Implementation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <fs/sysfs.h>
#include <sched/sched.h>
#include <sched/thread.h>
#include <fs/vfs.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/smp.h>
#include <drivers/pci.h>
#include <drivers/block.h>
#include <drivers/virtio_gpu.h>
#include <drivers/i915/i915_drv.h>
#include <net/net.h>

static vfs_ops_t g_sysfs_dir_ops;
static vfs_ops_t g_sysfs_file_ops;
static vfs_ops_t g_sysfs_symlink_ops;
static vfs_node_t *g_sysfs_root = NULL;
static vfs_node_t *g_block_dir;

static size_t gen_block_mounted(char *buf, size_t size, void *arg) {
    return ksnprintf(buf, size, "%d\n", block_is_mounted(arg));
}

static size_t gen_write_generation(char *buf, size_t size, void *arg) {
    block_device_t *dev = arg;
    return ksnprintf(buf, size, "%lu\n", __atomic_load_n(&dev->write_generation, __ATOMIC_ACQUIRE));
}

static size_t gen_partition_generation(char *buf, size_t size, void *arg) {
    block_device_t *dev = arg;
    return ksnprintf(buf, size, "%lu\n", __atomic_load_n(&dev->partition_generation, __ATOMIC_ACQUIRE));
}

static size_t gen_partition_table(char *buf, size_t size, void *arg) {
    return ksnprintf(buf, size, "%s\n", partition_status_name(block_partition_status(arg)));
}

static size_t gen_gpu_irq_count(char *buf, size_t size, void *arg) {
    (void)arg;
    return ksnprintf(buf, size, "%lu\n", virtio_gpu_get_irq_count());
}

static size_t gen_gpu_irq_vector(char *buf, size_t size, void *arg) {
    (void)arg;
    return ksnprintf(buf, size, "%d\n", virtio_gpu_get_irq_vector());
}

static size_t gen_gpu_wait_sleeps(char *buf, size_t size, void *arg) {
    (void)arg;
    return ksnprintf(buf, size, "%lu\n", virtio_gpu_get_wait_sleeps());
}

static size_t gen_gpu_present_count(char *buf, size_t size, void *arg) {
    (void)arg;
    return ksnprintf(buf, size, "%lu\n", virtio_gpu_get_present_count());
}

static ssize_t sysfs_vfs_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    if (!node || !node->device_data || !buffer)
        return -14; /* -EFAULT */

    sysfs_data_t *data = (sysfs_data_t *)node->device_data;
    char temp[1024];
    const char *src = NULL;
    size_t len = 0;

    if (data->type == SYSFS_NODE_STATIC) {
        src = data->static_content;
        len = data->static_len;
    } else if (data->type == SYSFS_NODE_DYNAMIC) {
        if (!data->dynamic_fn)
            return 0;
        len = data->dynamic_fn(temp, sizeof(temp), data->arg);
        src = temp;
    } else {
        return -21; /* -EISDIR */
    }

    if (!src || (size_t)offset >= len)
        return 0;

    size_t avail = len - (size_t)offset;
    size_t to_copy = (size < avail) ? size : avail;
    memcpy(buffer, src + offset, to_copy);
    return (ssize_t)to_copy;
}

static vfs_dirent_t *sysfs_vfs_readdir(vfs_node_t *node, uint32_t index) {
    if (!node || !node->device_data)
        return NULL;

    sysfs_data_t *data = (sysfs_data_t *)node->device_data;
    if (data->type != SYSFS_NODE_DIR)
        return NULL;

    vfs_dirent_t *de = &sched_get_current_thread()->dirent;
    memset(de, 0, sizeof(*de));
    if (index < 2) {
        de->inode = index + 1;
        de->type = VFS_TYPE_DIRECTORY;
        strcpy(de->name, index ? ".." : ".");
        return de;
    }

    size_t i = index - 2;
    spinlock_acquire(&block_namespace_lock);
    if (i < data->child_count) {
        de->inode = index + 100;
        de->type = data->children[i].node->flags;
        strcpy(de->name, data->children[i].name);
    } else {
        de = NULL;
    }
    spinlock_release(&block_namespace_lock);
    return de;
}

static vfs_node_t *sysfs_finddir_locked(vfs_node_t *node, const char *name) {
    if (!node || !node->device_data || !name)
        return NULL;

    sysfs_data_t *data = (sysfs_data_t *)node->device_data;
    if (data->type != SYSFS_NODE_DIR)
        return NULL;

    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
        return node;

    for (size_t i = 0; i < data->child_count; i++) {
        if (strcmp(data->children[i].name, name) == 0) {
            return data->children[i].node;
        }
    }
    return NULL;
}

static vfs_node_t *sysfs_vfs_finddir(vfs_node_t *node, const char *name) {
    spinlock_acquire(&block_namespace_lock);
    vfs_node_t *child = sysfs_finddir_locked(node, name);
    spinlock_release(&block_namespace_lock);
    return child;
}

static ssize_t sysfs_vfs_readlink(vfs_node_t *node, char *buf, size_t size) {
    if (!node || !node->device_data || !buf || size == 0)
        return -14; /* -EFAULT */

    sysfs_data_t *data = (sysfs_data_t *)node->device_data;
    if (data->type != SYSFS_NODE_SYMLINK)
        return -22; /* -EINVAL */

    size_t len = strlen(data->symlink_target);
    size_t to_copy = (len < size) ? len : size;
    memcpy(buf, data->symlink_target, to_copy);
    return (ssize_t)to_copy;
}

static void sysfs_ops_init(void) {
    static bool init = false;
    if (!init) {
        memset(&g_sysfs_dir_ops, 0, sizeof(vfs_ops_t));
        g_sysfs_dir_ops.readdir = sysfs_vfs_readdir;
        g_sysfs_dir_ops.finddir = sysfs_vfs_finddir;

        memset(&g_sysfs_file_ops, 0, sizeof(vfs_ops_t));
        g_sysfs_file_ops.read = sysfs_vfs_read;

        memset(&g_sysfs_symlink_ops, 0, sizeof(vfs_ops_t));
        g_sysfs_symlink_ops.readlink = sysfs_vfs_readlink;
        init = true;
    }
}

static void sysfs_free_tree(vfs_node_t *node) {
    sysfs_data_t *data = node->device_data;
    for (size_t i = 0; i < data->child_count; i++)
        sysfs_free_tree(data->children[i].node);
    if (data->static_content) kfree(data->static_content);
    /* Dynamic callback arguments belong to the device, not SysFS. */
    kfree(data);
    kfree(node);
}

static vfs_node_t *sysfs_attach(vfs_node_t *parent, vfs_node_t *child) {
    if (!parent) return child;
    /* Other parents are private during construction or boot-only. */
    if (parent == g_block_dir) spinlock_acquire(&block_namespace_lock);
    sysfs_data_t *data = parent->device_data;
    if (!data || data->type != SYSFS_NODE_DIR || data->child_count >= SYSFS_MAX_CHILDREN ||
        strlen(child->name) >= sizeof(data->children[0].name) || sysfs_finddir_locked(parent, child->name)) {
        if (parent == g_block_dir) spinlock_release(&block_namespace_lock);
        sysfs_free_tree(child);
        return NULL;
    }
    sysfs_entry_t *entry = &data->children[data->child_count++];
    strcpy(entry->name, child->name);
    entry->node = child;
    if (parent == g_block_dir) spinlock_release(&block_namespace_lock);
    return child;
}

vfs_node_t *sysfs_create_dir(vfs_node_t *parent, const char *name) {
    sysfs_ops_init();
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node)
        return NULL;

    strncpy(node->name, name, sizeof(node->name) - 1);
    node->flags = VFS_TYPE_DIRECTORY;
    node->permissions = 0555;
    node->ops = &g_sysfs_dir_ops;

    sysfs_data_t *data = (sysfs_data_t *)kzalloc(sizeof(sysfs_data_t));
    if (!data) {
        kfree(node);
        return NULL;
    }
    data->type = SYSFS_NODE_DIR;
    node->device_data = data;

    return sysfs_attach(parent, node);
}

vfs_node_t *sysfs_create_file(vfs_node_t *parent, const char *name, const char *content) {
    sysfs_ops_init();
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node)
        return NULL;

    strncpy(node->name, name, sizeof(node->name) - 1);
    node->flags = VFS_TYPE_FILE;
    node->permissions = 0444;
    node->ops = &g_sysfs_file_ops;

    sysfs_data_t *data = (sysfs_data_t *)kzalloc(sizeof(sysfs_data_t));
    if (!data) {
        kfree(node);
        return NULL;
    }
    data->type = SYSFS_NODE_STATIC;
    data->static_len = content ? strlen(content) : 0;
    data->static_content = content ? strdup(content) : NULL;
    node->length = data->static_len;
    node->device_data = data;

    if (content && !data->static_content) {
        sysfs_free_tree(node);
        return NULL;
    }
    return sysfs_attach(parent, node);
}

vfs_node_t *sysfs_create_dynamic_file(vfs_node_t *parent, const char *name, sysfs_read_func_t fn, void *arg) {
    sysfs_ops_init();
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node)
        return NULL;

    strncpy(node->name, name, sizeof(node->name) - 1);
    node->flags = VFS_TYPE_FILE;
    node->permissions = 0444;
    node->ops = &g_sysfs_file_ops;

    sysfs_data_t *data = (sysfs_data_t *)kzalloc(sizeof(sysfs_data_t));
    if (!data) {
        kfree(node);
        return NULL;
    }
    data->type = SYSFS_NODE_DYNAMIC;
    data->dynamic_fn = fn;
    data->arg = arg;
    node->device_data = data;

    return sysfs_attach(parent, node);
}

vfs_node_t *sysfs_create_symlink(vfs_node_t *parent, const char *name, const char *target) {
    sysfs_ops_init();
    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node)
        return NULL;

    strncpy(node->name, name, sizeof(node->name) - 1);
    node->flags = VFS_TYPE_SYMLINK;
    node->permissions = 0777;
    node->ops = &g_sysfs_symlink_ops;

    sysfs_data_t *data = (sysfs_data_t *)kzalloc(sizeof(sysfs_data_t));
    if (!data) {
        kfree(node);
        return NULL;
    }
    data->type = SYSFS_NODE_SYMLINK;
    if (target) {
        strncpy(data->symlink_target, target, sizeof(data->symlink_target) - 1);
    }
    node->device_data = data;

    return sysfs_attach(parent, node);
}

/* =========================================================================
 * Dynamic Content Generators
 * ========================================================================= */

static size_t gen_cpu_range(char *buf, size_t max_len, void *arg) {
    (void)arg;
    uint32_t count = smp_get_cpu_count();
    if (count <= 1)
        return ksnprintf(buf, max_len, "0\n");
    return ksnprintf(buf, max_len, "0-%u\n", count - 1);
}

static size_t gen_pci_vendor(char *buf, size_t max_len, void *arg) {
    pci_device_t *pdev = (pci_device_t *)arg;
    return ksnprintf(buf, max_len, "0x%04x\n", pdev->vendor_id);
}

static size_t gen_pci_device(char *buf, size_t max_len, void *arg) {
    pci_device_t *pdev = (pci_device_t *)arg;
    uint16_t dev_id = pdev->device_id;
    if (pdev->vendor_id == 0x8086) {
        if (i915_get_device_gen(dev_id) >= INTEL_GEN9) {
            dev_id = 0x22b0; /* Alias Gen9+ Intel to Gen8 Cherryview for Mesa crocus driver compatibility */
        }
    }
    return ksnprintf(buf, max_len, "0x%04x\n", dev_id);
}

static size_t gen_pci_class(char *buf, size_t max_len, void *arg) {
    pci_device_t *pdev = (pci_device_t *)arg;
    return ksnprintf(buf, max_len, "0x%02x%02x%02x\n", pdev->class_code, pdev->subclass, pdev->prog_if);
}

static size_t gen_net_address(char *buf, size_t max_len, void *arg) {
    netif_t *nif = (netif_t *)arg;
    return ksnprintf(buf, max_len, "%02x:%02x:%02x:%02x:%02x:%02x\n",
                     nif->mac[0], nif->mac[1], nif->mac[2],
                     nif->mac[3], nif->mac[4], nif->mac[5]);
}

static size_t gen_net_operstate(char *buf, size_t max_len, void *arg) {
    netif_t *nif = (netif_t *)arg;
    bool is_up = (nif->flags & NETIF_FLAG_UP) != 0;
    return ksnprintf(buf, max_len, "%s\n", is_up ? "up" : "down");
}

static bool valid_block_name(const char *name) {
    size_t len = strnlen(name, BLOCK_DEV_NAME_LEN);
    return len && len < BLOCK_DEV_NAME_LEN && len < sizeof(((sysfs_entry_t *)0)->name) &&
           strcmp(name, ".") && strcmp(name, "..") && !strchr(name, '/');
}

int sysfs_prepare_block_tree(block_device_t *dev, vfs_node_t **out) {
    if (!out) return -22;
    *out = NULL;
    if (!dev || !valid_block_name(dev->name) || (dev->parent && !valid_block_name(dev->parent->name)))
        return -22; /* -EINVAL */

    vfs_node_t *disk = sysfs_create_dir(NULL, dev->name);
    if (!disk) return -12;
    vfs_node_t *queue = sysfs_create_dir(disk, "queue");
    if (!queue) goto fail;

    /* Linux reports both size and start in 512-byte units. */
    size_t units = dev->sector_size / 512;
    char value[48];
    ksnprintf(value, sizeof(value), "%lu\n", dev->sector_count * units);
    if (!sysfs_create_file(disk, "size", value) ||
        !sysfs_create_file(disk, "ro", dev->read_only ? "1\n" : "0\n") ||
        !sysfs_create_dynamic_file(disk, "mounted", gen_block_mounted, dev)) goto fail;
    if (!dev->parent && (!sysfs_create_dynamic_file(disk, "partition_table", gen_partition_table, dev) ||
                         !sysfs_create_dynamic_file(disk, "write_generation", gen_write_generation, dev) ||
                         !sysfs_create_dynamic_file(disk, "partition_generation", gen_partition_generation, dev)))
        goto fail;
    ksnprintf(value, sizeof(value), "%lu\n", dev->sector_size);
    if (!sysfs_create_file(queue, "logical_block_size", value)) goto fail;
    if (!dev->parent && dev->model[0]) {
        ksnprintf(value, sizeof(value), "%s\n", dev->model);
        if (!sysfs_create_file(disk, "model", value)) goto fail;
    }
    if (dev->parent) {
        ksnprintf(value, sizeof(value), "%s\n", dev->parent->name);
        if (!sysfs_create_file(disk, "parent", value)) goto fail;
        ksnprintf(value, sizeof(value), "%u\n", dev->partition);
        if (!sysfs_create_file(disk, "partition", value)) goto fail;
        ksnprintf(value, sizeof(value), "%lu\n", dev->start_lba * units);
        if (!sysfs_create_file(disk, "start", value)) goto fail;
        if (dev->partuuid[0]) {
            ksnprintf(value, sizeof(value), "%s\n", dev->partuuid);
            if (!sysfs_create_file(disk, "partuuid", value)) goto fail;
        }
    }
    sysfs_data_t *data = disk->device_data;
    data->arg = dev; /* Stable identity for transactional partition replacement. */
    data->prepared_block = true;
    *out = disk;
    return 0;

fail:
    sysfs_free_tree(disk);
    return -12; /* -ENOMEM */
}

void sysfs_discard_block_tree(vfs_node_t *tree) {
    if (tree) sysfs_free_tree(tree);
}

static bool old_block_tree(const vfs_node_t *tree, const block_device_t *disk) {
    if (!disk || !tree || tree->ops != &g_sysfs_dir_ops) return false;
    const sysfs_data_t *data = tree->device_data;
    const block_device_t *dev = data->arg;
    return dev && dev->parent == disk;
}

int sysfs_validate_block_trees_locked(vfs_node_t **trees, size_t count, const block_device_t *replace) {
    if (!count) return 0;
    if (!trees) return -22;
    if (!g_block_dir) return -19; /* -ENODEV */
    sysfs_data_t *dir = g_block_dir->device_data;
    size_t available = SYSFS_MAX_CHILDREN - dir->child_count;
    if (replace) for (size_t i = 0; i < dir->child_count; ++i)
        if (old_block_tree(dir->children[i].node, replace)) ++available;
    if (count > available) return -28; /* -ENOSPC */
    for (size_t i = 0; i < count; i++) {
        vfs_node_t *tree = trees[i];
        if (!tree || tree->ops != &g_sysfs_dir_ops || !valid_block_name(tree->name)) return -22;
        sysfs_data_t *data = tree->device_data;
        if (!data || !data->prepared_block) return -22;
        vfs_node_t *existing = sysfs_finddir_locked(g_block_dir, tree->name);
        if (existing && !old_block_tree(existing, replace)) return -17; /* -EEXIST */
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(trees[j]->name, tree->name)) return -17;
        }
    }

    return 0;
}

void sysfs_attach_block_trees_locked(vfs_node_t **trees, size_t count, const block_device_t *replace) {
    if (!count) return;
    sysfs_data_t *dir = g_block_dir->device_data;
    if (replace) {
        size_t kept = 0;
        for (size_t i = 0; i < dir->child_count; ++i)
            if (!old_block_tree(dir->children[i].node, replace)) dir->children[kept++] = dir->children[i];
        dir->child_count = kept;
    }
    /* No fallible operations after preflight. Expose the batch in one step. */
    for (size_t i = 0; i < count; i++) {
        sysfs_entry_t *entry = &dir->children[dir->child_count + i];
        sysfs_data_t *data = trees[i]->device_data;
        data->prepared_block = false;
        strcpy(entry->name, trees[i]->name);
        entry->node = trees[i];
        trees[i] = NULL;
    }
    dir->child_count += count;
}

int sysfs_publish_block_trees(vfs_node_t **trees, size_t count) {
    spinlock_acquire(&block_namespace_lock);
    int rc = sysfs_validate_block_trees_locked(trees, count, NULL);
    if (!rc) sysfs_attach_block_trees_locked(trees, count, NULL);
    spinlock_release(&block_namespace_lock);
    return rc;
}

static int sysfs_populate_blocks(void) {
    vfs_node_t *trees[SYSFS_MAX_CHILDREN];
    size_t count = block_device_get_count();
    if (count > SYSFS_MAX_CHILDREN) return -28;
    size_t prepared = 0;
    int rc = 0;
    for (; prepared < count; prepared++) {
        rc = sysfs_prepare_block_tree(block_device_get_by_index(prepared), &trees[prepared]);
        if (rc) break;
    }
    if (!rc) rc = sysfs_publish_block_trees(trees, count);
    if (rc) {
        while (prepared) sysfs_discard_block_tree(trees[--prepared]);
    }
    return rc;
}

/* =========================================================================
 * SysFS Subsystem Initialization
 * ========================================================================= */

vfs_node_t *sysfs_init(void) {
    sysfs_ops_init();

    g_sysfs_root = sysfs_create_dir(NULL, "sys");
    if (!g_sysfs_root)
        return NULL;

    /* /sys/devices */
    vfs_node_t *devices_dir = sysfs_create_dir(g_sysfs_root, "devices");

    /* /sys/devices/system/cpu */
    vfs_node_t *system_dir = sysfs_create_dir(devices_dir, "system");
    vfs_node_t *cpu_dir = sysfs_create_dir(system_dir, "cpu");
    sysfs_create_dynamic_file(cpu_dir, "online", gen_cpu_range, NULL);
    sysfs_create_dynamic_file(cpu_dir, "present", gen_cpu_range, NULL);
    sysfs_create_dynamic_file(cpu_dir, "possible", gen_cpu_range, NULL);
    sysfs_create_file(cpu_dir, "kernel_max", "63\n");

    uint32_t cpu_count = smp_get_cpu_count();
    for (uint32_t i = 0; i < cpu_count && i < 64; i++) {
        char cpuname[16];
        ksnprintf(cpuname, sizeof(cpuname), "cpu%u", i);
        vfs_node_t *per_cpu = sysfs_create_dir(cpu_dir, cpuname);
        vfs_node_t *topo = sysfs_create_dir(per_cpu, "topology");
        char core_id_str[16];
        ksnprintf(core_id_str, sizeof(core_id_str), "%u\n", i);
        sysfs_create_file(topo, "core_id", core_id_str);
    }

    /* /sys/bus/pci */
    vfs_node_t *bus_dir = sysfs_create_dir(g_sysfs_root, "bus");
    vfs_node_t *pci_bus = sysfs_create_dir(bus_dir, "pci");
    vfs_node_t *pci_devices = sysfs_create_dir(pci_bus, "devices");

    /* Populate detected PCI devices */
    for (pci_device_t *pdev = pci_get_device_list(); pdev; pdev = pdev->next) {
        char dev_slot_name[32];
        ksnprintf(dev_slot_name, sizeof(dev_slot_name), "0000:%02x:%02x.%u",
                  pdev->bus, pdev->slot, pdev->func);
        vfs_node_t *dev_node = sysfs_create_dir(pci_devices, dev_slot_name);
        sysfs_create_dynamic_file(dev_node, "vendor", gen_pci_vendor, pdev);
        sysfs_create_dynamic_file(dev_node, "device", gen_pci_device, pdev);
        sysfs_create_dynamic_file(dev_node, "class", gen_pci_class, pdev);
    }

    /* Find primary GPU PCI device */
    pci_device_t *gpu_pdev = NULL;
    if (virtio_gpu_is_active()) {
        gpu_pdev = virtio_gpu_get_pci_dev();
    }
    if (!gpu_pdev && i915_is_active()) {
        i915_device_t *idev = i915_get_device();
        if (idev) {
            gpu_pdev = idev->pci_dev;
        }
    }
    if (!gpu_pdev) {
        for (pci_device_t *p = pci_get_device_list(); p; p = p->next) {
            if (p->class_code == 0x03) {
                gpu_pdev = p;
                break;
            }
        }
    }

    /* /sys/dev and /sys/dev/char */
    vfs_node_t *dev_root_dir = sysfs_create_dir(g_sysfs_root, "dev");
    vfs_node_t *dev_char_dir = sysfs_create_dir(dev_root_dir, "char");

    /* /sys/dev/char/226:0 (card0) */
    vfs_node_t *dev_char_card0 = sysfs_create_dir(dev_char_dir, "226:0");
    sysfs_create_file(dev_char_card0, "uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\n");
    vfs_node_t *dev_char_card0_device = sysfs_create_dir(dev_char_card0, "device");
    if (gpu_pdev) {
        sysfs_create_dynamic_file(dev_char_card0_device, "vendor", gen_pci_vendor, gpu_pdev);
        sysfs_create_dynamic_file(dev_char_card0_device, "device", gen_pci_device, gpu_pdev);
        sysfs_create_dynamic_file(dev_char_card0_device, "class", gen_pci_class, gpu_pdev);
    }
    sysfs_create_file(dev_char_card0_device, "subsystem_vendor", "0x0000\n");
    sysfs_create_file(dev_char_card0_device, "subsystem_device", "0x0000\n");
    sysfs_create_file(dev_char_card0_device, "revision", "0x00\n");
    sysfs_create_file(dev_char_card0_device, "uevent", "MAJOR=226\nMINOR=0\nDEVNAME=dri/card0\n");

    /* /sys/dev/char/226:128 (renderD128) */
    vfs_node_t *dev_char_render128 = sysfs_create_dir(dev_char_dir, "226:128");
    sysfs_create_file(dev_char_render128, "uevent", "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n");
    vfs_node_t *dev_char_render128_device = sysfs_create_dir(dev_char_render128, "device");
    if (gpu_pdev) {
        sysfs_create_dynamic_file(dev_char_render128_device, "vendor", gen_pci_vendor, gpu_pdev);
        sysfs_create_dynamic_file(dev_char_render128_device, "device", gen_pci_device, gpu_pdev);
        sysfs_create_dynamic_file(dev_char_render128_device, "class", gen_pci_class, gpu_pdev);
    }
    sysfs_create_file(dev_char_render128_device, "subsystem_vendor", "0x0000\n");
    sysfs_create_file(dev_char_render128_device, "subsystem_device", "0x0000\n");
    sysfs_create_file(dev_char_render128_device, "revision", "0x00\n");
    sysfs_create_file(dev_char_render128_device, "uevent", "MAJOR=226\nMINOR=128\nDEVNAME=dri/renderD128\n");

    /* /sys/class */
    vfs_node_t *class_dir = sysfs_create_dir(g_sysfs_root, "class");

    /* /sys/class/drm */
    vfs_node_t *drm_class = sysfs_create_dir(class_dir, "drm");
    vfs_node_t *card0 = sysfs_create_dir(drm_class, "card0");
    if (virtio_gpu_is_active()) {
        sysfs_create_dynamic_file(card0, "irq_count", gen_gpu_irq_count, NULL);
        sysfs_create_dynamic_file(card0, "irq_vector", gen_gpu_irq_vector, NULL);
        sysfs_create_dynamic_file(card0, "wait_sleeps", gen_gpu_wait_sleeps, NULL);
        sysfs_create_dynamic_file(card0, "present_count", gen_gpu_present_count, NULL);
    }
    sysfs_create_file(card0, "dev", "226:0\n");
    vfs_node_t *class_card0_device = sysfs_create_dir(card0, "device");
    if (gpu_pdev) {
        sysfs_create_dynamic_file(class_card0_device, "vendor", gen_pci_vendor, gpu_pdev);
        sysfs_create_dynamic_file(class_card0_device, "device", gen_pci_device, gpu_pdev);
    }
    sysfs_create_file(class_card0_device, "subsystem_vendor", "0x0000\n");
    sysfs_create_file(class_card0_device, "subsystem_device", "0x0000\n");
    sysfs_create_file(class_card0_device, "revision", "0x00\n");

    vfs_node_t *render128 = sysfs_create_dir(drm_class, "renderD128");
    sysfs_create_file(render128, "dev", "226:128\n");
    vfs_node_t *class_render128_device = sysfs_create_dir(render128, "device");
    if (gpu_pdev) {
        sysfs_create_dynamic_file(class_render128_device, "vendor", gen_pci_vendor, gpu_pdev);
        sysfs_create_dynamic_file(class_render128_device, "device", gen_pci_device, gpu_pdev);
    }
    sysfs_create_file(class_render128_device, "subsystem_vendor", "0x0000\n");
    sysfs_create_file(class_render128_device, "subsystem_device", "0x0000\n");
    sysfs_create_file(class_render128_device, "revision", "0x00\n");

    g_block_dir = class_dir ? sysfs_create_dir(class_dir, "block") : NULL;
    int rc = g_block_dir ? sysfs_populate_blocks() : -12;
    if (rc) klog_warn("SysFS: cannot populate /sys/class/block (%d)", rc);

    /* /sys/class/net */
    vfs_node_t *net_class = sysfs_create_dir(class_dir, "net");
    for (netif_t *nif = netif_get_list(); nif; nif = nif->next) {
        vfs_node_t *nif_dir = sysfs_create_dir(net_class, nif->name);
        sysfs_create_dynamic_file(nif_dir, "address", gen_net_address, nif);
        sysfs_create_dynamic_file(nif_dir, "operstate", gen_net_operstate, nif);
        sysfs_create_file(nif_dir, "mtu", (nif->flags & NETIF_FLAG_LOOPBACK) ? "65536\n" : "1500\n");
    }

    /* /sys/kernel */
    vfs_node_t *kernel_dir = sysfs_create_dir(g_sysfs_root, "kernel");
    sysfs_create_file(kernel_dir, "uevent_seqnum", "1\n");

    klog_info("SysFS: Virtual System Filesystem initialized at /sys");
    return g_sysfs_root;
}
