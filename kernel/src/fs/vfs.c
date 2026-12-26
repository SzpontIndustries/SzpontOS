#include <fs/vfs.h>
#include <uapi/linux/szpont_block.h>
#include <fs/pipe.h>
#include <fs/inotify.h>
#include <fs/ext2.h>
#include <fs/bcache.h>
#include <fs/epoll.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <sched/waitqueue.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>

#define MAX_MOUNTS 32

typedef struct vfs_mount {
    vfs_mount_info_t info;
    vfs_node_t *node;
    process_t *owner;
    file_descriptor_t *reservation;
    uint32_t refs;
    bool changing;
} vfs_mount_t;

static vfs_node_t *g_vfs_root = NULL;
static vfs_mount_t g_mounts[MAX_MOUNTS];
static size_t g_mount_count = 0;
static spinlock_t g_vfs_lock = SPINLOCK_INIT;

/* A mounted filesystem retains its slot while open descriptions reference it. */
uint32_t vfs_device_id(const vfs_node_t *node) {
    const vfs_mount_t *m = __atomic_load_n(&node->mount, __ATOMIC_ACQUIRE);
    return m ? (uint32_t)(m - g_mounts) + 1 : 0;
}

/* The covered directory's permissions are not consulted by prefix lookup.
 * Publish ownership with the slot, before any path can acquire a reference. */
static bool mount_access(const vfs_mount_t *m, process_t *proc) {
    return !(m->info.flags & SZPONT_MS_OWNER_ONLY) || (proc && m->owner == proc);
}

void vfs_release_mount_owner(process_t *proc) {
    /* Descriptors have been closed, but each mount still pins its disk.
     * Drain children first while the exiting owner can still unmount them.
     * Failed flushes remain isolated and available for root to retry. */
    bool attempted[MAX_MOUNTS] = {0};
    spinlock_acquire(&g_vfs_lock);
    for (;;) {
        size_t deepest = MAX_MOUNTS;
        for (size_t i = 0; i < MAX_MOUNTS; ++i) {
            vfs_mount_t *m = &g_mounts[i];
            if (attempted[i] || m->owner != proc || !m->reservation || m->changing) continue;
            if (deepest == MAX_MOUNTS || strlen(m->info.path) > strlen(g_mounts[deepest].info.path)) deepest = i;
        }
        if (deepest == MAX_MOUNTS) break;
        char path[sizeof(g_mounts[0].info.path)];
        strcpy(path, g_mounts[deepest].info.path);
        attempted[deepest] = true;
        spinlock_release(&g_vfs_lock);
        vfs_unmount(path);
        spinlock_acquire(&g_vfs_lock);
    }
    for (size_t i = 0; i < MAX_MOUNTS; ++i)
        if (g_mounts[i].owner == proc) g_mounts[i].owner = NULL;
    spinlock_release(&g_vfs_lock);
}

void vfs_init(void) {
    spinlock_init(&g_vfs_lock);
    vfs_poll_wq_init();
    memset(g_mounts, 0, sizeof(g_mounts));
    g_mount_count = 0;

    g_vfs_root = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    strcpy(g_vfs_root->name, "/");
    g_vfs_root->flags = VFS_TYPE_DIRECTORY;
    g_vfs_root->permissions = 0755;
    g_vfs_root->uid = 0;
    g_vfs_root->gid = 0;

    klog_info("VFS initialized with root node '/'");
}

int vfs_mount(const char *path, vfs_node_t *node) {
    return vfs_mount_fs(path, node, "rootfs", "ramfs", 0);
}

int vfs_mount_fs(const char *path, vfs_node_t *node, const char *source, const char *type, uint32_t flags) {
    if (!path || *path != '/' || !node || !source || !type ||
        strlen(path) >= sizeof(g_mounts[0].info.path) || strlen(source) >= sizeof(g_mounts[0].info.name) ||
        strlen(type) >= sizeof(g_mounts[0].info.type)) return -22;

    /* Auto-create mount point directory in parent filesystem if not existing */
    if (g_vfs_root && g_vfs_root->ops && g_vfs_root->ops->mkdir) {
        const char *mount_name = (path[0] == '/') ? path + 1 : path;
        if (mount_name[0] && strchr(mount_name, '/') == NULL) {
            g_vfs_root->ops->mkdir(g_vfs_root, mount_name, 0755);
        }
    }

    spinlock_acquire(&g_vfs_lock);
    if (g_mount_count >= MAX_MOUNTS) {
        spinlock_release(&g_vfs_lock);
        return -28;
    }
    vfs_mount_t *mount = NULL;
    for (size_t i = 0; i < MAX_MOUNTS; i++) {
        if (!g_mounts[i].node && !g_mounts[i].changing && !mount) mount = &g_mounts[i];
        if (!strcmp(g_mounts[i].info.path, path)) {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
    }
    if (!mount) {
        spinlock_release(&g_vfs_lock);
        return -28;
    }
    strcpy(mount->info.path, path);
    strcpy(mount->info.name, source);
    strcpy(mount->info.type, type);
    mount->info.flags = flags;
    mount->node = node;
    node->mount = mount;
    if (!strcmp(path, "/")) g_vfs_root = node;
    g_mount_count++;
    vfs_mutated();
    spinlock_release(&g_vfs_lock);
    klog_info("VFS: Mounted %s (%s) at '%s'", source, type, path);
    return 0;
}

size_t vfs_get_mount_list(vfs_mount_info_t *buf, size_t max_count) {
    if (!buf || max_count == 0)
        return 0;
    spinlock_acquire(&g_vfs_lock);
    size_t count = 0;
    for (size_t i = 0; i < MAX_MOUNTS && count < max_count; i++)
        if (g_mounts[i].node) buf[count++] = g_mounts[i].info;

    spinlock_release(&g_vfs_lock);
    return count;
}

bool vfs_managed_node(vfs_node_t *node) {
    return node && node->ops && node->ops->retain;
}

int vfs_retain_file(vfs_node_t *node) {
    if (!vfs_managed_node(node)) return 0;
    int rc = node->ops->retain(node);
    if (!rc) {
        spinlock_acquire(&g_vfs_lock);
        node->mount->refs++;
        spinlock_release(&g_vfs_lock);
    }
    return rc;
}

typedef struct vfs_lookup_ref {
    vfs_node_t *node;
    struct vfs_lookup_ref *next;
} vfs_lookup_ref_t;

/* A lookup can race with the removal or replacement of the directory entry.
 * The mount is already pinned. Keep its inode alive until open can retain it. */
int vfs_pin_lookup(vfs_node_t *node) {
    thread_t *thread = sched_get_current_thread();
    if (!thread) return -22;
    vfs_lookup_ref_t *ref = kmalloc(sizeof(*ref));
    if (!ref) return -12;
    int rc = node->ops->retain(node);
    if (rc) { kfree(ref); return rc; }
    *ref = (vfs_lookup_ref_t){node, thread->lookup_nodes};
    thread->lookup_nodes = ref;
    return 0;
}

/* Keep mount slots stable. A syscall may look up several nodes, even across
 * symlinks. Pin each removable filesystem once until it returns to userspace. */
void vfs_release_lookups(thread_t *thread) {
    if (!thread || !thread->lookup_mounts) return;
    while (thread->lookup_nodes) {
        vfs_lookup_ref_t *ref = thread->lookup_nodes;
        thread->lookup_nodes = ref->next;
        ref->node->ops->close(ref->node);
        kfree(ref);
    }
    spinlock_acquire(&g_vfs_lock);
    for (size_t i = 0; i < MAX_MOUNTS; ++i)
        if (thread->lookup_mounts & (1U << i)) g_mounts[i].refs--;
    thread->lookup_mounts = 0;
    spinlock_release(&g_vfs_lock);
}

void vfs_set_cwd_mount(process_t *proc, vfs_mount_t *mount) {
    spinlock_acquire(&g_vfs_lock);
    if (mount) mount->refs++;
    if (proc->cwd_mount) proc->cwd_mount->refs--;
    proc->cwd_mount = mount;
    spinlock_release(&g_vfs_lock);
}

/* Reserve the slot and claim the device before issuing any I/O. The name
 * stays reserved during unmount, including the final hardware flush. */
int vfs_mount_device(const char *source, const char *target, const char *type, uint32_t flags,
                     file_descriptor_t *reservation) {
    if (strcmp(type, "ext2")) return -19;
    if (reservation && !(flags & SZPONT_MS_OWNER_ONLY)) return -13;
    process_t *proc = sched_get_current_process();
    bool staged = flags & SZPONT_MS_BOOT_STAGE;
    if (staged && (flags != (VFS_MOUNT_RO | SZPONT_MS_BOOT_STAGE) || !process_boot_isolated(proc))) return -16;
    if (flags & ~(VFS_MOUNT_RO | SZPONT_MS_OWNER_ONLY | SZPONT_MS_BOOT_STAGE) || !*target ||
        ((flags & SZPONT_MS_OWNER_ONLY) && !proc)) return -22;
    char path[256];
    vfs_resolve_path(target, path, sizeof(path));
    if (strlen(path) >= sizeof(g_mounts[0].info.path)) return -36;
    vfs_node_t *dir = vfs_lookup_nofollow(path);
    if (!dir) return -2;
    if (dir->flags != VFS_TYPE_DIRECTORY) return -20;
    vfs_node_t *device = vfs_lookup(source);
    if (!device) return -2;
    if (device->flags != VFS_TYPE_BLOCKDEVICE) return -15;
    block_device_t *dev = block_device_get(device->name);
    if (!dev || dev != device->device_data) return -15;
    if (dev->read_only && (staged || !(flags & VFS_MOUNT_RO))) return -30;
    vfs_mount_t *slot = NULL;
    spinlock_acquire(&g_vfs_lock);
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!m->node && !m->changing) {
            if (!slot) slot = m;
        } else if (!strncmp(path, m->info.path, strlen(m->info.path)) && path[strlen(m->info.path)] == '/') {
            if (m->changing || !mount_access(m, proc) || (m->reservation && m->reservation != reservation)) {
                spinlock_release(&g_vfs_lock);
                return -16;
            }
            flags |= m->info.flags & SZPONT_MS_OWNER_ONLY;
        } else if (!strcmp(path, m->info.path) ||
                   (!strncmp(m->info.path, path, strlen(path)) && m->info.path[strlen(path)] == '/')) {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
    }
    if (!slot) {
        spinlock_release(&g_vfs_lock);
        return -28;
    }
    slot->changing = true;
    strcpy(slot->info.path, path);
    ksnprintf(slot->info.name, sizeof(slot->info.name), "/dev/%s", dev->name);
    strcpy(slot->info.type, type);
    slot->info.flags = flags;
    slot->owner = flags & SZPONT_MS_OWNER_ONLY ? proc : NULL;
    spinlock_release(&g_vfs_lock);

    vfs_node_t *root = NULL;
    /* Claiming the disk can wait for an in-flight raw write. The reserved
     * mount slot protects the path without holding the VFS spinlock. */
    bool claimed = block_claim_mount_mode(dev, reservation, flags & VFS_MOUNT_RO);
    int rc = claimed ? binvalidate(dev) : -16;
    if (!rc) rc = ext2_mount(dev, flags & VFS_MOUNT_RO, staged, &root);
    spinlock_acquire(&g_vfs_lock);
    if (rc) {
        memset(slot, 0, sizeof(*slot));
        if (claimed) block_release_mount(dev);
    } else {
        root->mount = slot;
        slot->reservation = reservation;
        slot->node = root;
        slot->changing = false;
        g_mount_count++;
    }
    spinlock_release(&g_vfs_lock);
    if (!rc) klog_info("VFS: Mounted %s (%s) at '%s'", source, type, path);
    return rc;
}

int vfs_unmount(const char *target) {
    char path[256];
    if (!*target) return -22;
    vfs_resolve_path(target, path, sizeof(path));
    if (!strcmp(path, "/")) return -16;
    size_t len = strlen(path);
    vfs_mount_t *slot = NULL;
    spinlock_acquire(&g_vfs_lock);
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!strcmp(m->info.path, path)) slot = m;
        else if (!strncmp(m->info.path, path, len) && m->info.path[len] == '/') {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
    }
    if (!slot || slot->changing || slot->refs || (slot->owner && slot->owner != sched_get_current_process()) ||
        !vfs_managed_node(slot->node) || !slot->node->ops->unmount) {
        spinlock_release(&g_vfs_lock);
        return slot ? -16 : -22;
    }
    slot->changing = true;
    vfs_node_t *root = slot->node;
    file_descriptor_t *reservation = slot->reservation;
    spinlock_release(&g_vfs_lock);
    int rc = root->ops->unmount(root);
    spinlock_acquire(&g_vfs_lock);
    if (rc) slot->changing = false;
    else {
        memset(slot, 0, sizeof(*slot));
        g_mount_count--;
        vfs_mutated();
    }
    spinlock_release(&g_vfs_lock);
    if (!rc && reservation) fd_release(reservation);
    if (!rc) inotify_emit(path, NULL, IN_UNMOUNT | IN_ISDIR, 0);
    if (!rc) klog_info("VFS: Unmounted '%s'", path);
    return rc;
}

static bool path_below(const char *path, const char *parent) {
    size_t len = strlen(parent);
    return !strncmp(path, parent, len) && path[len] == '/';
}

int vfs_move_mount(const char *source, const char *target) {
    process_t *proc = sched_get_current_process();
    if (!process_boot_isolated(proc)) return -16;
    char from[256], to[256];
    vfs_resolve_path(source, from, sizeof(from));
    vfs_resolve_path(target, to, sizeof(to));
    if (!strcmp(from, "/") || !strcmp(to, "/") || path_below(to, from)) return -22;
    vfs_node_t *dir = vfs_lookup(to);
    if (!dir || dir->flags != VFS_TYPE_DIRECTORY) return -20;
    vfs_release_lookups(sched_get_current_thread());
    spinlock_acquire(&g_vfs_lock);
    vfs_mount_t *moving = NULL;
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!m->node) continue;
        if (!strcmp(m->info.path, from)) moving = m;
        if (!strcmp(m->info.path, to) || path_below(m->info.path, to) || m->changing) {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
        if ((!strcmp(m->info.path, from) || path_below(m->info.path, from)) &&
            strlen(to) + strlen(m->info.path) - strlen(from) >= sizeof(m->info.path)) {
            spinlock_release(&g_vfs_lock);
            return -36;
        }
    }
    if (!moving) { spinlock_release(&g_vfs_lock); return -22; }
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!m->node || (m != moving && !path_below(m->info.path, from))) continue;
        char path[128];
        ksnprintf(path, sizeof(path), "%s%s", to, m->info.path + strlen(from));
        strcpy(m->info.path, path);
    }
    vfs_mutated();
    spinlock_release(&g_vfs_lock);
    return 0;
}

int vfs_pivot_root(const char *new_root, const char *put_old) {
    process_t *proc = sched_get_current_process();
    if (!process_boot_isolated(proc)) return -16;
    char root_path[256], old_path[256];
    vfs_resolve_path(new_root, root_path, sizeof(root_path));
    vfs_resolve_path(put_old, old_path, sizeof(old_path));
    if (!strcmp(root_path, "/") || !path_below(old_path, root_path)) return -22;
    vfs_node_t *new = vfs_lookup(root_path), *old = vfs_lookup(old_path);
    if (!new || !old || old->flags != VFS_TYPE_DIRECTORY || old->mount != new->mount) return -20;
    vfs_release_lookups(sched_get_current_thread());
    spinlock_acquire(&g_vfs_lock);
    vfs_mount_t *current = g_vfs_root->mount, *next = new->mount;
    const char *old_name = old_path + strlen(root_path);
    if (new != next->node || strcmp(next->info.path, root_path) || current == next ||
        strlen(old_name) >= sizeof(current->info.path)) {
        spinlock_release(&g_vfs_lock);
        return -22;
    }
    /* References to namespace paths must not escape the transition. Device
     * descriptors survive; boot's cwd reference is moved explicitly below. */
    if (proc->file_mappings) { spinlock_release(&g_vfs_lock); return -16; }
    for (int fd = 0; fd < MAX_FD; ++fd) {
        if (proc->fds[fd] && (proc->fds[fd]->node->mount == current || proc->fds[fd]->node->mount == next)) {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
    }
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!m->node || m == current) continue;
        if (m->changing || (m != next && !path_below(m->info.path, root_path))) {
            spinlock_release(&g_vfs_lock);
            return -16;
        }
    }
    strcpy(current->info.path, old_name);
    for (size_t i = 0; i < MAX_MOUNTS; ++i) {
        vfs_mount_t *m = &g_mounts[i];
        if (!m->node || m == current) continue;
        if (m == next) strcpy(m->info.path, "/");
        else memmove(m->info.path, m->info.path + strlen(root_path), strlen(m->info.path + strlen(root_path)) + 1);
    }
    if (proc->cwd_mount) proc->cwd_mount->refs--;
    proc->cwd_mount = next;
    next->refs++;
    strcpy(proc->cwd, "/");
    g_vfs_root = new;
    vfs_mutated();
    spinlock_release(&g_vfs_lock);
    klog_info("VFS: Switched root to %s; previous root at %s", next->info.name, current->info.path);
    return 0;
}

int vfs_remount(const char *target, bool readonly) {
    if (!readonly && !process_boot_isolated(sched_get_current_process())) return -16;
    char path[256];
    vfs_resolve_path(target, path, sizeof(path));
    spinlock_acquire(&g_vfs_lock);
    vfs_mount_t *mount = NULL;
    for (size_t i = 0; i < MAX_MOUNTS; ++i)
        if (g_mounts[i].node && !strcmp(g_mounts[i].info.path, path)) mount = &g_mounts[i];
    if (!mount || mount->changing || !mount_access(mount, sched_get_current_process()) ||
        (!readonly && (mount->info.flags != (VFS_MOUNT_RO | SZPONT_MS_BOOT_STAGE) || mount->reservation)) ||
        !mount->node->ops || !mount->node->ops->remount_readonly) {
        spinlock_release(&g_vfs_lock);
        return -22;
    }
    mount->refs++;
    spinlock_release(&g_vfs_lock);
    int rc = readonly ? mount->node->ops->remount_readonly(mount->node) : ext2_promote_boot(mount->node);
    spinlock_acquire(&g_vfs_lock);
    mount->refs--;
    if (!rc) mount->info.flags = readonly ? mount->info.flags | VFS_MOUNT_RO : 0;
    spinlock_release(&g_vfs_lock);
    if (!rc) klog_info("VFS: Remounted '%s' %s", path, readonly ? "ro" : "rw");
    return rc;
}

/* Private file mappings outlive their descriptors. Track the half-open
 * intervals so unmapping a middle page keeps both remaining pieces busy. */
typedef struct vfs_mapping {
    uintptr_t start, end;
    vfs_mount_t *mount;
    struct vfs_mapping *next;
} vfs_mapping_t;

int vfs_track_mapping(process_t *proc, vfs_node_t *node, uintptr_t start, size_t span) {
    if (!vfs_managed_node(node)) return 0;
    vfs_mapping_t *map = kmalloc(sizeof(*map));
    if (!map) return -12;
    spinlock_acquire(&g_vfs_lock);
    *map = (vfs_mapping_t){start, start + span, node->mount, proc->file_mappings};
    map->mount->refs++;
    proc->file_mappings = map;
    spinlock_release(&g_vfs_lock);
    return 0;
}

int vfs_unmap_range(process_t *proc, uintptr_t start, size_t span) {
    uintptr_t end = start + span;
    spinlock_acquire(&g_vfs_lock);
    vfs_mapping_t **link = &proc->file_mappings;
    while (*link) {
        vfs_mapping_t *m = *link;
        if (start < m->end && end > m->start) {
            if (start <= m->start && end >= m->end) {
                *link = m->next;
                m->mount->refs--;
                kfree(m);
                continue;
            }
            if (start > m->start && end < m->end) {
                vfs_mapping_t *right = kmalloc(sizeof(*right));
                if (!right) {
                    spinlock_release(&g_vfs_lock);
                    return -12;
                }
                *right = *m;
                right->start = end;
                m->mount->refs++;
                m->next = right;
            }
            if (start <= m->start) m->start = end;
            else m->end = start;
        }
        link = &m->next;
    }
    spinlock_release(&g_vfs_lock);
    return 0;
}

bool vfs_clone_mappings(process_t *parent, process_t *child) {
    spinlock_acquire(&g_vfs_lock);
    for (vfs_mapping_t *m = parent->file_mappings; m; m = m->next) {
        vfs_mapping_t *copy = kmalloc(sizeof(*copy));
        if (!copy) {
            spinlock_release(&g_vfs_lock);
            return false;
        }
        *copy = *m;
        copy->mount->refs++;
        copy->next = child->file_mappings;
        child->file_mappings = copy;
    }
    spinlock_release(&g_vfs_lock);
    return true;
}

void vfs_release_mappings(process_t *proc) {
    vfs_unmap_range(proc, 0, (size_t)-1);
}

bool vfs_readonly(vfs_node_t *node) {
    return node && node->mount && (node->mount->info.flags & VFS_MOUNT_RO);
}

int vfs_statfs(vfs_node_t *node, struct statfs *stats) {
    if (!node || !node->mount) return -19;
    vfs_mount_t *mount = node->mount;
    vfs_node_t *root = mount->node;
    const char *type = mount->info.type;
    memset(stats, 0, sizeof(*stats));
    stats->f_flags = mount->info.flags;
    stats->f_namelen = sizeof(node->name) - 1;
    stats->f_frsize = stats->f_bsize = PAGE_SIZE;
    if (root->ops && root->ops->statfs) {
        int rc = root->ops->statfs(root, stats);
        if (!rc) stats->f_flags |= mount->info.flags & SZPONT_MS_OWNER_ONLY;
        return rc;
    }
    if (!strcmp(type, "devfs")) stats->f_type = 0x1373;
    else if (!strcmp(type, "procfs")) stats->f_type = 0x9fa0;
    else if (!strcmp(type, "sysfs")) stats->f_type = 0x62656572;
    else {
        stats->f_type = !strcmp(type, "tmpfs") ? 0x01021994 : 0x858458f6;
        stats->f_blocks = pmm_get_total_memory() / PAGE_SIZE;
        stats->f_bavail = stats->f_bfree = pmm_get_free_memory() / PAGE_SIZE;
    }
    return 0;
}

void vfs_normalize_path(const char *src, char *dst, size_t dst_size) {
    if (!src || !dst || dst_size == 0)
        return;

    char temp[512];
    strncpy(temp, src, sizeof(temp) - 1);
    temp[sizeof(temp) - 1] = '\0';

    char *tokens[64];
    int token_count = 0;

    char *p = temp;
    while (*p == '/')
        p++;

    while (*p) {
        char *slash = strchr(p, '/');
        if (slash)
            *slash = '\0';

        if (strcmp(p, ".") == 0 || *p == '\0') {
            /* ignore current dir reference */
        } else if (strcmp(p, "..") == 0) {
            if (token_count > 0) {
                token_count--;
            }
        } else {
            if (token_count < 64) {
                tokens[token_count++] = p;
            }
        }

        if (slash)
            p = slash + 1;
        else
            break;
    }

    if (token_count == 0) {
        strncpy(dst, "/", dst_size - 1);
        dst[dst_size - 1] = '\0';
        return;
    }

    dst[0] = '\0';
    for (int i = 0; i < token_count; i++) {
        size_t cur_len = strlen(dst);
        ksnprintf(dst + cur_len, dst_size - cur_len, "/%s", tokens[i]);
    }
}

int vfs_resolve_path(const char *src, char *dst, size_t dst_size) {
    if (!src || !dst || dst_size == 0)
        return -1;

    char combined[512];
    process_t *proc = sched_get_current_process();

    if (src[0] == '/') {
        strncpy(combined, src, sizeof(combined) - 1);
    } else {
        const char *cwd = (proc && proc->cwd[0]) ? proc->cwd : "/";
        if (strcmp(cwd, "/") == 0) {
            ksnprintf(combined, sizeof(combined), "/%s", src);
        } else {
            ksnprintf(combined, sizeof(combined), "%s/%s", cwd, src);
        }
    }
    combined[sizeof(combined) - 1] = '\0';

    vfs_normalize_path(combined, dst, dst_size);
    return 0;
}

static vfs_node_t *vfs_lookup_internal(const char *path, bool follow_symlinks, int depth, int *error) {
    if (!path || !g_vfs_root || depth > 16)
        return NULL;

    char norm_path[256];
    vfs_resolve_path(path, norm_path, sizeof(norm_path));
    /* Check mount point prefix matching */
    vfs_node_t *current = g_vfs_root;
    const char *subpath = norm_path;
    char parent_dir[256] = "/";

    size_t longest = 1;
    spinlock_acquire(&g_vfs_lock);
    for (size_t i = 0; i < MAX_MOUNTS; i++) {
        const char *prefix = g_mounts[i].info.path;
        size_t mlen = strlen(prefix);
        if (mlen <= longest || strncmp(norm_path, prefix, mlen) ||
            (norm_path[mlen] && norm_path[mlen] != '/')) continue;
        if (g_mounts[i].changing || !mount_access(&g_mounts[i], sched_get_current_process())) {
            spinlock_release(&g_vfs_lock);
            return NULL;
        }
        current = g_mounts[i].node;
        strcpy(parent_dir, prefix);
        longest = mlen;
    }
    if (vfs_managed_node(current)) {
        thread_t *thread = sched_get_current_thread();
        uint32_t bit = 1U << (current->mount - g_mounts);
        if (thread && !(thread->lookup_mounts & bit)) {
            current->mount->refs++;
            thread->lookup_mounts |= bit;
        }
    }
    spinlock_release(&g_vfs_lock);
    subpath = norm_path + longest;
    if (*subpath == '/') subpath++;
    if (!*subpath) return current;
    vfs_mount_t *mount = current->mount;

    /* Tokenize path and traverse down */
    char temp[256];
    strncpy(temp, subpath, sizeof(temp) - 1);
    temp[sizeof(temp) - 1] = '\0';

    char *token = temp;
    while (*token == '/')
        token++;

    char *next_slash;
    while (token && *token) {
        next_slash = strchr(token, '/');
        if (next_slash) {
            *next_slash = '\0';
        }

        if (strcmp(token, ".") == 0) {
            /* Current directory */
        } else if (strcmp(token, "..") == 0) {
            /* Handled in normalization */
        } else {
            /* A readable leaf must not bypass a private ancestor. */
            if (!current->ops || !current->ops->finddir || vfs_check_permission(current, VFS_EXEC)) {
                return NULL;
            }
            vfs_node_t *next = error && current->ops->finddir_checked ?
                current->ops->finddir_checked(current, token, error) : current->ops->finddir(current, token);
            if (!next) {
                return NULL;
            }
            if (next->ptr) {
                next = next->ptr;
            }
            __atomic_store_n(&next->mount, mount, __ATOMIC_RELEASE);

            /* Handle symlinks */
            if (next->flags == VFS_TYPE_SYMLINK) {
                bool is_last = (next_slash == NULL || *(next_slash + 1) == '\0');
                if (follow_symlinks || !is_last) {
                    char target[256] = {0};
                    if (next->ops && next->ops->readlink) {
                        next->ops->readlink(next, target, sizeof(target) - 1);
                    } else if (next->device_data) {
                        strncpy(target, (const char *)next->device_data, sizeof(target) - 1);
                    }

                    if (target[0]) {
                        char full_target[512];
                        if (target[0] == '/') {
                            strncpy(full_target, target, sizeof(full_target) - 1);
                        } else {
                            /* Resolve relative to parent directory */
                            if (strcmp(parent_dir, "/") == 0) {
                                ksnprintf(full_target, sizeof(full_target), "/%s", target);
                            } else {
                                ksnprintf(full_target, sizeof(full_target), "%s/%s", parent_dir, target);
                            }
                        }
                        full_target[sizeof(full_target) - 1] = '\0';

                        if (!is_last && next_slash) {
                            size_t tlen = strlen(full_target);
                            ksnprintf(full_target + tlen, sizeof(full_target) - tlen, "/%s", next_slash + 1);
                        }

                        return vfs_lookup_internal(full_target, follow_symlinks, depth + 1, error);
                    }
                }
            }

            current = next;
            if (strcmp(parent_dir, "/") == 0) {
                ksnprintf(parent_dir, sizeof(parent_dir), "/%s", token);
            } else {
                size_t used = strlen(parent_dir);
                ksnprintf(parent_dir + used, sizeof(parent_dir) - used, "/%s", token);
            }
        }

        if (next_slash) {
            token = next_slash + 1;
        } else {
            break;
        }
    }

    return current;
}

vfs_node_t *vfs_lookup(const char *path) {
    return vfs_lookup_internal(path, true, 0, NULL);
}

vfs_node_t *vfs_lookup_nofollow(const char *path) {
    return vfs_lookup_internal(path, false, 0, NULL);
}

vfs_node_t *vfs_lookup_nofollow_checked(const char *path, int *error) {
    *error = -2;
    return vfs_lookup_internal(path, false, 0, error);
}

int vfs_check_permission(vfs_node_t *node, int mask) {
    if (!node)
        return -1;

    process_t *curr = sched_get_current_process();
    if (!curr)
        return 0; /* Kernel has full access */

    /* Superuser (root) bypasses normal checks */
    if (curr->euid == 0) {
        /* If execute is requested on a file, at least one execute bit must be set */
        if ((mask & VFS_EXEC) && (node->flags != VFS_TYPE_DIRECTORY)) {
            if ((node->permissions & 0111) == 0) {
                return -1; /* Cannot execute file with no exec bits */
            }
        }
        return 0;
    }

    /* Owner check */
    if (curr->euid == node->uid) {
        uint32_t owner_perm = (node->permissions >> 6) & 7;
        if ((owner_perm & mask) == (uint32_t)mask) {
            return 0;
        }
        return -1;
    }

    /* Group check (primary and supplementary groups) */
    bool group_match = (curr->egid == node->gid);
    if (!group_match) {
        for (int i = 0; i < curr->ngroups; i++) {
            if (curr->groups[i] == node->gid) {
                group_match = true;
                break;
            }
        }
    }
    if (group_match) {
        uint32_t group_perm = (node->permissions >> 3) & 7;
        if ((group_perm & mask) == (uint32_t)mask) {
            return 0;
        }
        return -1;
    }

    /* Others check */
    uint32_t other_perm = node->permissions & 7;
    if ((other_perm & mask) == (uint32_t)mask) {
        return 0;
    }

    return -1;
}

static int vfs_split_parent(const char *path, char *parent_out, size_t parent_sz, char *name_out, size_t name_sz) {
    if (!path || !parent_out || !name_out)
        return -1;

    char resolved[256];
    if (vfs_resolve_path(path, resolved, sizeof(resolved)) != 0)
        return -1;

    /* Strip trailing slashes */
    size_t plen = strlen(resolved);
    while (plen > 1 && resolved[plen - 1] == '/') {
        resolved[--plen] = '\0';
    }

    char *last_slash = strrchr(resolved, '/');
    if (!last_slash) {
        strncpy(name_out, resolved, name_sz - 1);
        name_out[name_sz - 1] = '\0';
        strncpy(parent_out, "/", parent_sz - 1);
        parent_out[parent_sz - 1] = '\0';
    } else if (last_slash == resolved) {
        strncpy(name_out, last_slash + 1, name_sz - 1);
        name_out[name_sz - 1] = '\0';
        strncpy(parent_out, "/", parent_sz - 1);
        parent_out[parent_sz - 1] = '\0';
    } else {
        strncpy(name_out, last_slash + 1, name_sz - 1);
        name_out[name_sz - 1] = '\0';
        *last_slash = '\0';
        strncpy(parent_out, resolved, parent_sz - 1);
        parent_out[parent_sz - 1] = '\0';
    }

    return 0;
}

void vfs_notify_change(const char *path, uint32_t mask) {
    if (!path) return;
    inotify_emit(path, NULL, mask, 0);
    char parent[256], name[128];
    if (strcmp(path, "/") && !vfs_split_parent(path, parent, sizeof(parent), name, sizeof(name)))
        inotify_emit(parent, name, mask, 0);
}

int vfs_chmod(const char *path, mode_t mode) {
    if (!path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node)
        return -2;

    process_t *curr = sched_get_current_process();
    if (curr && curr->euid != 0 && curr->euid != node->uid) {
        return -1; /* EPERM */
    }

    return vfs_chmod_node(node, full_path, mode);
}

int vfs_chmod_node(vfs_node_t *node, const char *path, mode_t mode) {
    if (vfs_readonly(node)) return -30;
    if (node->ops && node->ops->chmod) {
        int rc = node->ops->chmod(node, mode);
        if (rc) return rc;
    } else node->permissions = (mode & 07777);
    vfs_notify_change(path, IN_ATTRIB | (node->flags == VFS_TYPE_DIRECTORY ? IN_ISDIR : 0));
    return 0;
}

int vfs_chown(const char *path, uid_t uid, gid_t gid) {
    if (!path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node)
        return -2;

    process_t *curr = sched_get_current_process();
    if (curr && curr->euid != 0) {
        return -1; /* EPERM: Only root can change owner */
    }

    return vfs_chown_node(node, full_path, uid, gid);
}

int vfs_chown_node(vfs_node_t *node, const char *path, uid_t uid, gid_t gid) {
    if (vfs_readonly(node)) return -30;
    if (node->ops && node->ops->chown) {
        int rc = node->ops->chown(node, uid, gid);
        if (rc) return rc;
    } else {
        if (uid != (uid_t)-1) node->uid = uid;
        if (gid != (gid_t)-1) node->gid = gid;
    }
    vfs_notify_change(path, IN_ATTRIB | (node->flags == VFS_TYPE_DIRECTORY ? IN_ISDIR : 0));
    return 0;
}

int vfs_mkdir(const char *path, mode_t mode) {
    if (!path || !*path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    if (vfs_lookup(full_path) != NULL)
        return -17; /* EEXIST */

    char parent_path[256];
    char dir_name[128];
    if (vfs_split_parent(full_path, parent_path, sizeof(parent_path), dir_name, sizeof(dir_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2; /* ENOENT */
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20; /* ENOTDIR */

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0) {
        return -13; /* EACCES: Permission denied in parent directory */
    }

    if (vfs_readonly(parent)) return -30;
    if (parent->ops && parent->ops->mkdir) {
        int r = parent->ops->mkdir(parent, dir_name, mode);
        if (r == 0) {
            inotify_emit(parent_path, dir_name, IN_CREATE | IN_ISDIR, 0);
        }
        return r;
    }

    return -1;
}

int vfs_mknod(const char *path, mode_t mode, dev_t dev) {
    if (!path || !*path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    if (vfs_lookup(full_path) != NULL)
        return -17; /* EEXIST */

    char parent_path[256];
    char entry_name[128];
    if (vfs_split_parent(full_path, parent_path, sizeof(parent_path), entry_name, sizeof(entry_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2; /* ENOENT */
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20; /* ENOTDIR */

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0)
        return -13; /* EACCES */

    if (vfs_readonly(parent)) return -30;
    if (parent->ops && parent->ops->mknod) {
        int r = parent->ops->mknod(parent, entry_name, mode, dev);
        if (r == 0) {
            inotify_emit(parent_path, entry_name, IN_CREATE, 0);
        }
        return r;
    }

    if (S_ISREG(mode) || (mode & S_IFMT) == 0) {
        if (parent->ops && parent->ops->create) {
            process_t *proc = sched_get_current_process();
            mode_t actual_mode = (mode ? mode : 0666) & (proc ? ~proc->umask : 0777);
            int r = parent->ops->create(parent, entry_name, actual_mode);
            if (r == 0) {
                inotify_emit(parent_path, entry_name, IN_CREATE, 0);
            }
            return r;
        }
    }

    return -38; /* -ENOSYS */
}

int vfs_unlink(const char *path) {
    if (!path || !*path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    char parent_path[256];
    char entry_name[128];
    if (vfs_split_parent(full_path, parent_path, sizeof(parent_path), entry_name, sizeof(entry_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2;
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20;

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0) {
        return -13; /* EACCES: Permission denied */
    }

    if (vfs_readonly(parent)) return -30;
    if (parent->ops && parent->ops->unlink) {
        int r = parent->ops->unlink(parent, entry_name);
        if (r == 0) {
            inotify_emit(parent_path, entry_name, IN_DELETE, 0);
            inotify_emit(full_path, NULL, IN_DELETE_SELF, 0);
        }
        return r;
    }

    return -1;
}

int vfs_rmdir(const char *path) {
    if (!path || !*path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    char parent_path[256];
    char dir_name[128];
    if (vfs_split_parent(full_path, parent_path, sizeof(parent_path), dir_name, sizeof(dir_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2;
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20;

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0) {
        return -13; /* EACCES: Permission denied */
    }

    if (vfs_readonly(parent)) return -30;
    if (parent->ops && (parent->ops->rmdir || parent->ops->unlink)) {
        int r = parent->ops->rmdir ? parent->ops->rmdir(parent, dir_name) : parent->ops->unlink(parent, dir_name);
        if (r == 0) {
            inotify_emit(parent_path, dir_name, IN_DELETE | IN_ISDIR, 0);
            inotify_emit(full_path, NULL, IN_DELETE_SELF | IN_ISDIR, 0);
        }
        return r;
    }

    return -1;
}

/* Optimistic fence for a multi-syscall tree validation pass. Writers bump
 * this under their inode/namespace lock, before exposing changed versions. */
static uint64_t mutation_epoch = 1;
uint64_t vfs_epoch(void) { return __atomic_load_n(&mutation_epoch, __ATOMIC_SEQ_CST); }
void vfs_mutated(void) { __atomic_add_fetch(&mutation_epoch, 1, __ATOMIC_SEQ_CST); }

int vfs_stage(const char *path, const char *target, file_version_t *out) {
    char parent_path[256], name[128];
    const char *leaf = strrchr(path, '/');
    leaf = leaf ? leaf + 1 : path;
    if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return -22;
    if (strlen(leaf) >= sizeof(name)) return -36;
    if (vfs_split_parent(path, parent_path, sizeof(parent_path), name, sizeof(name))) return -22;
    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent) return -2;
    if (parent->flags != VFS_TYPE_DIRECTORY) return -20;
    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC)) return -13;
    if (vfs_readonly(parent)) return -30;
    if (!parent->ops || !parent->ops->stage) return -95;
    int rc = parent->ops->stage(parent, name, target, out);
    if (!rc) inotify_emit(parent_path, name, IN_CREATE | (target ? 0 : IN_ISDIR), 0);
    return rc;
}

uint64_t vfs_unique_id(void) {
    static uint64_t serial;
    return __atomic_add_fetch(&serial, 1, __ATOMIC_RELAXED);
}

bool vfs_version_matches(const file_version_t *actual, const file_version_t *expected) {
    return actual && actual->filesystem && actual->filesystem == expected->filesystem &&
           actual->inode == expected->inode && actual->generation == expected->generation &&
           actual->changes == expected->changes;
}

int vfs_rename(const char *oldpath, const char *newpath, unsigned flags) {
    return vfs_publish(oldpath, newpath, flags, NULL);
}

int vfs_publish(const char *oldpath, const char *newpath, unsigned flags, const publish_guard_t *guard) {
    /* A guarded removal cleans up a failed staging file without unlinking a substitute. */
    bool cleanup = guard && !newpath;
    if (!oldpath || (!newpath && !cleanup))
        return -22;

    char full_old[256], full_new[256];
    if (vfs_resolve_path(oldpath, full_old, sizeof(full_old)) != 0)
        return -2;
    if (vfs_resolve_path(cleanup ? oldpath : newpath, full_new, sizeof(full_new)) != 0)
        return -2;

    char old_parent_path[256], old_name[128];
    char new_parent_path[256], new_name[128];

    if (guard || (flags & RENAME_NOREPLACE)) {
        const char *from = strrchr(full_old, '/'), *to = strrchr(full_new, '/');
        if (!from || !to || !from[1] || !to[1]) return -22;
        if (strlen(from + 1) >= sizeof(old_name) || strlen(to + 1) >= sizeof(new_name)) return -36;
    }

    if (vfs_split_parent(full_old, old_parent_path, sizeof(old_parent_path), old_name, sizeof(old_name)) != 0)
        return -2;
    if (vfs_split_parent(full_new, new_parent_path, sizeof(new_parent_path), new_name, sizeof(new_name)) != 0)
        return -2;

    vfs_node_t *old_parent = vfs_lookup(old_parent_path);
    vfs_node_t *new_parent = vfs_lookup(new_parent_path);

    if (!old_parent || !new_parent)
        return -2;
    /* The filesystem checks the destination parent under its mutation lock.
     * For guarded siblings that check must also cover the staging name. */
    if (guard && !guard->tree && guard->parent.filesystem && old_parent != new_parent) return -11;
    if (old_parent->mount != new_parent->mount) return -18;
    if (vfs_readonly(old_parent)) return -30;
    /* Cross-directory tree moves must bind the destination directory. */
    if (guard && guard->tree && newpath && old_parent != new_parent && !guard->parent.filesystem) return -11;

    if (vfs_check_permission(old_parent, VFS_WRITE | VFS_EXEC) != 0 ||
        vfs_check_permission(new_parent, VFS_WRITE | VFS_EXEC) != 0) {
        return -13; /* EACCES */
    }

    if (flags & ~RENAME_NOREPLACE) return -22;
    if (guard && (!old_parent->ops || !old_parent->ops->publish || old_parent->ops != new_parent->ops))
        return -95;
    if (old_parent->ops && old_parent->ops->rename) {
        vfs_node_t *source = vfs_lookup_nofollow(full_old);
        vfs_node_t *dest = cleanup ? NULL : vfs_lookup_nofollow(full_new);
        uint32_t type = source && source->flags == VFS_TYPE_DIRECTORY ? IN_ISDIR : 0;
        bool unchanged = !cleanup && (!strcmp(full_old, full_new) || (source && source == dest));
        bool replacing = dest != NULL;
        int r = guard ? old_parent->ops->publish(old_parent, old_name, new_parent,
                                                cleanup ? NULL : new_name, flags, guard)
                      : old_parent->ops->rename(old_parent, old_name, new_parent, new_name, flags);
        if (!r && cleanup) {
            inotify_emit(old_parent_path, old_name, IN_DELETE | type, 0);
            inotify_emit(full_old, NULL, IN_DELETE_SELF | type, 0);
            return 0;
        }
        if (r == 0 && !unchanged) {
            static uint32_t s_cookie = 1;
            uint32_t cookie = __atomic_fetch_add(&s_cookie, 1, __ATOMIC_RELAXED);
            if (replacing) inotify_emit(full_new, NULL, IN_DELETE_SELF | type, 0);
            inotify_emit(old_parent_path, old_name, IN_MOVED_FROM | type, cookie);
            inotify_emit(new_parent_path, new_name, IN_MOVED_TO | type, cookie);
            inotify_emit(full_old, NULL, IN_MOVE_SELF | type, 0);
        }
        return r;
    }

    return -1;
}

int vfs_truncate(const char *path, off_t length) {
    if (!path || length < 0)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node)
        return -2;
    if (node->flags == VFS_TYPE_DIRECTORY)
        return -21; /* EISDIR */
    if (vfs_readonly(node)) return -30;
    if (node->flags == VFS_TYPE_BLOCKDEVICE) return -22;

    if (vfs_check_permission(node, VFS_WRITE) != 0)
        return -13;

    return vfs_truncate_node(node, full_path, length);
}

int vfs_truncate_node(vfs_node_t *node, const char *path, off_t length) {
    if (node->ops && node->ops->truncate) {
        int rc = node->ops->truncate(node, length);
        if (rc) return rc;
    } else node->length = (size_t)length;
    vfs_notify_change(path, IN_MODIFY);
    return 0;
}

int vfs_symlink(const char *target, const char *linkpath) {
    if (!target || !linkpath)
        return -22;

    char full_link[256];
    if (vfs_resolve_path(linkpath, full_link, sizeof(full_link)) != 0)
        return -2;

    char parent_path[256];
    char link_name[128];
    if (vfs_split_parent(full_link, parent_path, sizeof(parent_path), link_name, sizeof(link_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2;
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20;

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0)
        return -13;

    if (vfs_readonly(parent)) return -30;
    if (parent->ops && parent->ops->symlink) {
        int rc = parent->ops->symlink(parent, link_name, target);
        if (!rc) inotify_emit(parent_path, link_name, IN_CREATE, 0);
        return rc;
    }

    return -1;
}

int vfs_link(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath)
        return -22; /* EINVAL */

    char full_old[256];
    if (vfs_resolve_path(oldpath, full_old, sizeof(full_old)) != 0)
        return -2; /* ENOENT */

    vfs_node_t *old_node = vfs_lookup(full_old);
    if (!old_node)
        return -2; /* ENOENT */

    if (old_node->flags == VFS_TYPE_DIRECTORY)
        return -1; /* EPERM */

    char full_new[256];
    if (vfs_resolve_path(newpath, full_new, sizeof(full_new)) != 0)
        return -2; /* ENOENT */

    char parent_path[256];
    char link_name[128];
    if (vfs_split_parent(full_new, parent_path, sizeof(parent_path), link_name, sizeof(link_name)) != 0)
        return -2;

    vfs_node_t *parent = vfs_lookup(parent_path);
    if (!parent)
        return -2;
    if (parent->flags != VFS_TYPE_DIRECTORY)
        return -20; /* ENOTDIR */

    if (vfs_check_permission(parent, VFS_WRITE | VFS_EXEC) != 0)
        return -13; /* EACCES */

    if (old_node->mount != parent->mount) return -18;
    if (vfs_readonly(parent)) return -30;
    if (parent->ops && parent->ops->link) {
        int rc = parent->ops->link(parent, old_node, link_name);
        if (!rc) inotify_emit(parent_path, link_name, IN_CREATE, 0);
        return rc;
    }

    return -1;
}


ssize_t vfs_readlink(const char *path, char *buf, size_t bufsiz) {
    if (!path || !buf || bufsiz == 0)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup_nofollow(full_path);
    if (!node)
        return -2;
    if (node->flags != VFS_TYPE_SYMLINK)
        return -22;

    if (node->ops && node->ops->readlink) {
        return node->ops->readlink(node, buf, bufsiz);
    } else if (node->device_data) {
        const char *tgt = (const char *)node->device_data;
        size_t len = strlen(tgt);
        if (len > bufsiz)
            len = bufsiz;
        memcpy(buf, tgt, len);
        return (ssize_t)len;
    }

    return -1;
}

int vfs_access(const char *path, int mode) {
    if (!path)
        return -22;

    char full_path[256];
    if (vfs_resolve_path(path, full_path, sizeof(full_path)) != 0)
        return -2;

    vfs_node_t *node = vfs_lookup(full_path);
    if (!node)
        return -2;

    if ((mode & 2) && vfs_readonly(node)) return -30;
    if (mode == 0) /* F_OK */
        return 0;

    int mask = 0;
    if (mode & 4) /* R_OK */
        mask |= VFS_READ;
    if (mode & 2) /* W_OK */
        mask |= VFS_WRITE;
    if (mode & 1) /* X_OK */
        mask |= VFS_EXEC;

    if (vfs_check_permission(node, mask) != 0)
        return -13;

    return 0;
}

/* Locks follow the open file description across dup/fork and are released
 * on final close, including process teardown. Conversion drops the old lock. */
bool fd_try_flock(file_descriptor_t *file, int operation) {
    static spinlock_t guard = SPINLOCK_INIT;
    uint64_t flags;
    spinlock_acquire_irqsave(&guard, &flags);
    int *count = &file->node->lock_count;
    if (file->flock_mode != operation) {
        if (file->flock_mode == 1) --*count;
        if (file->flock_mode == 2) *count = 0;
        file->flock_mode = 0;
        if (operation == 1 && *count >= 0) {
            ++*count;
            file->flock_mode = 1;
        } else if (operation == 2 && !*count) {
            *count = -1;
            file->flock_mode = 2;
        }
    }
    bool acquired = operation == 8 || operation == file->flock_mode;
    spinlock_release_irqrestore(&guard, flags);
    return acquired;
}

void fd_release(file_descriptor_t *f) {
    if (!f || (uintptr_t)f < 0xffff800000000000ULL)
        return;
    if (__atomic_sub_fetch(&f->refcount, 1, __ATOMIC_ACQ_REL) == 0) {
        epoll_file_release(f);
        if (f->node && (uintptr_t)f->node >= 0xffff800000000000ULL) {
            if (f->flock_mode) fd_try_flock(f, 8);
            if (f->node->flags == VFS_TYPE_BLOCKDEVICE) block_release_reservation(f);
            if ((f->node->flags == VFS_TYPE_PIPE) && f->node->device_data) {
                pipe_chan_t *p = (pipe_chan_t *)f->node->device_data;
                uint64_t flags;
                spinlock_acquire_irqsave(&p->lock, &flags);
                if (f->flags & O_WRONLY) {
                    p->writers--;
                } else {
                    p->readers--;
                }
                if (p->rnode == f->node)
                    p->rnode = NULL;
                if (p->wnode == f->node)
                    p->wnode = NULL;
                bool last = p->readers <= 0 && p->writers <= 0;
                if (!last) {
                    wait_queue_wake_all(&p->read_wq);
                    wait_queue_wake_all(&p->write_wq);
                    if (!p->writers) vfs_poll_notify(p->rnode, POLLHUP);
                    if (!p->readers) vfs_poll_notify(p->wnode, POLLERR);
                }
                spinlock_release_irqrestore(&p->lock, flags);
                if (last) kfree(p);
                kfree(f->node);
            } else if (vfs_managed_node(f->node)) {
                vfs_mount_t *mount = f->node->mount;
                f->node->ops->close(f->node);
                spinlock_acquire(&g_vfs_lock);
                mount->refs--;
                spinlock_release(&g_vfs_lock);
            } else if (f->node->ops && f->node->ops->file_release) {
                f->node->ops->file_release(f);
            } else if (f->node->ops && f->node->ops->close) {
                f->node->ops->close(f->node);
            }
        }
        kfree(f->open_path);
        kfree(f);
    }
}
