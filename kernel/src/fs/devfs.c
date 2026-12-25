#include <fs/devfs.h>
#include <fs/pipe.h>
#include <arch/x86_64/io.h>
#include <drivers/serial.h>
#include <drivers/framebuffer.h>
#include <drivers/keyboard.h>
#include <drivers/mouse.h>
#include <drivers/ps2_mouse.h>
#include <drivers/speaker.h>
#include <drivers/tty.h>
#include <drivers/drm.h>
#include <sched/sched.h>
#include <sched/thread.h>
#include <sched/process.h>
#include <kernel/signal.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

#define MAX_DEVFS_ENTRIES 1024
#define MAX_DIR_ENTRIES 512

typedef struct devfs_entry {
    char name[32];
    vfs_node_t *node;
} devfs_entry_t;

typedef struct devfs_dir_data {
    devfs_entry_t entries[MAX_DIR_ENTRIES];
    size_t count;
} devfs_dir_data_t;

static vfs_node_t *g_devfs_root = NULL;
static devfs_entry_t g_devices[MAX_DEVFS_ENTRIES];
static size_t g_device_count = 0;

static vfs_ops_t g_devfs_dir_ops;
static vfs_ops_t g_null_ops;
static vfs_ops_t g_zero_ops;
static vfs_ops_t g_serial_ops;
static vfs_ops_t g_tty_ops;
static vfs_ops_t g_psaux_ops;
static vfs_ops_t g_speaker_ops;
static vfs_ops_t g_drm_ops;
static vfs_ops_t g_drm_render_ops;

/* /dev/null */
static ssize_t devfs_null_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(size);
    UNUSED(buffer);
    return 0; /* EOF */
}

static ssize_t devfs_null_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(buffer);
    return (ssize_t)size; /* Discarded */
}

/* /dev/zero */
static ssize_t devfs_zero_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    if (buffer)
        memset(buffer, 0, size);
    return (ssize_t)size;
}

static ssize_t devfs_zero_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(buffer);
    return (ssize_t)size;
}

/* /dev/serial */
static ssize_t devfs_serial_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    if (!buffer || size == 0)
        return 0;

    while (!serial_received()) {
        process_t *curr = sched_get_current_process();
        thread_t *self = sched_get_current_thread();
        uint32_t pend = curr ? curr->pending_signals : 0;
        uint32_t mask = 0;
        if (self) {
            pend |= self->thread_pending;
            mask = self->blocked_signals;
        }
        if (pend & ~mask) {
            return -4; /* -EINTR */
        }
        thread_sleep(2);
    }

    char *buf = (char *)buffer;
    buf[0] = (char)inb(COM1_PORT);
    size_t count = 1;
    while (count < size && serial_received()) {
        buf[count++] = (char)inb(COM1_PORT);
    }
    return (ssize_t)count;
}

static ssize_t devfs_serial_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    if (buffer && size > 0) {
        serial_write((const char *)buffer, size);
    }
    return (ssize_t)size;
}

/* /dev/tty & /dev/console */
static ssize_t devfs_tty_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return tty_read(buffer, size);
}

static ssize_t devfs_tty_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return tty_write(buffer, size);
}

static int devfs_tty_open(vfs_node_t *node, uint32_t flags) {
    UNUSED(flags);
    UNUSED(node);
    return 0;
}

static int devfs_tty_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    UNUSED(node);
    return tty_ioctl(request, (void *)arg);
}

/* /dev/psaux (PS/2 Mouse) */
static ssize_t devfs_psaux_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return ps2_mouse_devfs_read(buffer, size);
}

static ssize_t devfs_psaux_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(buffer);
    return (ssize_t)size;
}

/* /dev/mouse (Universal Mouse) */
static ssize_t devfs_mouse_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return mouse_devfs_read(buffer, size);
}

static ssize_t devfs_mouse_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    UNUSED(buffer);
    return (ssize_t)size;
}

/* /dev/speaker */
static ssize_t devfs_speaker_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    if (!buffer || size < sizeof(uint32_t))
        return 0;
    uint32_t freq = *(const uint32_t *)buffer;
    speaker_beep(freq, 100);
    return (ssize_t)size;
}

/* /dev/dri/card0 & DRM operations */
static int devfs_drm_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    UNUSED(node);
    return drm_ioctl(request, (void *)arg);
}

static int devfs_drm_render_ioctl(vfs_node_t *node, uint64_t request, uintptr_t arg) {
    UNUSED(node);
    return drm_render_ioctl(request, (void *)arg);
}

static ssize_t devfs_drm_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    UNUSED(node);
    UNUSED(offset);
    return drm_read(buffer, size);
}

static int devfs_drm_mmap(vfs_node_t *node, void *addr, size_t length, int prot, int flags, off_t offset, void **out_vaddr) {
    UNUSED(node);
    return drm_mmap(addr, length, prot, flags, offset, out_vaddr);
}

static int devfs_drm_close(vfs_node_t *node) {
    UNUSED(node);
    return drm_release();
}

/* The syscall layer supplies kernel buffers for block-device I/O. */
static ssize_t devfs_block_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    return block_read_bytes(node->device_data, offset, size, buffer);
}

static ssize_t devfs_block_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    return block_write_bytes(node->device_data, offset, size, buffer);
}

static int devfs_block_fsync(vfs_node_t *node) {
    return block_flush(node->device_data);
}

static vfs_ops_t g_block_ops = {
    .read = devfs_block_read,
    .write = devfs_block_write,
    .fsync = devfs_block_fsync,
};

/* DevFS directory operations */
static struct vfs_dirent *devfs_readdir(vfs_node_t *node, uint32_t index) {
    if (!node)
        return NULL;

    vfs_dirent_t *out = &sched_get_current_thread()->dirent;
    spinlock_acquire(&block_namespace_lock);
    devfs_entry_t *entry = NULL;
    if (node == g_devfs_root) {
        if (index < g_device_count) entry = &g_devices[index];
    } else {
        devfs_dir_data_t *data = node->device_data;
        if (data && index < data->count) entry = &data->entries[index];
    }
    if (entry) {
        memset(out, 0, sizeof(*out));
        strncpy(out->name, entry->name[0] ? entry->name : entry->node->name, sizeof(out->name) - 1);
        out->inode = entry->node->inode;
        out->type = entry->node->flags;
    }
    spinlock_release(&block_namespace_lock);
    return entry ? out : NULL;
}

static vfs_node_t *devfs_lookup_root_locked(const char *name) {
    for (size_t i = 0; i < g_device_count; i++) {
        if (!strcmp(g_devices[i].name, name) || !strcmp(g_devices[i].node->name, name))
            return g_devices[i].node;
    }
    return NULL;
}

static vfs_node_t *devfs_finddir_locked(vfs_node_t *node, const char *name) {
    if (!node || !name)
        return NULL;

    if (node == g_devfs_root)
        return devfs_lookup_root_locked(name);

    devfs_dir_data_t *dir_data = (devfs_dir_data_t *)node->device_data;
    if (dir_data) {
        for (size_t i = 0; i < dir_data->count; i++) {
            if (strcmp(dir_data->entries[i].name, name) == 0 || strcmp(dir_data->entries[i].node->name, name) == 0) {
                return dir_data->entries[i].node;
            }
        }
    }
    return NULL;
}

static vfs_node_t *devfs_finddir(vfs_node_t *node, const char *name) {
    spinlock_acquire(&block_namespace_lock);
    vfs_node_t *result = devfs_finddir_locked(node, name);
    spinlock_release(&block_namespace_lock);
    return result;
}

static int devfs_register_device_locked(const char *name, vfs_node_t *node);

vfs_node_t *devfs_mkdir(const char *name) {
    if (!name)
        return NULL;

    /* Check if already exists */
    vfs_node_t *existing = devfs_finddir(g_devfs_root, name);
    if (existing)
        return existing->ops == &g_devfs_dir_ops ? existing : NULL;

    vfs_node_t *dir_node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!dir_node)
        return NULL;

    strncpy(dir_node->name, name, sizeof(dir_node->name) - 1);
    dir_node->flags = VFS_TYPE_DIRECTORY;
    dir_node->permissions = 0755;
    dir_node->ops = &g_devfs_dir_ops;

    devfs_dir_data_t *data = (devfs_dir_data_t *)kzalloc(sizeof(devfs_dir_data_t));
    dir_node->device_data = data;

    spinlock_acquire(&block_namespace_lock);
    existing = devfs_lookup_root_locked(name);
    if (!existing && data && !devfs_register_device_locked(name, dir_node)) existing = dir_node;
    spinlock_release(&block_namespace_lock);
    if (existing != dir_node) {
        if (data) kfree(data);
        kfree(dir_node);
    }
    return existing && existing->ops == &g_devfs_dir_ops ? existing : NULL;
}

static int devfs_register_device_in_dir_locked(vfs_node_t *dir, const char *name, vfs_node_t *node) {
    if (!dir || dir->ops != &g_devfs_dir_ops || !name || !node)
        return -1;

    devfs_dir_data_t *data = (devfs_dir_data_t *)dir->device_data;
    if (!data)
        return -1;

    for (size_t i = 0; i < data->count; i++) {
        if (strcmp(data->entries[i].name, name) == 0) {
            strncpy(node->name, name, sizeof(node->name) - 1);
            if (!node->permissions) {
                node->permissions = 0666;
            }
            data->entries[i].node = node;
            return 0;
        }
    }

    if (data->count >= MAX_DIR_ENTRIES)
        return -1;

    strncpy(data->entries[data->count].name, name, sizeof(data->entries[data->count].name) - 1);
    strncpy(node->name, name, sizeof(node->name) - 1);
    if (!node->permissions) {
        node->permissions = 0666;
    }
    data->entries[data->count++].node = node;
    return 0;
}

int devfs_register_device_in_dir(vfs_node_t *dir, const char *name, vfs_node_t *node) {
    spinlock_acquire(&block_namespace_lock);
    int result = devfs_register_device_in_dir_locked(dir, name, node);
    spinlock_release(&block_namespace_lock);
    return result;
}

static int devfs_register_device_locked(const char *name, vfs_node_t *node) {
    if (!name || !node)
        return -1;

    for (size_t i = 0; i < g_device_count; i++) {
        if (strcmp(g_devices[i].name, name) == 0) {
            if (g_devices[i].node->ops == &g_block_ops) return -17;
            strncpy(node->name, name, sizeof(node->name) - 1);
            if (!node->permissions) {
                node->permissions = 0666;
            }
            g_devices[i].node = node;
            return 0;
        }
    }

    if (g_device_count >= MAX_DEVFS_ENTRIES)
        return -1;

    strncpy(g_devices[g_device_count].name, name, sizeof(g_devices[g_device_count].name) - 1);
    strncpy(node->name, name, sizeof(node->name) - 1);
    if (!node->permissions) {
        node->permissions = 0666;
    }
    g_devices[g_device_count++].node = node;
    return 0;
}

int devfs_register_device(const char *name, vfs_node_t *node) {
    spinlock_acquire(&block_namespace_lock);
    int result = devfs_register_device_locked(name, node);
    spinlock_release(&block_namespace_lock);
    return result;
}

int devfs_register_device_path(const char *path, vfs_node_t *node) {
    if (!path || !node)
        return -1;

    const char *slash = strchr(path, '/');
    if (!slash) {
        return devfs_register_device(path, node);
    }

    char dir_name[32];
    size_t dlen = (size_t)(slash - path);
    if (dlen >= sizeof(dir_name))
        dlen = sizeof(dir_name) - 1;
    memcpy(dir_name, path, dlen);
    dir_name[dlen] = '\0';

    const char *file_name = slash + 1;

    vfs_node_t *dir = devfs_mkdir(dir_name);
    if (!dir)
        return -1;

    return devfs_register_device_in_dir(dir, file_name, node);
}

static int devfs_unregister_device_in_dir_locked(vfs_node_t *dir, const char *name, bool free_node) {
    if (!dir || dir->ops != &g_devfs_dir_ops || !name)
        return -1;
    devfs_dir_data_t *data = (devfs_dir_data_t *)dir->device_data;
    if (!data)
        return -1;
    for (size_t i = 0; i < data->count; i++) {
        if (strcmp(data->entries[i].name, name) == 0 ||
            (data->entries[i].node && strcmp(data->entries[i].node->name, name) == 0)) {
            vfs_node_t *node = data->entries[i].node;
            data->entries[i] = data->entries[data->count - 1];
            data->count--;
            if (free_node && node) {
                kfree(node);
            }
            return 0;
        }
    }
    return -1;
}

int devfs_unregister_device_in_dir(vfs_node_t *dir, const char *name, bool free_node) {
    spinlock_acquire(&block_namespace_lock);
    int result = devfs_unregister_device_in_dir_locked(dir, name, free_node);
    spinlock_release(&block_namespace_lock);
    return result;
}

int devfs_unregister_device_path(const char *path) {
    if (!path)
        return -1;
    const char *slash = strchr(path, '/');
    if (!slash) {
        return devfs_unregister_device(path);
    }
    char dir_name[32];
    size_t dlen = (size_t)(slash - path);
    if (dlen >= sizeof(dir_name))
        dlen = sizeof(dir_name) - 1;
    memcpy(dir_name, path, dlen);
    dir_name[dlen] = '\0';
    const char *file_name = slash + 1;
    vfs_node_t *dir = devfs_finddir(g_devfs_root, dir_name);
    if (!dir)
        return -1;
    return devfs_unregister_device_in_dir(dir, file_name, false);
}

static int devfs_unregister_device_locked(const char *name) {
    if (!name)
        return -1;
    for (size_t i = 0; i < g_device_count; i++) {
        if (strcmp(g_devices[i].name, name) == 0 ||
            (g_devices[i].node && strcmp(g_devices[i].node->name, name) == 0)) {
            vfs_node_t *node = g_devices[i].node;
            if (node->ops == &g_block_ops && node->device_data &&
                block_device_get(node->name) == node->device_data) return -16;
            g_devices[i] = g_devices[g_device_count - 1];
            g_device_count--;
            if (node) {
                kfree(node);
            }
            return 0;
        }
    }
    return -1;
}

int devfs_unregister_device(const char *name) {
    spinlock_acquire(&block_namespace_lock);
    int result = devfs_unregister_device_locked(name);
    spinlock_release(&block_namespace_lock);
    return result;
}

int devfs_prepare_block_node(block_device_t *bdev, vfs_node_t **out) {
    if (!out) return -22;
    *out = NULL;
    if (!bdev || !bdev->name[0]) return -22;
    size_t len = strnlen(bdev->name, sizeof(bdev->name));
    if (len == sizeof(bdev->name) || len >= sizeof(g_devices[0].name)) return -22;

    vfs_node_t *node = kzalloc(sizeof(*node));
    if (!node) return -12; /* -ENOMEM */
    memcpy(node->name, bdev->name, len + 1);
    node->flags = VFS_TYPE_BLOCKDEVICE;
    node->length = bdev->sector_count * bdev->sector_size;
    node->permissions = bdev->read_only ? 0440 : 0660;
    node->uid = 0;
    node->gid = 0;
    node->device_data = bdev;
    node->ops = &g_block_ops;

    *out = node;
    return 0;
}

void devfs_discard_block_node(vfs_node_t *node) {
    if (node) kfree(node);
}

static bool old_block_node(const vfs_node_t *node, const block_device_t *disk) {
    if (!disk || !node || node->ops != &g_block_ops) return false;
    const block_device_t *dev = node->device_data;
    return dev && dev->parent == disk;
}

int devfs_validate_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace) {
    if (count && !nodes) return -22;
    size_t available = MAX_DEVFS_ENTRIES - g_device_count;
    if (replace) for (size_t i = 0; i < g_device_count; ++i)
        if (old_block_node(g_devices[i].node, replace)) ++available;
    if (count > available) return -28; /* -ENOSPC */
    for (size_t i = 0; i < count; i++) {
        vfs_node_t *node = nodes[i];
        if (!node || node->flags != VFS_TYPE_BLOCKDEVICE || node->ops != &g_block_ops ||
            !node->device_data || !node->name[0] ||
            strnlen(node->name, sizeof(g_devices[0].name)) == sizeof(g_devices[0].name))
            return -22; /* -EINVAL */
        vfs_node_t *existing = devfs_lookup_root_locked(node->name);
        if (existing && !old_block_node(existing, replace)) return -17; /* -EEXIST */
        for (size_t j = 0; j < i; j++) {
            if (!strcmp(nodes[j]->name, node->name)) return -17;
        }
    }

    return 0;
}

void devfs_attach_block_nodes_locked(vfs_node_t **nodes, size_t count, const block_device_t *replace) {
    if (replace) {
        /* Old opens still point at the revoked, kernel-lifetime nodes. */
        size_t kept = 0;
        for (size_t i = 0; i < g_device_count; ++i)
            if (!old_block_node(g_devices[i].node, replace)) g_devices[kept++] = g_devices[i];
        g_device_count = kept;
    }
    for (size_t i = 0; i < count; i++) {
        devfs_entry_t *entry = &g_devices[g_device_count + i];
        strcpy(entry->name, nodes[i]->name);
        entry->node = nodes[i];
        nodes[i] = NULL;
    }
    g_device_count += count;
}

int devfs_publish_block_nodes(vfs_node_t **nodes, size_t count) {
    spinlock_acquire(&block_namespace_lock);
    int rc = devfs_validate_block_nodes_locked(nodes, count, NULL);
    if (!rc) devfs_attach_block_nodes_locked(nodes, count, NULL);
    spinlock_release(&block_namespace_lock);
    return rc;
}

int devfs_register_block_device(block_device_t *bdev) {
    if (!bdev) return -1;
    vfs_node_t *node;
    int rc = devfs_prepare_block_node(bdev, &node);
    if (rc) return rc;
    rc = devfs_publish_block_nodes(&node, 1);
    if (rc) devfs_discard_block_node(node);
    return rc;
}

vfs_ops_t *devfs_find_ops_for_rdev(uint32_t flags, uint32_t rdev) {
    if (flags == VFS_TYPE_BLOCKDEVICE)
        return &g_block_ops;

    uint32_t maj = (rdev >> 8) & 0xff;
    uint32_t min = rdev & 0xff;

    /* DRM */
    if (maj == 226) {
        if (min >= 128)
            return &g_drm_render_ops;
        return &g_drm_ops;
    }
    /* null, zero */
    if (maj == 1) {
        if (min == 3)
            return &g_null_ops;
        if (min == 5)
            return &g_zero_ops;
    }
    /* tty, serial */
    if (maj == 4) {
        if (min == 64)
            return &g_serial_ops;
        return &g_tty_ops;
    }
    if (maj == 5)
        return &g_tty_ops;
    /* psaux, speaker */
    if (maj == 10) {
        if (min == 1)
            return &g_psaux_ops;
        if (min == 2)
            return &g_speaker_ops;
    }

    vfs_ops_t *ops = &g_null_ops;
    spinlock_acquire(&block_namespace_lock);
    for (size_t i = 0; i < g_device_count; i++) {
        if (g_devices[i].node && g_devices[i].node->rdev == rdev && g_devices[i].node->ops) {
            ops = g_devices[i].node->ops;
            break;
        }
    }

    spinlock_release(&block_namespace_lock);
    return ops;
}

static int devfs_dir_mknod(vfs_node_t *parent, const char *name, mode_t mode, dev_t dev) {
    if (!parent || !name)
        return -22;

    process_t *proc = sched_get_current_process();
    if (S_ISCHR(mode) || S_ISBLK(mode)) {
        if (proc && proc->euid != 0)
            return -1; /* -EPERM */
    }

    if (parent->ops && parent->ops->finddir) {
        if (parent->ops->finddir(parent, name) != NULL)
            return -17; /* -EEXIST */
    }

    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node)
        return -12; /* -ENOMEM */

    strncpy(node->name, name, sizeof(node->name) - 1);
    if (S_ISCHR(mode)) {
        node->flags = VFS_TYPE_CHARDEVICE;
    } else if (S_ISBLK(mode)) {
        node->flags = VFS_TYPE_BLOCKDEVICE;
    } else if (S_ISFIFO(mode)) {
        node->flags = VFS_TYPE_PIPE;
    } else {
        node->flags = VFS_TYPE_FILE;
    }

    node->permissions = (mode & 07777);
    node->uid = proc ? proc->euid : 0;
    node->gid = proc ? proc->egid : 0;
    node->rdev = (uint32_t)dev;

    if (node->flags == VFS_TYPE_PIPE) {
        pipe_chan_t *p = (pipe_chan_t *)kzalloc(sizeof(pipe_chan_t));
        if (p) {
            p->readers = 1;
            p->writers = 1;
            node->device_data = p;
            node->ops = &g_fifo_ops;
        }
    } else {
        node->ops = devfs_find_ops_for_rdev(node->flags, (uint32_t)dev);
    }

    int rc = parent == g_devfs_root ? devfs_register_device(name, node)
                                    : devfs_register_device_in_dir(parent, name, node);
    if (rc) {
        if (node->device_data) kfree(node->device_data);
        kfree(node);
    }
    return rc;
}

void devfs_init(void) {
    g_devfs_dir_ops.readdir = devfs_readdir;
    g_devfs_dir_ops.finddir = devfs_finddir;
    g_devfs_dir_ops.mknod = devfs_dir_mknod;

    g_null_ops.read = devfs_null_read;
    g_null_ops.write = devfs_null_write;

    g_zero_ops.read = devfs_zero_read;
    g_zero_ops.write = devfs_zero_write;

    g_serial_ops.read = devfs_serial_read;
    g_serial_ops.write = devfs_serial_write;
    g_serial_ops.open = devfs_tty_open;
    g_serial_ops.ioctl = devfs_tty_ioctl;

    g_tty_ops.read = devfs_tty_read;
    g_tty_ops.write = devfs_tty_write;
    g_tty_ops.open = devfs_tty_open;
    g_tty_ops.ioctl = devfs_tty_ioctl;

    g_psaux_ops.read = devfs_psaux_read;
    g_psaux_ops.write = devfs_psaux_write;

    static vfs_ops_t g_mouse_ops;
    g_mouse_ops.read = devfs_mouse_read;
    g_mouse_ops.write = devfs_mouse_write;

    g_speaker_ops.write = devfs_speaker_write;

    g_drm_ops.ioctl = devfs_drm_ioctl;
    g_drm_ops.mmap = devfs_drm_mmap;
    g_drm_ops.read = devfs_drm_read;
    g_drm_ops.close = devfs_drm_close;

    g_drm_render_ops.ioctl = devfs_drm_render_ioctl;
    g_drm_render_ops.mmap = devfs_drm_mmap;
    g_drm_render_ops.read = devfs_drm_read;

    g_devfs_root = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    strcpy(g_devfs_root->name, "dev");
    g_devfs_root->flags = VFS_TYPE_DIRECTORY;
    g_devfs_root->permissions = 0755;
    g_devfs_root->ops = &g_devfs_dir_ops;

    /* Register standard character device nodes */
    vfs_node_t *null_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    null_dev->flags = VFS_TYPE_CHARDEVICE;
    null_dev->permissions = 0666;
    null_dev->rdev = (1 << 8) | 3;
    null_dev->ops = &g_null_ops;
    devfs_register_device("null", null_dev);

    vfs_node_t *zero_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    zero_dev->flags = VFS_TYPE_CHARDEVICE;
    zero_dev->permissions = 0666;
    zero_dev->rdev = (1 << 8) | 5;
    zero_dev->ops = &g_zero_ops;
    devfs_register_device("zero", zero_dev);

    vfs_node_t *serial_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    serial_dev->flags = VFS_TYPE_CHARDEVICE;
    serial_dev->permissions = 0666;
    serial_dev->rdev = (4 << 8) | 64;
    serial_dev->ops = &g_serial_ops;
    devfs_register_device("serial", serial_dev);

    vfs_node_t *tty_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    tty_dev->flags = VFS_TYPE_CHARDEVICE;
    tty_dev->permissions = 0666;
    tty_dev->rdev = (5 << 8) | 0;
    tty_dev->ops = &g_tty_ops;
    devfs_register_device("tty", tty_dev);
    tty_register_poll_node(tty_dev);

    vfs_node_t *console_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    console_dev->flags = VFS_TYPE_CHARDEVICE;
    console_dev->permissions = 0666;
    console_dev->rdev = (5 << 8) | 1;
    console_dev->ops = &g_tty_ops;
    devfs_register_device("console", console_dev);
    tty_register_poll_node(console_dev);

    vfs_node_t *tty0_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    tty0_dev->flags = VFS_TYPE_CHARDEVICE;
    tty0_dev->permissions = 0666;
    tty0_dev->rdev = (4 << 8) | 0;
    tty0_dev->ops = &g_tty_ops;
    devfs_register_device("tty0", tty0_dev);
    tty_register_poll_node(tty0_dev);

    vfs_node_t *tty1_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    tty1_dev->flags = VFS_TYPE_CHARDEVICE;
    tty1_dev->permissions = 0666;
    tty1_dev->rdev = (4 << 8) | 1;
    tty1_dev->ops = &g_tty_ops;
    devfs_register_device("tty1", tty1_dev);
    tty_register_poll_node(tty1_dev);

    vfs_node_t *psaux_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    psaux_dev->flags = VFS_TYPE_CHARDEVICE;
    psaux_dev->permissions = 0660;
    psaux_dev->rdev = (10 << 8) | 1;
    psaux_dev->ops = &g_psaux_ops;
    devfs_register_device("psaux", psaux_dev);

    vfs_node_t *mouse_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    mouse_dev->flags = VFS_TYPE_CHARDEVICE;
    mouse_dev->permissions = 0660;
    mouse_dev->rdev = (10 << 8) | 1;
    mouse_dev->ops = &g_mouse_ops;
    devfs_register_device("mouse", mouse_dev);

    vfs_node_t *speaker_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    speaker_dev->flags = VFS_TYPE_CHARDEVICE;
    speaker_dev->permissions = 0666;
    speaker_dev->rdev = (10 << 8) | 2;
    speaker_dev->ops = &g_speaker_ops;
    devfs_register_device("speaker", speaker_dev);

    /* Initialize and register DRM / KMS device nodes */
    drm_init();

    vfs_node_t *card0_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    card0_dev->flags = VFS_TYPE_CHARDEVICE;
    card0_dev->permissions = 0666;
    card0_dev->rdev = (226 << 8) | 0;
    card0_dev->ops = &g_drm_ops;
    devfs_register_device_path("dri/card0", card0_dev);

    vfs_node_t *render_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    render_dev->flags = VFS_TYPE_CHARDEVICE;
    render_dev->permissions = 0666;
    render_dev->rdev = (226 << 8) | 128;
    render_dev->ops = &g_drm_render_ops;
    devfs_register_device_path("dri/renderD128", render_dev);

    vfs_node_t *ctrl_dev = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    ctrl_dev->flags = VFS_TYPE_CHARDEVICE;
    ctrl_dev->permissions = 0666;
    ctrl_dev->rdev = (226 << 8) | 64;
    ctrl_dev->ops = &g_drm_ops;
    devfs_register_device_path("dri/controlD64", ctrl_dev);

    /* Aliases */
    vfs_node_t *card0_alias = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    card0_alias->flags = VFS_TYPE_CHARDEVICE;
    card0_alias->permissions = 0666;
    card0_alias->rdev = (226 << 8) | 0;
    card0_alias->ops = &g_drm_ops;
    devfs_register_device("card0", card0_alias);
    drm_set_device_nodes(card0_dev, card0_alias);

    vfs_node_t *render_alias = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    render_alias->flags = VFS_TYPE_CHARDEVICE;
    render_alias->permissions = 0666;
    render_alias->rdev = (226 << 8) | 128;
    render_alias->ops = &g_drm_render_ops;
    devfs_register_device("renderD128", render_alias);

    vfs_mount_fs("/dev", g_devfs_root, "devfs", "devfs", 0);
    klog_info("DevFS mounted at /dev with devices: null, zero, serial, tty, console, psaux, mouse, speaker, dri/card0, dri/renderD128");
}
