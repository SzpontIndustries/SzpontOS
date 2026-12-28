/*
 * SzpontOS - In-Memory RAM Filesystem (TmpFS)
 * Inspired by FreeBSD sys/fs/tmpfs/
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <fs/tmpfs.h>
#include <fs/vfs.h>
#include <fs/devfs.h>
#include <fs/pipe.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <kernel/string.h>
#include <kernel/spinlock.h>
#include <kernel/kprint.h>

/* Each level indexes six bits of the logical page number. Internal slots
 * point to tables; leaf slots hold direct mappings of individual PMM pages. */
#define TMPFS_INDEX_BITS 6
#define TMPFS_SLOTS (1UL << TMPFS_INDEX_BITS)
typedef struct tmpfs_index {
    void *slots[TMPFS_SLOTS];
} tmpfs_index_t;

/* used_pages counts logical reservations, including holes. */
typedef struct tmpfs_volume {
    spinlock_t lock;
    size_t pages, used_pages, inodes, used_inodes;
    unsigned root_shift;
} tmpfs_volume_t;

typedef struct tmpfs_node {
    vfs_node_t node;
    tmpfs_volume_t *volume;
    char *target; /* Symlinks remain contiguous for VFS path resolution. */
    tmpfs_index_t *index;
    size_t resident_pages, reserved_pages;
    struct tmpfs_node **children;
    size_t child_count;
    size_t child_capacity;
    size_t lookup_hint;
    struct tmpfs_node *parent;
    struct tmpfs_node *alias; /* Additional directory entries pin the original inode. */
    file_version_t version;
    vfs_times_t times;
    spinlock_t lock;
    uint32_t refs; /* Directory entry, lookup pins and open file descriptions. */
} tmpfs_node_t;

static int tmpfs_statfs(vfs_node_t *root, struct statfs *stats) {
    tmpfs_node_t *dir = (tmpfs_node_t *)root;
    tmpfs_volume_t *v = dir->volume;
    stats->f_type = 0x01021994;
    stats->f_bsize = stats->f_frsize = PAGE_SIZE;
    memcpy(stats->f_fsid, &dir->version.filesystem, sizeof(stats->f_fsid));
    spinlock_acquire(&v->lock);
    stats->f_blocks = v->pages;
    stats->f_bavail = stats->f_bfree = v->pages - v->used_pages;
    stats->f_files = v->inodes;
    stats->f_ffree = v->inodes - v->used_inodes;
    spinlock_release(&v->lock);
    return 0;
}

static size_t tmpfs_pages(size_t bytes) {
    return bytes / PAGE_SIZE + (bytes % PAGE_SIZE != 0);
}

/* Charge once at publication, not for hard links. An unlinked open file
 * continues to consume its quota until the final reference is dropped. */
static int tmpfs_attach(tmpfs_node_t *file, tmpfs_volume_t *v) {
    size_t pages = file->target ? tmpfs_pages(file->node.length + 1) : 0;
    spinlock_acquire(&v->lock);
    if (v->used_inodes == v->inodes || pages > v->pages - v->used_pages) {
        spinlock_release(&v->lock);
        return -28;
    }
    ++v->used_inodes;
    v->used_pages += pages;
    file->reserved_pages = pages;
    file->volume = v;
    spinlock_release(&v->lock);
    return 0;
}

static vfs_ops_t g_tmpfs_file_ops;
static vfs_ops_t g_tmpfs_dir_ops;
static vfs_ops_t g_tmpfs_symlink_ops;
static uint32_t g_tmpfs_next_inode = 10000;
/* Serialize changes to published parent links before locking any nodes.
 * Fresh children are initialized under their parent's lock before lookup
 * can expose them. An attached child keeps its parent nonempty, so a walk
 * under this lock needs neither ancestor locks nor extra references. */
static spinlock_t g_tmpfs_topology = SPINLOCK_INIT;

static tmpfs_node_t *tmpfs_inode(tmpfs_node_t *entry) {
    return entry->alias ? entry->alias : entry;
}

static void tmpfs_changed(tmpfs_node_t *node) {
    vfs_mutated();
    node->version.changes++;
    rtc_get_timespec(&node->times.ctime);
}

static void tmpfs_modified(tmpfs_node_t *node) {
    tmpfs_changed(node);
    node->times.mtime = node->times.ctime;
}

static void tmpfs_get_metadata(vfs_node_t *node, vfs_metadata_t *out) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    spinlock_acquire(&file->lock);
    out->times = file->times;
    out->size = node->length;
    size_t bytes = node->flags == VFS_TYPE_DIRECTORY ?
                   file->child_capacity * sizeof(*file->children) :
                   file->target ? node->length + 1 : file->resident_pages * PAGE_SIZE;
    out->blocks = bytes / 512 + (bytes % 512 != 0);
    spinlock_release(&file->lock);
}

static int tmpfs_set_times(vfs_node_t *node, const struct timespec_kernel *atime,
                           const struct timespec_kernel *mtime) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    spinlock_acquire(&file->lock);
    tmpfs_changed(file);
    if (atime) file->times.atime = *atime;
    if (mtime) file->times.mtime = *mtime;
    spinlock_release(&file->lock);
    return 0;
}

static int tmpfs_version(vfs_node_t *node, file_version_t *out) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    spinlock_acquire(&file->lock);
    *out = file->version;
    spinlock_release(&file->lock);
    return 0;
}

static int tmpfs_retain(vfs_node_t *node) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    __atomic_fetch_add(&tnode->refs, 1, __ATOMIC_RELAXED);
    return 0;
}

/* Build a missing branch privately. Only link it once the leaf has backing,
 * so ENOMEM never leaves empty tables or changes existing page mappings. */
static void *tmpfs_page(tmpfs_index_t **root, unsigned shift, size_t number, size_t *resident) {
    tmpfs_index_t *table = *root;
    if (!table) {
        if (!resident) return NULL;
        table = kzalloc(sizeof(*table));
        if (!table) return NULL;
    }
    void **slot = &table->slots[(number >> shift) & (TMPFS_SLOTS - 1)];
    void *page;
    if (shift) {
        tmpfs_index_t *child = *slot;
        page = tmpfs_page(&child, shift - TMPFS_INDEX_BITS, number, resident);
        *slot = child;
    } else {
        if (!*slot && resident) {
            uintptr_t phys = pmm_alloc_page();
            if (phys) {
                *slot = PHYS_TO_VIRT(phys);
                memset(*slot, 0, PAGE_SIZE);
                ++*resident;
            }
        }
        page = *slot;
    }
    if (!page && !*root) kfree(table);
    else *root = table;
    return page;
}

/* Keep the first 'keep' logical pages relative to this subtree. Skip whole
 * retained branches and reclaim empty tables even for sparse truncations. */
static tmpfs_index_t *tmpfs_prune(tmpfs_index_t *table, unsigned shift, size_t keep,
                                  size_t *resident) {
    size_t first = keep >> shift;
    for (size_t i = first; i < TMPFS_SLOTS; ++i) {
        void *slot = table->slots[i];
        if (!slot) continue;
        if (shift) {
            size_t prefix = i == first ? keep - (i << shift) : 0;
            table->slots[i] = tmpfs_prune(slot, shift - TMPFS_INDEX_BITS, prefix, resident);
        } else {
            pmm_free_page(VIRT_TO_PHYS(slot));
            table->slots[i] = NULL;
            --*resident;
        }
    }
    for (size_t i = 0; i < TMPFS_SLOTS; ++i)
        if (table->slots[i]) return table;
    kfree(table);
    return NULL;
}

static int tmpfs_release(vfs_node_t *node) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    if (__atomic_sub_fetch(&tnode->refs, 1, __ATOMIC_ACQ_REL) == 0) {
        if (tnode->alias) tmpfs_release(&tnode->alias->node);
        tmpfs_volume_t *v = tnode->volume;
        if (tnode->index) tmpfs_prune(tnode->index, v->root_shift, 0, &tnode->resident_pages);
        if (v) {
            spinlock_acquire(&v->lock);
            --v->used_inodes;
            v->used_pages -= tnode->reserved_pages;
            spinlock_release(&v->lock);
        }
        kfree(tnode->target);
        kfree(tnode->children);
        kfree(tnode);
    }
    return 0;
}

static tmpfs_node_t *tmpfs_alloc_node(const char *name, uint32_t flags, mode_t mode, uid_t uid, gid_t gid) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)kzalloc(sizeof(tmpfs_node_t));
    if (!tnode)
        return NULL;

    strncpy(tnode->node.name, name, sizeof(tnode->node.name) - 1);
    tnode->node.flags = flags;
    tnode->node.inode = __atomic_fetch_add(&g_tmpfs_next_inode, 1, __ATOMIC_RELAXED);
    tnode->version = (file_version_t){0, tnode->node.inode, vfs_unique_id(), 0};
    tnode->node.nlink = flags == VFS_TYPE_DIRECTORY ? 2 : 1;
    rtc_get_timespec(&tnode->times.ctime);
    tnode->times.atime = tnode->times.mtime = tnode->times.ctime;
    tnode->node.length = 0;
    tnode->node.uid = uid;
    tnode->node.gid = gid;
    tnode->node.permissions = mode;
    tnode->node.device_data = tnode;
    tnode->lock = SPINLOCK_INIT;
    tnode->refs = 1;

    if (flags == VFS_TYPE_DIRECTORY) {
        tnode->node.ops = &g_tmpfs_dir_ops;
        tnode->child_capacity = 16;
        tnode->children = (tmpfs_node_t **)kzalloc(tnode->child_capacity * sizeof(tmpfs_node_t *));
        if (!tnode->children) {
            kfree(tnode);
            return NULL;
        }
    } else if (flags == VFS_TYPE_SYMLINK) {
        tnode->node.ops = &g_tmpfs_symlink_ops;
    } else {
        tnode->node.ops = &g_tmpfs_file_ops;
    }

    return tnode;
}

static ssize_t tmpfs_file_read(vfs_node_t *node, off_t offset, size_t size, void *buffer) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    if (!file || !buffer || offset < 0) return -22;
    spinlock_acquire(&file->lock);
    size_t pos = (size_t)offset;
    size = pos < node->length ? MIN(size, node->length - pos) : 0;
    for (size_t done = 0; done < size;) {
        size_t start = pos % PAGE_SIZE;
        size_t chunk = MIN(size - done, PAGE_SIZE - start);
        const char *page = tmpfs_page(&file->index, file->volume->root_shift, pos / PAGE_SIZE, NULL);
        if (page) memcpy((char *)buffer + done, page + start, chunk);
        else memset((char *)buffer + done, 0, chunk);
        pos += chunk;
        done += chunk;
    }
    spinlock_release(&file->lock);
    return (ssize_t)size;
}

/* Search [page, limit) in absolute page numbers, returning limit on a miss.
 * A missing slot covers an entire hole, even when we start inside it. */
static size_t tmpfs_find_range(const tmpfs_index_t *table, unsigned shift,
                               size_t page, size_t limit, bool data) {
    if (!table) return data ? limit : page;
    size_t first = (page >> shift) & (TMPFS_SLOTS - 1);
    for (size_t i = first; i < TMPFS_SLOTS && page < limit; ++i) {
        const void *slot = table->slots[i];
        if (slot && shift) {
            size_t found = tmpfs_find_range(slot, shift - TMPFS_INDEX_BITS, page, limit, data);
            if (found < limit) return found;
        } else if ((slot != NULL) == data) {
            return page;
        }
        page = ((page >> shift) + 1) << shift;
    }
    return limit;
}

static off_t tmpfs_seek_range(vfs_node_t *node, off_t offset, bool data) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    if (!file || offset < 0) return -22;
    spinlock_acquire(&file->lock);
    size_t length = node->length;
    off_t result = -6; /* ENXIO at or beyond EOF, or no more data. */
    if ((size_t)offset < length) {
        size_t limit = tmpfs_pages(length);
        size_t page = (size_t)offset / PAGE_SIZE;
        if (file->resident_pages == limit) {
            result = data ? offset : (off_t)length;
        } else {
            size_t found = tmpfs_find_range(file->index, file->volume->root_shift, page, limit, data);
            if (found < limit) result = found == page ? offset : (off_t)(found * PAGE_SIZE);
            else if (!data) result = (off_t)length; /* Implicit hole at exact EOF. */
        }
    }
    spinlock_release(&file->lock);
    return result;
}

/* Caller holds the inode lock. No allocation under the volume lock. */
static int tmpfs_reserve(tmpfs_node_t *file, size_t length) {
    size_t pages = tmpfs_pages(length);
    size_t old = file->reserved_pages;
    if (pages == old) return 0;
    tmpfs_volume_t *v = file->volume;
    spinlock_acquire(&v->lock);
    if (pages > old && pages - old > v->pages - v->used_pages) {
        spinlock_release(&v->lock);
        return -28;
    }
    v->used_pages = v->used_pages - old + pages;
    file->reserved_pages = pages;
    spinlock_release(&v->lock);
    return 0;
}

static ssize_t tmpfs_file_write(vfs_node_t *node, off_t offset, size_t size, const void *buffer) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    if (!file || !buffer || offset < 0) return -22;
    if (!size) return 0;
    if (size > (size_t)(INT64_MAX - offset)) return -27;
    spinlock_acquire(&file->lock);
    size_t pos = (size_t)offset;
    int rc = tmpfs_reserve(file, MAX(node->length, pos + size));
    if (rc) {
        spinlock_release(&file->lock);
        return rc;
    }

    size_t done = 0;
    while (done < size) {
        size_t start = pos % PAGE_SIZE;
        size_t chunk = MIN(size - done, PAGE_SIZE - start);
        char *page = tmpfs_page(&file->index, file->volume->root_shift, pos / PAGE_SIZE,
                                &file->resident_pages);
        if (!page) break;
        memcpy(page + start, (const char *)buffer + done, chunk);
        pos += chunk;
        done += chunk;
    }
    if (done) {
        node->length = MAX(node->length, pos);
        tmpfs_modified(file);
    }
    /* A short write commits only its prefix. Returning excess quota cannot fail. */
    if (done < size) tmpfs_reserve(file, node->length);
    spinlock_release(&file->lock);
    return done ? (ssize_t)done : -12;
}

static int tmpfs_truncate(vfs_node_t *node, off_t length) {
    tmpfs_node_t *file = (tmpfs_node_t *)node;
    if (!file || length < 0) return -22;
    size_t end = (size_t)length;
    spinlock_acquire(&file->lock);
    if (end < node->length && file->index) {
        unsigned shift = file->volume->root_shift;
        size_t keep = tmpfs_pages(end);
        if (keep < file->reserved_pages)
            file->index = tmpfs_prune(file->index, shift, keep, &file->resident_pages);
        /* Bytes beyond EOF in a retained page must always be zero, including
         * when a later write skips past EOF without a truncate in between. */
        size_t tail = end % PAGE_SIZE;
        if (tail) {
            char *page = tmpfs_page(&file->index, shift, end / PAGE_SIZE, NULL);
            if (page) memset(page + tail, 0, PAGE_SIZE - tail);
        }
    }
    int rc = tmpfs_reserve(file, end);
    if (!rc && end != node->length) {
        node->length = end;
        tmpfs_modified(file);
    }
    spinlock_release(&file->lock);
    return rc;
}

static struct vfs_dirent *tmpfs_dir_readdir(vfs_node_t *node, uint32_t index) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    if (!tnode)
        return NULL;

    spinlock_acquire(&tnode->lock);
    if (index >= tnode->child_count || !tnode->children) {
        spinlock_release(&tnode->lock);
        return NULL;
    }

    vfs_dirent_t *entry = &sched_get_current_thread()->dirent;
    memset(entry, 0, sizeof(*entry));
    strncpy(entry->name, tnode->children[index]->node.name, sizeof(entry->name) - 1);
    entry->inode = tnode->children[index]->node.inode;
    entry->type = tnode->children[index]->node.flags;
    tnode->lookup_hint = index;

    spinlock_release(&tnode->lock);
    return entry;
}

static size_t tmpfs_child_index_locked(tmpfs_node_t *parent, const char *name) {
    /* Revalidate the slot under the lock: unlink and rename can move it. */
    size_t hint = parent->lookup_hint;
    if (hint < parent->child_count && !strcmp(parent->children[hint]->node.name, name)) return hint;
    for (size_t i = 0; i < parent->child_count; ++i)
        if (!strcmp(parent->children[i]->node.name, name)) return i;
    return parent->child_count;
}

static vfs_node_t *tmpfs_dir_finddir(vfs_node_t *node, const char *name) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    if (!tnode || !name)
        return NULL;

    spinlock_acquire(&tnode->lock);
    size_t i = tmpfs_child_index_locked(tnode, name);
    vfs_node_t *res = NULL;
    if (i < tnode->child_count) {
        tnode->lookup_hint = i;
        res = &tmpfs_inode(tnode->children[i])->node;
        /* Pin under the directory lock, before unlink can drop its
         * reference. VFS releases this pin at the end of the syscall. */
        if (res->ops && res->ops->retain && sched_get_current_thread() && vfs_pin_lookup(res))
            res = NULL;
    }
    spinlock_release(&tnode->lock);
    return res;
}

static int tmpfs_reserve_child_locked(tmpfs_node_t *parent) {
    if (parent->child_count >= parent->child_capacity) {
        size_t new_cap = (parent->child_capacity == 0) ? 16 : parent->child_capacity * 2;
        tmpfs_node_t **new_children = (tmpfs_node_t **)kmalloc(new_cap * sizeof(tmpfs_node_t *));
        if (!new_children) return -12;
        if (parent->children && parent->child_count > 0) {
            memcpy(new_children, parent->children, parent->child_count * sizeof(tmpfs_node_t *));
        }
        kfree(parent->children);
        parent->children = new_children;
        parent->child_capacity = new_cap;
    }

    return 0;
}

static int tmpfs_add_child(tmpfs_node_t *parent, tmpfs_node_t *child) {
    spinlock_acquire(&parent->lock);
    int error = parent->node.nlink ? 0 : -2;
    for (size_t i = 0; i < parent->child_count; ++i)
        if (!strcmp(parent->children[i]->node.name, child->node.name)) { error = -17; break; }
    if (!error) error = tmpfs_reserve_child_locked(parent);
    if (!error && !child->alias) error = tmpfs_attach(child, parent->volume);
    if (!error && child->alias) {
        tmpfs_node_t *inode = child->alias;
        spinlock_acquire(&inode->lock);
        if (!inode->node.nlink) error = -2;
        else {
            inode->node.nlink++;
            tmpfs_changed(inode);
        }
        spinlock_release(&inode->lock);
    }
    if (error) {
        spinlock_release(&parent->lock);
        tmpfs_release(&child->node);
        return error;
    }
    child->version.filesystem = parent->version.filesystem;
    if (child->node.flags == VFS_TYPE_DIRECTORY) parent->node.nlink++;
    tmpfs_modified(parent);
    parent->children[parent->child_count++] = child;
    child->parent = parent;
    spinlock_release(&parent->lock);
    return 0;
}

static int tmpfs_create_pinned(vfs_node_t *parent, const char *name, mode_t mode, vfs_node_t **out) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    if (!pnode || !name)
        return -22;

    if (tmpfs_dir_finddir(parent, name) != NULL)
        return -17; /* -EEXIST */

    process_t *proc = sched_get_current_process();
    uid_t uid = proc ? proc->euid : 0;
    gid_t gid = proc ? proc->egid : 0;

    tmpfs_node_t *child = tmpfs_alloc_node(name, VFS_TYPE_FILE, mode, uid, gid);
    if (!child)
        return -12; /* -ENOMEM */

    if (out) {
        int rc = vfs_pin_lookup(&child->node);
        if (rc) { tmpfs_release(&child->node); return rc; }
        *out = &child->node;
    }
    return tmpfs_add_child(pnode, child);
}

static int tmpfs_dir_create(vfs_node_t *parent, const char *name, mode_t mode) {
    return tmpfs_create_pinned(parent, name, mode, NULL);
}

static int tmpfs_dir_mknod(vfs_node_t *parent, const char *name, mode_t mode, dev_t dev) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    if (!pnode || !name)
        return -22;

    if (tmpfs_dir_finddir(parent, name) != NULL)
        return -17; /* -EEXIST */

    process_t *proc = sched_get_current_process();
    if (S_ISCHR(mode) || S_ISBLK(mode)) {
        if (proc && proc->euid != 0)
            return -1; /* -EPERM */
    }

    uid_t uid = proc ? proc->euid : 0;
    gid_t gid = proc ? proc->egid : 0;
    uint32_t flags = VFS_TYPE_FILE;
    if (S_ISCHR(mode))
        flags = VFS_TYPE_CHARDEVICE;
    else if (S_ISBLK(mode))
        flags = VFS_TYPE_BLOCKDEVICE;
    else if (S_ISFIFO(mode))
        flags = VFS_TYPE_PIPE;
    else if (S_ISDIR(mode))
        flags = VFS_TYPE_DIRECTORY;

    tmpfs_node_t *child = tmpfs_alloc_node(name, flags, mode, uid, gid);
    if (!child)
        return -12; /* -ENOMEM */

    child->node.rdev = (uint32_t)dev;
    if (flags == VFS_TYPE_CHARDEVICE || flags == VFS_TYPE_BLOCKDEVICE) {
        child->node.ops = devfs_find_ops_for_rdev(flags, (uint32_t)dev);
    } else if (flags == VFS_TYPE_PIPE) {
        pipe_chan_t *p = (pipe_chan_t *)kzalloc(sizeof(pipe_chan_t));
        if (p) {
            p->readers = 1;
            p->writers = 1;
            child->node.device_data = p;
            child->node.ops = &g_fifo_ops;
        }
    }

    return tmpfs_add_child(pnode, child);
}

static int tmpfs_mkdir_version(vfs_node_t *parent, const char *name, mode_t mode, file_version_t *out) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    if (!pnode || !name)
        return -22;

    if (tmpfs_dir_finddir(parent, name) != NULL)
        return -17; /* -EEXIST */

    process_t *proc = sched_get_current_process();
    uid_t uid = proc ? proc->euid : 0;
    gid_t gid = proc ? proc->egid : 0;

    tmpfs_node_t *child = tmpfs_alloc_node(name, VFS_TYPE_DIRECTORY, mode, uid, gid);
    if (!child)
        return -12; /* -ENOMEM */

    if (out) {
        *out = child->version;
        out->filesystem = pnode->version.filesystem;
    }
    return tmpfs_add_child(pnode, child);
}

static int tmpfs_symlink_version(vfs_node_t *parent, const char *name, const char *target, file_version_t *out) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    if (!pnode || !name || !target)
        return -1;

    process_t *proc = sched_get_current_process();
    uid_t uid = proc ? proc->euid : 0;
    gid_t gid = proc ? proc->egid : 0;

    tmpfs_node_t *child = tmpfs_alloc_node(name, VFS_TYPE_SYMLINK, 0777, uid, gid);
    if (!child)
        return -1;

    size_t tlen = strlen(target) + 1;
    child->target = kmalloc(tlen);
    if (!child->target) {
        kfree(child);
        return -1;
    }
    memcpy(child->target, target, tlen);
    child->node.length = tlen - 1;
    child->node.device_data = child->target;

    if (out) {
        *out = child->version;
        out->filesystem = pnode->version.filesystem;
    }
    return tmpfs_add_child(pnode, child);
}

static int tmpfs_dir_mkdir(vfs_node_t *parent, const char *name, mode_t mode) {
    return tmpfs_mkdir_version(parent, name, mode, NULL);
}

static int tmpfs_dir_symlink(vfs_node_t *parent, const char *name, const char *target) {
    return tmpfs_symlink_version(parent, name, target, NULL);
}

static int tmpfs_stage(vfs_node_t *parent, const char *name, const char *target, file_version_t *out) {
    return target ? tmpfs_symlink_version(parent, name, target, out) : tmpfs_mkdir_version(parent, name, 0700, out);
}

static ssize_t tmpfs_readlink(vfs_node_t *node, char *buf, size_t bufsiz) {
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    if (!tnode || !tnode->target || !buf || bufsiz == 0)
        return -1;

    size_t len = tnode->node.length;
    if (len > bufsiz)
        len = bufsiz;

    memcpy(buf, tnode->target, len);
    return (ssize_t)len;
}

static void tmpfs_erase_slot_locked(tmpfs_node_t *parent, size_t index) {
    for (size_t i = index; i + 1 < parent->child_count; ++i)
        parent->children[i] = parent->children[i + 1];
    parent->children[--parent->child_count] = NULL;
}

/* Parent and underlying inode are locked. Drop the entry reference only
 * after unlocking; open descriptions and other aliases keep the inode. */
static void tmpfs_drop_link_locked(tmpfs_node_t *entry) {
    tmpfs_node_t *inode = tmpfs_inode(entry);
    if (inode->node.flags == VFS_TYPE_DIRECTORY) {
        entry->parent->node.nlink--;
        inode->node.nlink = 0;
    } else {
        inode->node.nlink--;
    }
    entry->parent = NULL;
    tmpfs_changed(inode);
}

static int tmpfs_remove(vfs_node_t *parent, const char *name, bool directory) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    if (!pnode || !name) return -22;

    spinlock_acquire(&g_tmpfs_topology);
    spinlock_acquire(&pnode->lock);
    size_t index = tmpfs_child_index_locked(pnode, name);
    int result = -2;
    tmpfs_node_t *victim = NULL;
    if (index < pnode->child_count) {
        tmpfs_node_t *entry = pnode->children[index];
        tmpfs_node_t *inode = tmpfs_inode(entry);
        spinlock_acquire(&inode->lock);
        if (directory != (inode->node.flags == VFS_TYPE_DIRECTORY)) {
            result = directory ? -20 : -21;
        } else if (directory && inode->child_count) {
            result = -39;
        } else {
            tmpfs_drop_link_locked(entry);
            tmpfs_erase_slot_locked(pnode, index);
            tmpfs_modified(pnode);
            victim = entry;
            result = 0;
        }
        spinlock_release(&inode->lock);
    }
    spinlock_release(&pnode->lock);
    spinlock_release(&g_tmpfs_topology);
    if (victim) tmpfs_release(&victim->node);
    return result;
}

static int tmpfs_dir_unlink(vfs_node_t *parent, const char *name) {
    return tmpfs_remove(parent, name, false);
}

static int tmpfs_dir_rmdir(vfs_node_t *parent, const char *name) {
    return tmpfs_remove(parent, name, true);
}

static int tmpfs_dir_publish(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent,
                             const char *new_name, unsigned flags, const publish_guard_t *guard) {
    tmpfs_node_t *old_p = (tmpfs_node_t *)old_parent;
    tmpfs_node_t *new_p = (tmpfs_node_t *)new_parent;
    if (!old_p || !new_p || !old_name || (!new_name && !guard))
        return -22;
    if (new_parent->ops != &g_tmpfs_dir_ops || old_p->version.filesystem != new_p->version.filesystem)
        return -18;

    /* Topology -> ordered parents -> child directories -> non-directory
     * inodes. Creation can take a parent then a non-directory alias inode. */
    spinlock_acquire(&g_tmpfs_topology);
    tmpfs_node_t *first = (uintptr_t)old_p < (uintptr_t)new_p ? old_p : new_p;
    tmpfs_node_t *second = first == old_p ? new_p : old_p;
    spinlock_acquire(&first->lock);
    if (second != first) spinlock_acquire(&second->lock);
    int result = 0;
    tmpfs_node_t *victim = NULL;
    tmpfs_node_t *inode1 = NULL, *inode2 = NULL;
    size_t target_idx = tmpfs_child_index_locked(old_p, old_name);
    if (!old_parent->nlink || !new_parent->nlink || target_idx == old_p->child_count) {
        result = guard ? -11 : -2;
        goto out;
    }

    tmpfs_node_t *target = old_p->children[target_idx];
    size_t dst = new_name ? tmpfs_child_index_locked(new_p, new_name) : new_p->child_count;
    tmpfs_node_t *src = tmpfs_inode(target);
    tmpfs_node_t *dest = dst < new_p->child_count ? tmpfs_inode(new_p->children[dst]) : NULL;
    if (dest && (flags & RENAME_NOREPLACE)) {
        result = -17;
        goto out;
    }
    if (dest == src) {
        if (guard) result = -11;
        goto out;
    }
    if (guard && ((!guard->tree && src->node.flags != VFS_TYPE_FILE &&
                   !(guard->link_entry && src->node.flags == VFS_TYPE_SYMLINK)) ||
                  (dest && dest->node.flags != VFS_TYPE_FILE &&
                   !(guard->link_entry && dest->node.flags == VFS_TYPE_SYMLINK)))) {
        result = -11;
        goto out;
    }
    bool directory = src->node.flags == VFS_TYPE_DIRECTORY;
    if (directory && new_name && old_p != new_p) {
        for (tmpfs_node_t *ancestor = new_p; ancestor; ancestor = ancestor->parent) {
            if (ancestor == src) {
                result = -22; /* EINVAL: includes new_p == src */
                goto out;
            }
        }
    }
    if (dest && directory != (dest->node.flags == VFS_TYPE_DIRECTORY)) {
        result = directory ? -20 : -21; /* ENOTDIR / EISDIR */
        goto out;
    }
    /* Moving a directory over its own parent: already locked and nonempty. */
    if (dest == old_p) {
        result = -39;
        goto out;
    }
    inode1 = src;
    inode2 = dest;
    if (dest && (uintptr_t)dest < (uintptr_t)src) {
        inode1 = dest;
        inode2 = src;
    }
    spinlock_acquire(&inode1->lock);
    if (inode2) spinlock_acquire(&inode2->lock);
    if (guard) {
        if (!vfs_version_matches(&src->version, &guard->source) ||
            (!guard->tree && !guard->link_entry && src->node.nlink != 1) ||
            (guard->parent.filesystem && !vfs_version_matches(&new_p->version, &guard->parent)) ||
            (guard->epoch && guard->epoch != vfs_epoch()) ||
            (new_name && !(flags & RENAME_NOREPLACE) &&
             (!dest || !vfs_version_matches(&dest->version, &guard->destination)))) {
            result = -11;
            goto out;
        }
    }
    if (directory && ((!new_name && src->child_count) || (dest && dest->child_count))) {
        result = -39;
        goto out;
    }
    if (!new_name) {
        victim = target;
        tmpfs_drop_link_locked(victim);
    } else if (dest) {
        victim = new_p->children[dst];
        tmpfs_drop_link_locked(victim);
        new_p->children[dst] = target;
    } else if (old_p != new_p) {
        /* Reserve before detaching so allocation failure leaves both names intact. */
        result = tmpfs_reserve_child_locked(new_p);
        if (result) goto out;
        new_p->children[new_p->child_count++] = target;
    }
    if (old_p != new_p || victim) tmpfs_erase_slot_locked(old_p, target_idx);
    tmpfs_modified(old_p);
    if (!new_name) goto out;
    if (old_p != new_p) {
        if (directory) {
            old_parent->nlink--;
            new_parent->nlink++;
        }
        tmpfs_modified(new_p);
    }
    /* Moving a name preserves the published source version. */
    target->parent = new_p;
    strncpy(target->node.name, new_name, sizeof(target->node.name) - 1);
    target->node.name[sizeof(target->node.name) - 1] = '\0';
out:
    if (inode2) spinlock_release(&inode2->lock);
    if (inode1) spinlock_release(&inode1->lock);
    if (second != first) spinlock_release(&second->lock);
    spinlock_release(&first->lock);
    spinlock_release(&g_tmpfs_topology);
    if (victim) tmpfs_release(&victim->node);
    return result;
}

static int tmpfs_dir_rename(vfs_node_t *old_parent, const char *old_name, vfs_node_t *new_parent,
                            const char *new_name, unsigned flags) {
    return tmpfs_dir_publish(old_parent, old_name, new_parent, new_name, flags, NULL);
}

static int tmpfs_chmod(vfs_node_t *node, mode_t mode) {
    if (!node)
        return -1;
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    spinlock_acquire(&tnode->lock);
    if (node->permissions != (mode & 07777)) tmpfs_changed(tnode);
    node->permissions = mode & 07777;
    spinlock_release(&tnode->lock);
    return 0;
}

static int tmpfs_chown(vfs_node_t *node, uid_t uid, gid_t gid) {
    if (!node)
        return -1;
    tmpfs_node_t *tnode = (tmpfs_node_t *)node;
    spinlock_acquire(&tnode->lock);
    if ((uid != (uid_t)-1 && node->uid != uid) || (gid != (gid_t)-1 && node->gid != gid))
        tmpfs_changed(tnode);
    if (uid != (uid_t)-1)
        node->uid = uid;
    if (gid != (gid_t)-1)
        node->gid = gid;
    spinlock_release(&tnode->lock);
    return 0;
}

static int tmpfs_dir_link(vfs_node_t *parent, vfs_node_t *source, const char *new_name) {
    tmpfs_node_t *pnode = (tmpfs_node_t *)parent;
    tmpfs_node_t *src_node = (tmpfs_node_t *)source;
    if (!pnode || !src_node || !new_name)
        return -1;
    if (source->flags == VFS_TYPE_DIRECTORY) return -1;
    if (src_node->version.filesystem != pnode->version.filesystem) return -18;

    if (tmpfs_dir_finddir(parent, new_name) != NULL)
        return -17; /* EEXIST */

    /* The alias owns only a name and a reference, never a copy of the data. */
    tmpfs_node_t *child = (tmpfs_node_t *)kzalloc(sizeof(tmpfs_node_t));
    if (!child)
        return -12; /* ENOMEM */

    strncpy(child->node.name, new_name, sizeof(child->node.name) - 1);
    child->node.flags = src_node->node.flags;
    child->node.inode = src_node->node.inode;
    child->refs = 1;
    child->alias = src_node;
    tmpfs_retain(source);

    return tmpfs_add_child(pnode, child);
}

static vfs_ops_t g_tmpfs_file_ops = {.read = tmpfs_file_read,
                                     .get_metadata = tmpfs_get_metadata, .set_times = tmpfs_set_times,
                                     .version = tmpfs_version,
                                     .write = tmpfs_file_write,
                                     .seek_range = tmpfs_seek_range,
                                     .open = NULL,
                                      .close = tmpfs_release,
                                      .retain = tmpfs_retain,
                                     .chmod = tmpfs_chmod,
                                     .chown = tmpfs_chown,
                                     .truncate = tmpfs_truncate};

static vfs_ops_t g_tmpfs_dir_ops = {.version = tmpfs_version, .stage = tmpfs_stage,
                                    .statfs = tmpfs_statfs,
                                    .get_metadata = tmpfs_get_metadata, .set_times = tmpfs_set_times,
                                    .readdir = tmpfs_dir_readdir,
                                    .retain = tmpfs_retain,
                                    .close = tmpfs_release,
                                    .finddir = tmpfs_dir_finddir,
                                    .create = tmpfs_dir_create,
                                    .mkdir = tmpfs_dir_mkdir,
                                    .unlink = tmpfs_dir_unlink,
                                    .rmdir = tmpfs_dir_rmdir,
                                    .rename = tmpfs_dir_rename,
                                    .create_pinned = tmpfs_create_pinned,
                                    .publish = tmpfs_dir_publish,
                                    .symlink = tmpfs_dir_symlink,
                                    .link = tmpfs_dir_link,
                                    .chmod = tmpfs_chmod,
                                    .chown = tmpfs_chown,
                                    .mknod = tmpfs_dir_mknod};

static vfs_ops_t g_tmpfs_symlink_ops = {.version = tmpfs_version,
                                        .get_metadata = tmpfs_get_metadata,
                                        .set_times = tmpfs_set_times,
                                        .retain = tmpfs_retain,
                                        .close = tmpfs_release,
                                        .write = NULL,
                                        .readlink = tmpfs_readlink,
                                        .chmod = tmpfs_chmod,
                                        .chown = tmpfs_chown};

vfs_node_t *tmpfs_create_fs(const char *name, mode_t mode, uid_t uid, gid_t gid) {
    tmpfs_node_t *root = tmpfs_alloc_node(name, VFS_TYPE_DIRECTORY, mode, uid, gid);
    if (!root) return NULL;
    /* Fixed per-mount ceilings: half the free pages at mount time for
     * payloads, one inode per two payload pages. No physical preallocation. */
    tmpfs_volume_t *v = kzalloc(sizeof(*v));
    if (v) {
        v->lock = SPINLOCK_INIT;
        v->pages = pmm_get_free_memory() / PAGE_SIZE / 2;
        for (size_t count = v->pages; count > TMPFS_SLOTS; count = DIV_ROUND_UP(count, TMPFS_SLOTS))
            v->root_shift += TMPFS_INDEX_BITS;
        v->inodes = v->pages / 2;
    }
    if (!v || tmpfs_attach(root, v)) {
        kfree(v);
        tmpfs_release(&root->node);
        return NULL;
    }
    root->version.filesystem = vfs_unique_id();
    return &root->node;
}

void tmpfs_init(void) {
    vfs_node_t *tmp_root = tmpfs_create_fs("tmp", 01777, 0, 0);
    if (tmp_root) {
        vfs_mount_fs("/tmp", tmp_root, "tmpfs", "tmpfs", 0);
        klog_info("tmpfs: Mounted in-memory filesystem at '/tmp'");
    }

    vfs_node_t *run_root = tmpfs_create_fs("run", 0755, 0, 0);
    if (run_root) {
        vfs_mount_fs("/run", run_root, "tmpfs", "tmpfs", 0);
        klog_info("tmpfs: Mounted in-memory filesystem at '/run'");
    }
}
