#include <fs/initramfs.h>
#include <fs/devfs.h>
#include <fs/pipe.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

typedef struct initramfs_entry {
    vfs_node_t node;
    void *data;
    size_t capacity;
    bool is_dynamic_data;
    struct initramfs_entry **children;
    size_t child_count;
    size_t child_capacity;
    uint32_t refs;
    file_version_t version;
} initramfs_entry_t;

static vfs_ops_t g_initramfs_file_ops;
static vfs_ops_t g_initramfs_dir_ops;
static vfs_ops_t g_initramfs_symlink_ops;

/* Hold the namespace lock until lookup has pinned the entry. An unlink or
 * replacement drops only the tree's reference, not an open description's. */
static spinlock_t tree_lock = SPINLOCK_INIT;

static void changed_locked(initramfs_entry_t *entry) {
    vfs_mutated();
    entry->version.changes++;
}

static int initramfs_version(vfs_node_t *node, file_version_t *out) {
    spinlock_acquire(&tree_lock);
    *out = ((initramfs_entry_t *)node)->version;
    spinlock_release(&tree_lock);
    return 0;
}

static int initramfs_retain(vfs_node_t *node) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    __atomic_add_fetch(&entry->refs, 1, __ATOMIC_RELAXED);
    return 0;
}

static int initramfs_release(vfs_node_t *node) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL)) {
        if (entry->is_dynamic_data) kfree(entry->data);
        kfree(entry->children);
        kfree(entry);
    }
    return 0;
}

static size_t parse_octal(const char *str, size_t max_len) {
    size_t result = 0;
    for (size_t i = 0; i < max_len && str[i] >= '0' && str[i] <= '7'; i++) {
        result = (result << 3) | (str[i] - '0');
    }
    return result;
}

static ssize_t initramfs_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || !buffer || offset < 0)
        return 0;

    spinlock_acquire(&tree_lock);
    if (!entry->data || (size_t)offset >= node->length) size = 0;
    else {
        if (size > node->length - offset) size = node->length - offset;
        memcpy(buffer, (const char *)entry->data + offset, size);
    }
    spinlock_release(&tree_lock);
    return (ssize_t)size;
}

static ssize_t write_locked(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || !buffer)
        return -1;

    size_t required = (size_t)offset + size;
    if (!entry->is_dynamic_data || required > entry->capacity) {
        size_t new_cap = (required > entry->capacity * 2) ? required + 512 : (entry->capacity * 2 + 512);
        void *new_data = kmalloc(new_cap);
        if (!new_data)
            return -1;

        if (entry->data && node->length > 0) {
            memcpy(new_data, entry->data, node->length);
        }
        if (entry->is_dynamic_data && entry->data) {
            kfree(entry->data);
        }

        entry->data = new_data;
        entry->capacity = new_cap;
        entry->is_dynamic_data = true;
    }

    memcpy((char *)entry->data + offset, buffer, size);
    if ((size_t)offset + size > node->length) {
        node->length = (size_t)offset + size;
    }

    return (ssize_t)size;
}

static ssize_t initramfs_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    spinlock_acquire(&tree_lock);
    ssize_t result = write_locked(node, offset, size, buffer);
    if (result > 0) changed_locked((initramfs_entry_t *)node);
    spinlock_release(&tree_lock);
    return result;
}

static int truncate_locked(vfs_node_t *node, off_t length) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || length < 0)
        return -1;

    if ((size_t)length > entry->capacity) {
        size_t new_cap = (size_t)length + 512;
        void *new_data = kzalloc(new_cap);
        if (!new_data)
            return -1;

        if (entry->data && node->length > 0) {
            memcpy(new_data, entry->data, node->length);
        }
        if (entry->is_dynamic_data && entry->data) {
            kfree(entry->data);
        }

        entry->data = new_data;
        entry->capacity = new_cap;
        entry->is_dynamic_data = true;
    }

    node->length = (size_t)length;
    return 0;
}

static int initramfs_truncate(vfs_node_t *node, off_t length) {
    spinlock_acquire(&tree_lock);
    int rc = truncate_locked(node, length);
    if (!rc) changed_locked((initramfs_entry_t *)node);
    spinlock_release(&tree_lock);
    return rc;
}

static struct vfs_dirent *initramfs_readdir(vfs_node_t *node, uint32_t index) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || index >= entry->child_count || !entry->children)
        return NULL;

    static vfs_dirent_t dirent;
    memset(&dirent, 0, sizeof(dirent));
    strncpy(dirent.name, entry->children[index]->node.name, sizeof(dirent.name) - 1);
    dirent.inode = entry->children[index]->node.inode;
    dirent.type = entry->children[index]->node.flags;

    return &dirent;
}

static vfs_node_t *initramfs_finddir(vfs_node_t *node, const char *name) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || !name) return NULL;
    vfs_node_t *found = NULL;
    spinlock_acquire(&tree_lock);
    for (size_t i = 0; i < entry->child_count; i++) {
        if (strcmp(entry->children[i]->node.name, name) == 0) {
            found = &entry->children[i]->node;
            if (vfs_managed_node(found) && sched_get_current_thread() && vfs_pin_lookup(found)) found = NULL;
            break;
        }
    }
    spinlock_release(&tree_lock);
    return found;
}

static int add_child_locked(initramfs_entry_t *parent, initramfs_entry_t *child) {
    if (!parent || !child)
        return -1;

    if (parent->child_count >= parent->child_capacity) {
        size_t new_cap = (parent->child_capacity == 0) ? 16 : (parent->child_capacity * 2);
        initramfs_entry_t **new_children = (initramfs_entry_t **)kmalloc(new_cap * sizeof(initramfs_entry_t *));
        if (!new_children)
            return -1;

        if (parent->children && parent->child_count > 0) {
            memcpy(new_children, parent->children, parent->child_count * sizeof(initramfs_entry_t *));
            kfree(parent->children);
        }

        parent->children = new_children;
        parent->child_capacity = new_cap;
    }

    child->version.filesystem = parent->version.filesystem;
    parent->children[parent->child_count++] = child;
    changed_locked(parent);
    return 0;
}

static int initramfs_add_child(initramfs_entry_t *parent, initramfs_entry_t *child) {
    spinlock_acquire(&tree_lock);
    int rc = parent->node.nlink ? 0 : -2;
    for (size_t i = 0; !rc && i < parent->child_count; ++i)
        if (!strcmp(parent->children[i]->node.name, child->node.name)) rc = -17;
    if (!rc) rc = add_child_locked(parent, child);
    spinlock_release(&tree_lock);
    if (rc) initramfs_release(&child->node);
    return rc;
}

static initramfs_entry_t *create_entry(const char *name, uint32_t flags, size_t size, void *data, mode_t mode,
                                       uid_t uid, gid_t gid) {
    initramfs_entry_t *entry = (initramfs_entry_t *)kzalloc(sizeof(initramfs_entry_t));
    if (!entry)
        return NULL;

    strncpy(entry->node.name, name, sizeof(entry->node.name) - 1);
    static uint32_t next_inode;
    entry->node.inode = __atomic_add_fetch(&next_inode, 1, __ATOMIC_RELAXED);
    entry->version = (file_version_t){0, entry->node.inode, vfs_unique_id(), 0};
    entry->refs = entry->node.nlink = 1;
    entry->node.flags = flags;
    entry->node.length = size;
    entry->node.permissions = mode ? mode : ((flags == VFS_TYPE_DIRECTORY) ? 0755 : 0644);
    entry->node.uid = uid;
    entry->node.gid = gid;

    if (flags == VFS_TYPE_DIRECTORY) {
        entry->node.ops = &g_initramfs_dir_ops;
        entry->child_capacity = 16;
        entry->children = (initramfs_entry_t **)kzalloc(entry->child_capacity * sizeof(initramfs_entry_t *));
    } else if (flags == VFS_TYPE_SYMLINK) {
        entry->node.ops = &g_initramfs_symlink_ops;
    } else {
        entry->node.ops = &g_initramfs_file_ops;
    }

    entry->data = data;
    entry->capacity = size;
    entry->is_dynamic_data = false;
    entry->node.device_data = data;
    return entry;
}

static int initramfs_create(vfs_node_t *parent, const char *name, mode_t mode) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY)
        return -1;

    process_t *curr = sched_get_current_process();
    uid_t uid = curr ? curr->euid : 0;
    gid_t gid = curr ? curr->egid : 0;

    initramfs_entry_t *child = create_entry(name, VFS_TYPE_FILE, 0, NULL, mode ? mode : 0644, uid, gid);
    if (!child)
        return -1;

    child->is_dynamic_data = true;
    return initramfs_add_child(p, child);
}

static int initramfs_mknod(vfs_node_t *parent, const char *name, mode_t mode, dev_t dev) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY)
        return -1;

    process_t *curr = sched_get_current_process();
    if (S_ISCHR(mode) || S_ISBLK(mode)) {
        if (curr && curr->euid != 0)
            return -1; /* -EPERM */
    }

    uid_t uid = curr ? curr->euid : 0;
    gid_t gid = curr ? curr->egid : 0;
    uint32_t flags = VFS_TYPE_FILE;
    if (S_ISCHR(mode))
        flags = VFS_TYPE_CHARDEVICE;
    else if (S_ISBLK(mode))
        flags = VFS_TYPE_BLOCKDEVICE;
    else if (S_ISFIFO(mode))
        flags = VFS_TYPE_PIPE;

    initramfs_entry_t *child = create_entry(name, flags, 0, NULL, mode ? mode : 0644, uid, gid);
    if (!child)
        return -1;

    child->node.rdev = (uint32_t)dev;
    if (flags == VFS_TYPE_CHARDEVICE || flags == VFS_TYPE_BLOCKDEVICE) {
        child->node.ops = devfs_find_ops_for_rdev(flags, (uint32_t)dev);
    } else if (flags == VFS_TYPE_PIPE) {
        pipe_chan_t *chan = (pipe_chan_t *)kzalloc(sizeof(pipe_chan_t));
        if (chan) {
            chan->readers = 1;
            chan->writers = 1;
            child->node.device_data = chan;
            child->node.ops = &g_fifo_ops;
        }
    }

    child->is_dynamic_data = true;
    return initramfs_add_child(p, child);
}

static int initramfs_mkdir(vfs_node_t *parent, const char *name, mode_t mode) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY)
        return -1;

    process_t *curr = sched_get_current_process();
    uid_t uid = curr ? curr->euid : 0;
    gid_t gid = curr ? curr->egid : 0;

    initramfs_entry_t *child = create_entry(name, VFS_TYPE_DIRECTORY, 0, NULL, mode ? mode : 0755, uid, gid);
    if (!child)
        return -1;

    return initramfs_add_child(p, child);
}

static int initramfs_symlink(vfs_node_t *parent, const char *name, const char *target) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY || !name || !target)
        return -1;

    process_t *curr = sched_get_current_process();
    uid_t uid = curr ? curr->euid : 0;
    gid_t gid = curr ? curr->egid : 0;

    size_t tlen = strlen(target) + 1;
    char *data = (char *)kmalloc(tlen);
    if (!data)
        return -1;
    memcpy(data, target, tlen);

    initramfs_entry_t *child = create_entry(name, VFS_TYPE_SYMLINK, tlen - 1, data, 0777, uid, gid);
    if (!child) {
        kfree(data);
        return -1;
    }
    child->is_dynamic_data = true;
    child->node.device_data = data;

    return initramfs_add_child(p, child);
}

static int initramfs_link(vfs_node_t *parent, vfs_node_t *source, const char *new_name) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    initramfs_entry_t *src = (initramfs_entry_t *)source;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY || !src || !new_name)
        return -1;

    void *data_copy = NULL;
    size_t cap = src->capacity;
    if (cap < src->node.length)
        cap = src->node.length;
    if (cap == 0 && src->node.length == 0)
        cap = 512;

    if (src->data && src->node.length > 0) {
        data_copy = kmalloc(cap);
        if (!data_copy)
            return -12; /* ENOMEM */
        memcpy(data_copy, src->data, src->node.length);
    }

    initramfs_entry_t *child = create_entry(new_name, src->node.flags, src->node.length,
                                            data_copy, src->node.permissions, src->node.uid, src->node.gid);
    if (!child) {
        if (data_copy) kfree(data_copy);
        return -12;
    }
    child->capacity = cap;
    child->is_dynamic_data = true;

    return initramfs_add_child(p, child);
}

static ssize_t initramfs_readlink(vfs_node_t *node, char *buf, size_t bufsiz) {
    initramfs_entry_t *entry = (initramfs_entry_t *)node;
    if (!entry || !entry->data || !buf || bufsiz == 0)
        return -1;

    size_t len = strlen((const char *)entry->data);
    if (len > bufsiz)
        len = bufsiz;

    memcpy(buf, entry->data, len);
    return (ssize_t)len;
}

static int initramfs_chmod(vfs_node_t *node, mode_t mode) {
    if (!node)
        return -1;
    spinlock_acquire(&tree_lock);
    node->permissions = (mode & 07777);
    changed_locked((initramfs_entry_t *)node);
    spinlock_release(&tree_lock);
    return 0;
}

static int initramfs_chown(vfs_node_t *node, uid_t uid, gid_t gid) {
    if (!node)
        return -1;
    spinlock_acquire(&tree_lock);
    if (uid != (uid_t)-1)
        node->uid = uid;
    if (gid != (gid_t)-1)
        node->gid = gid;
    changed_locked((initramfs_entry_t *)node);
    spinlock_release(&tree_lock);
    return 0;
}

static int unlink_locked(vfs_node_t *parent, const char *name, bool directory) {
    initramfs_entry_t *p = (initramfs_entry_t *)parent;
    if (!p || p->node.flags != VFS_TYPE_DIRECTORY || !name || !p->children)
        return -1;

    for (size_t i = 0; i < p->child_count; i++) {
        if (strcmp(p->children[i]->node.name, name) == 0) {
            initramfs_entry_t *target = p->children[i];

            if ((target->node.flags == VFS_TYPE_DIRECTORY) != directory) return directory ? -20 : -21;
            if (target->child_count) return -39;

            for (size_t j = i; j + 1 < p->child_count; j++) {
                p->children[j] = p->children[j + 1];
            }
            p->child_count--;
            target->node.nlink = 0;
            changed_locked(p);
            changed_locked(target);
            initramfs_release(&target->node);
            return 0;
        }
    }

    return -2; /* ENOENT */
}

static int initramfs_unlink(vfs_node_t *parent, const char *name) {
    spinlock_acquire(&tree_lock);
    int rc = unlink_locked(parent, name, false);
    spinlock_release(&tree_lock);
    return rc;
}

static int initramfs_rmdir(vfs_node_t *parent, const char *name) {
    spinlock_acquire(&tree_lock);
    int rc = unlink_locked(parent, name, true);
    spinlock_release(&tree_lock);
    return rc;
}

static int rename_locked(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent,
                         const char *new_name, unsigned flags, const publish_guard_t *guard) {
    initramfs_entry_t *old_p = (initramfs_entry_t *)old_parent;
    initramfs_entry_t *new_p = (initramfs_entry_t *)new_parent;

    if (!old_p || !new_p || !old_name || (!new_name && !guard) || !old_p->children)
        return -1;

    if (new_name && old_p == new_p && strcmp(old_name, new_name) == 0) {
        return guard ? -11 : 0;
    }

    /* Find target child in old_parent */
    initramfs_entry_t *target = NULL;
    size_t target_idx = 0;
    for (size_t i = 0; i < old_p->child_count; i++) {
        if (strcmp(old_p->children[i]->node.name, old_name) == 0) {
            target = old_p->children[i];
            target_idx = i;
            break;
        }
    }

    if (!target)
        return -2; /* ENOENT */

    if (!new_p->node.nlink) return -2;
    if (guard) {
        if ((!guard->tree && (target->node.flags != VFS_TYPE_FILE || target->node.nlink != 1)) ||
            !vfs_version_matches(&target->version, &guard->source) ||
            (guard->parent.filesystem && !vfs_version_matches(&new_p->version, &guard->parent)) ||
            (guard->epoch && guard->epoch != vfs_epoch())) return -11;
        if (!new_name) return unlink_locked(old_parent, old_name, target->node.flags == VFS_TYPE_DIRECTORY);
    }
    bool replaced = false;
    for (size_t i = 0; i < new_p->child_count; i++) {
        if (strcmp(new_p->children[i]->node.name, new_name) == 0) {
            if (flags & RENAME_NOREPLACE) return -17;
            initramfs_entry_t *dest = new_p->children[i];
            if (guard && (dest->node.flags != VFS_TYPE_FILE ||
                          !vfs_version_matches(&dest->version, &guard->destination))) return -11;
            int rc = unlink_locked(new_parent, new_name, target->node.flags == VFS_TYPE_DIRECTORY);
            if (rc) return rc;
            replaced = true;
            if (new_p == old_p && i < target_idx) --target_idx;
            break;
        }
    }

    if (guard && !replaced && !(flags & RENAME_NOREPLACE)) return -11;

    /* Grow the destination before detaching the source. A replacement has
     * already freed a slot, so it cannot fail here. */
    if (new_p != old_p) {
        if (add_child_locked(new_p, target)) return -12;
        for (size_t j = target_idx; j + 1 < old_p->child_count; j++)
            old_p->children[j] = old_p->children[j + 1];
        old_p->child_count--;
    }

    /* Update entry name */
    strncpy(target->node.name, new_name, sizeof(target->node.name) - 1);
    target->node.name[sizeof(target->node.name) - 1] = '\0';
    /* Publishing changes directory entries, not the staged file version. */
    changed_locked(old_p);

    return 0;
}

static int initramfs_publish(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent,
                             const char *new_name, unsigned flags, const publish_guard_t *guard) {
    spinlock_acquire(&tree_lock);
    int rc = rename_locked(old_parent, old_name, new_parent, new_name, flags, guard);
    spinlock_release(&tree_lock);
    return rc;
}

static int initramfs_rename(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent,
                            const char *new_name, unsigned flags) {
    return initramfs_publish(old_parent, old_name, new_parent, new_name, flags, NULL);
}

static initramfs_entry_t *add_path_to_tree(initramfs_entry_t *root, const char *path, uint32_t flags, size_t size,
                                           void *data, mode_t mode, uid_t uid, gid_t gid) {
    char clean_path[256];
    strncpy(clean_path, path, sizeof(clean_path) - 1);
    clean_path[sizeof(clean_path) - 1] = '\0';

    char *p = clean_path;
    while (*p == '/')
        p++;

    size_t len = strlen(p);
    while (len > 0 && p[len - 1] == '/') {
        p[--len] = '\0';
    }

    if (len == 0)
        return root;

    initramfs_entry_t *curr = root;
    char *token = p;
    char *slash;

    while (token && *token) {
        slash = strchr(token, '/');
        if (slash) {
            *slash = '\0';
        }

        /* Check if child exists */
        initramfs_entry_t *next = NULL;
        if (curr->children) {
            for (size_t i = 0; i < curr->child_count; i++) {
                if (strcmp(curr->children[i]->node.name, token) == 0) {
                    next = curr->children[i];
                    break;
                }
            }
        }

        if (!next) {
            uint32_t entry_flags = (slash != NULL) ? VFS_TYPE_DIRECTORY : flags;
            size_t entry_size = (slash != NULL) ? 0 : size;
            void *entry_data = (slash != NULL) ? NULL : data;
            mode_t entry_mode = (slash != NULL) ? 0755 : mode;

            next = create_entry(token, entry_flags, entry_size, entry_data, entry_mode, uid, gid);
            if (!next || initramfs_add_child(curr, next)) return NULL;
        }

        curr = next;
        if (slash) {
            token = slash + 1;
        } else {
            break;
        }
    }

    return curr;
}

vfs_node_t *initramfs_init(void *archive_ptr, size_t archive_size) {
    if (!archive_ptr || archive_size < 512)
        return NULL;

    g_initramfs_file_ops.read = initramfs_read;
    g_initramfs_file_ops.version = initramfs_version;
    g_initramfs_file_ops.write = initramfs_write;
    g_initramfs_file_ops.open = NULL;
    g_initramfs_file_ops.retain = initramfs_retain;
    g_initramfs_file_ops.close = initramfs_release;
    g_initramfs_file_ops.readdir = NULL;
    g_initramfs_file_ops.finddir = NULL;
    g_initramfs_file_ops.create = NULL;
    g_initramfs_file_ops.mkdir = NULL;
    g_initramfs_file_ops.chmod = initramfs_chmod;
    g_initramfs_file_ops.chown = initramfs_chown;
    g_initramfs_file_ops.truncate = initramfs_truncate;

    g_initramfs_dir_ops.read = NULL;
    g_initramfs_dir_ops.write = NULL;
    g_initramfs_dir_ops.open = NULL;
    g_initramfs_dir_ops.retain = initramfs_retain;
    g_initramfs_dir_ops.close = initramfs_release;
    g_initramfs_dir_ops.readdir = initramfs_readdir;
    g_initramfs_dir_ops.finddir = initramfs_finddir;
    g_initramfs_dir_ops.create = initramfs_create;
    g_initramfs_dir_ops.mkdir = initramfs_mkdir;
    g_initramfs_dir_ops.chmod = initramfs_chmod;
    g_initramfs_dir_ops.chown = initramfs_chown;
    g_initramfs_dir_ops.unlink = initramfs_unlink;
    g_initramfs_dir_ops.rmdir = initramfs_rmdir;
    g_initramfs_dir_ops.rename = initramfs_rename;
    g_initramfs_dir_ops.version = initramfs_version;
    g_initramfs_dir_ops.publish = initramfs_publish;
    g_initramfs_dir_ops.symlink = initramfs_symlink;
    g_initramfs_dir_ops.link = initramfs_link;
    g_initramfs_dir_ops.mknod = initramfs_mknod;

    g_initramfs_symlink_ops.read = NULL;
    g_initramfs_symlink_ops.version = initramfs_version;
    g_initramfs_symlink_ops.retain = initramfs_retain;
    g_initramfs_symlink_ops.close = initramfs_release;
    g_initramfs_symlink_ops.write = NULL;
    g_initramfs_symlink_ops.readlink = initramfs_readlink;
    g_initramfs_symlink_ops.chmod = initramfs_chmod;
    g_initramfs_symlink_ops.chown = initramfs_chown;

    initramfs_entry_t *root = create_entry("/", VFS_TYPE_DIRECTORY, 0, NULL, 0755, 0, 0);
    if (!root) return NULL;
    root->version.filesystem = vfs_unique_id();

    uint8_t *ptr = (uint8_t *)archive_ptr;
    uint8_t *end = ptr + archive_size;
    size_t file_count = 0;

    while (ptr + 512 <= end) {
        ustar_header_t *hdr = (ustar_header_t *)ptr;
        if (hdr->name[0] == '\0') {
            break; /* Zero block indicates end of archive */
        }

        size_t raw_tar_size = parse_octal(hdr->size, sizeof(hdr->size));
        size_t file_size = raw_tar_size;
        mode_t mode = (mode_t)parse_octal(hdr->mode, sizeof(hdr->mode));
        uid_t uid = (uid_t)parse_octal(hdr->uid, sizeof(hdr->uid));
        gid_t gid = (gid_t)parse_octal(hdr->gid, sizeof(hdr->gid));
        uint32_t flags = (hdr->typeflag == '5') ? VFS_TYPE_DIRECTORY : VFS_TYPE_FILE;
        void *file_data = NULL;
        bool is_dynamic = false;

        if (hdr->typeflag == '2' || hdr->typeflag == '1') {
            flags = VFS_TYPE_SYMLINK;
            /* In USTAR, symlink/hardlink target is in hdr->linkname (up to 100 bytes).
             * Allocate a null-terminated string so it can be safely read as target. */
            char *link_target = (char *)kmalloc(101);
            if (link_target) {
                memcpy(link_target, hdr->linkname, 100);
                link_target[100] = '\0';
                file_data = link_target;
                file_size = strlen(link_target);
                is_dynamic = true;
            }
        } else {
            file_data = (void *)(ptr + 512);
        }

        char full_name[256];
        if (hdr->prefix[0] != '\0') {
            size_t plen = strnlen(hdr->prefix, 155);
            size_t nlen = strnlen(hdr->name, 100);
            if (plen + 1 + nlen < sizeof(full_name)) {
                memcpy(full_name, hdr->prefix, plen);
                full_name[plen] = '/';
                memcpy(full_name + plen + 1, hdr->name, nlen);
                full_name[plen + 1 + nlen] = '\0';
            } else {
                strncpy(full_name, hdr->name, 100);
                full_name[100] = '\0';
            }
        } else {
            size_t nlen = strnlen(hdr->name, 100);
            memcpy(full_name, hdr->name, nlen);
            full_name[nlen] = '\0';
        }

        initramfs_entry_t *entry = add_path_to_tree(root, full_name, flags, file_size, file_data, mode, uid, gid);
        if (entry && is_dynamic) {
            entry->is_dynamic_data = true;
            entry->node.device_data = file_data;
        }
        file_count++;

        size_t block_count = DIV_ROUND_UP(raw_tar_size, 512);
        ptr += 512 + block_count * 512;
    }

    klog_info("Initramfs parsed: %lu files/directories unpacked into VFS", file_count);
    return &root->node;
}
