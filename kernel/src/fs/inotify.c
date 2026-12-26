/*
 * SzpontOS - Linux-compatible inotify(7) Kernel Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <fs/inotify.h>
#include <fs/vfs.h>
#include <mm/heap.h>
#include <mm/usercopy.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

static inotify_instance_t *g_inotify_head = NULL;
static spinlock_t g_inotify_global_lock = SPINLOCK_INIT;

/* One binding per open description, including opens preceding add_watch.
 * Only the directory entry changes on rename. No filesystem callbacks under
 * the notification lock (in particular, none from final fd_release). */
typedef struct inotify_binding {
    inotify_key_t object, parent;
    char name[128];
    struct inotify_binding *next, **prev;
} inotify_binding_t;

static inotify_binding_t *bindings;

static inotify_key_t key_of(vfs_node_t *node) {
    if (!node) return (inotify_key_t){0};
    file_version_t version = {0};
    if (node->ops && node->ops->version) {
        if (node->ops->version(node, &version)) return (inotify_key_t){0};
    } else if (!node->inode) {
        version.generation = (uintptr_t)node;
    }
    return (inotify_key_t){node->mount, version.generation, node->inode};
}

static bool same(inotify_key_t a, inotify_key_t b) {
    return a.mount && a.mount == b.mount && a.inode == b.inode && a.generation == b.generation;
}

static ssize_t inotify_vfs_read(file_descriptor_t *file, void *buffer, size_t size) {
    vfs_node_t *node = file->node;
    if (!node || !node->device_data || !buffer)
        return -14; /* -EFAULT */
    if (size < sizeof(struct inotify_event))
        return -22; /* -EINVAL */

    inotify_instance_t *inst = (inotify_instance_t *)node->device_data;
    size_t bytes_copied = 0;

    while (1) {
        if (process_exit_pending()) return -4;
        spinlock_acquire(&inst->lock);
        if (inst->events_head != NULL) {
            break;
        }

        if (file->flags & IN_NONBLOCK) {
            spinlock_release(&inst->lock);
            return -11; /* -EAGAIN */
        }

        /* A detach wakes every reader, including readers in other processes.
         * Only stop if this process has lost its last descriptor. */
        process_t *proc = sched_get_current_process();
        int fd = 0;
        while (fd < MAX_FD && __atomic_load_n(&proc->fds[fd], __ATOMIC_ACQUIRE) != file) ++fd;
        if (fd == MAX_FD) {
            spinlock_release(&inst->lock);
            return -9;
        }
        thread_t *self = sched_get_current_thread();
        if ((proc->pending_signals | self->thread_pending) & ~self->blocked_signals) {
            spinlock_release(&inst->lock);
            return -4;
        }
        wait_node_t waiter;
        wait_queue_prepare(&inst->wq, &waiter, NULL);
        spinlock_release(&inst->lock);
        wait_queue_commit_timeout(&inst->wq, &waiter, 0, false);
    }

    /* We have at least one event */
    while (inst->events_head != NULL) {
        inotify_event_node_t *ev = inst->events_head;
        size_t event_size = sizeof(struct inotify_event) + ev->len;

        if (size - bytes_copied < event_size) {
            if (bytes_copied > 0)
                break;
            spinlock_release(&inst->lock);
            return -22; /* -EINVAL: buffer too small for first event */
        }

        struct inotify_event header;
        header.wd = ev->wd;
        header.mask = ev->mask;
        header.cookie = ev->cookie;
        header.len = ev->len;

        uintptr_t dest_user = (uintptr_t)buffer + bytes_copied;
        if (!copy_to_user(dest_user, &header, sizeof(header)) ||
            (ev->len && !copy_to_user(dest_user + sizeof(header), ev->name, ev->len))) {
            spinlock_release(&inst->lock);
            return bytes_copied ? (ssize_t)bytes_copied : -14;
        }

        bytes_copied += event_size;

        /* Dequeue */
        inst->events_head = ev->next;
        if (!inst->events_head)
            inst->events_tail = NULL;
        inst->event_count--;

        if (ev != &inst->overflow) kfree(ev);
    }

    spinlock_release(&inst->lock);
    return (ssize_t)bytes_copied;
}

static int inotify_vfs_close(vfs_node_t *node) {
    if (!node)
        return 0;
    inotify_instance_t *inst = (inotify_instance_t *)node->device_data;
    if (inst) {
        /* Remove from global instance list */
        spinlock_acquire(&g_inotify_global_lock);
        inotify_instance_t **cur = &g_inotify_head;
        while (*cur) {
            if (*cur == inst) {
                *cur = inst->global_next;
                break;
            }
            cur = &(*cur)->global_next;
        }
        spinlock_release(&g_inotify_global_lock);

        spinlock_acquire(&inst->lock);
        /* Free all watches */
        inotify_watch_t *w = inst->watches;
        while (w) {
            inotify_watch_t *next = w->next;
            kfree(w);
            w = next;
        }
        inst->watches = NULL;

        /* Free all queued events */
        inotify_event_node_t *ev = inst->events_head;
        while (ev) {
            inotify_event_node_t *next = ev->next;
            if (ev != &inst->overflow) kfree(ev);
            ev = next;
        }
        inst->events_head = NULL;
        inst->events_tail = NULL;
        inst->event_count = 0;
        spinlock_release(&inst->lock);

        wait_queue_wake_all(&inst->wq);
        vfs_poll_wake(node);
        kfree(inst);
        node->device_data = NULL;
    }
    kfree(node);
    return 0;
}

static short inotify_poll(file_descriptor_t *file, short events) {
    inotify_instance_t *inst = file->node->device_data;
    spinlock_acquire(&inst->lock);
    short ready = inst->events_head ? events & (POLLIN | POLLRDNORM) : 0;
    spinlock_release(&inst->lock);
    return ready;
}

static void inotify_detach(file_descriptor_t *file) {
    /* A sleeping read holds its own reference, so close alone is too late.
     * Serialize with the slot check and wait_queue_prepare above. */
    inotify_instance_t *inst = file->node->device_data;
    spinlock_acquire(&inst->lock);
    wait_queue_wake_all(&inst->wq);
    spinlock_release(&inst->lock);
    vfs_poll_wake(file->node);
}

static vfs_ops_t g_inotify_ops = {
    .file_read = inotify_vfs_read, .close = inotify_vfs_close, .poll = inotify_poll,
    .file_detach = inotify_detach,
};

int64_t sys_inotify_init1(int flags) {
    if (flags & ~(IN_CLOEXEC | IN_NONBLOCK))
        return -22; /* -EINVAL */

    process_t *proc = sched_get_current_process();
    if (!proc)
        return -1;

    int fd = -1;
    for (int i = 3; i < MAX_FD; i++) {
        if (!proc->fds[i]) {
            fd = i;
            break;
        }
    }
    if (fd == -1)
        return -24; /* -EMFILE */

    inotify_instance_t *inst = (inotify_instance_t *)kzalloc(sizeof(inotify_instance_t));
    if (!inst)
        return -12; /* -ENOMEM */

    inst->lock = SPINLOCK_INIT;
    inst->watches = NULL;
    inst->next_wd = 1;
    inst->events_head = NULL;
    inst->events_tail = NULL;
    inst->event_count = 0;
    inst->flags = (uint32_t)flags;
    wait_queue_init(&inst->wq);

    vfs_node_t *node = (vfs_node_t *)kzalloc(sizeof(vfs_node_t));
    if (!node) {
        kfree(inst);
        return -12; /* -ENOMEM */
    }

    ksnprintf(node->name, sizeof(node->name), "inotify:[%d]", fd);
    node->flags = VFS_TYPE_CHARDEVICE;
    node->ops = &g_inotify_ops;
    node->device_data = inst;
    inst->node = node;

    file_descriptor_t *fdesc = (file_descriptor_t *)kzalloc(sizeof(file_descriptor_t));
    if (!fdesc) {
        kfree(node);
        kfree(inst);
        return -12; /* -ENOMEM */
    }

    fdesc->node = node;
    /* Linux creates inotify descriptors O_RDWR (see timerfd note). */
    fdesc->flags = O_RDWR;
    if (flags & IN_NONBLOCK)
        fdesc->flags |= 0x0800; /* O_NONBLOCK */
    fdesc->refcount = 1;

    /* Register globally */
    spinlock_acquire(&g_inotify_global_lock);
    inst->global_next = g_inotify_head;
    g_inotify_head = inst;
    spinlock_release(&g_inotify_global_lock);
    if (!fd_install_at(proc, fd, fdesc, flags & IN_CLOEXEC)) {
        fd_release(fdesc);
        return -24;
    }
    return fd;
}

int64_t sys_inotify_init(void) {
    return sys_inotify_init1(0);
}

static int add_watch(file_descriptor_t *fdesc, const char *pathname, uint32_t mask) {
    if (!fdesc->node || fdesc->node->ops != &g_inotify_ops)
        return -22; /* -EINVAL: Not an inotify fd */

    inotify_instance_t *inst = (inotify_instance_t *)fdesc->node->device_data;
    if (!inst)
        return -22;

    if (!pathname)
        return -14; /* -EFAULT */

    char kpath[256];
    if (copy_string_from_user(kpath, (uintptr_t)pathname, sizeof(kpath)) < 0) return -14;
    if (!*kpath) return -2;

    char resolved[256];
    if (vfs_resolve_path(kpath, resolved, sizeof(resolved))) return -2;

    /* Verify that path exists */
    if ((mask & IN_MASK_CREATE) && (mask & IN_MASK_ADD)) return -22;
    vfs_node_t *target = (mask & IN_DONT_FOLLOW) ? vfs_lookup_nofollow(resolved) : vfs_lookup(resolved);
    if (!target)
        return -2; /* -ENOENT */

    if ((mask & IN_ONLYDIR) && target->flags != VFS_TYPE_DIRECTORY)
        return -20; /* -ENOTDIR */
    if (vfs_check_permission(target, VFS_READ)) return -13;
    inotify_key_t key = key_of(target);
    if (!key.mount) return -12;

    spinlock_acquire(&inst->lock);

    if (vfs_managed_node(target) && !target->nlink) {
        spinlock_release(&inst->lock);
        return -2;
    }
    inotify_watch_t *w = inst->watches;
    while (w) {
        if (same(w->key, key)) {
            if (mask & IN_MASK_CREATE) {
                spinlock_release(&inst->lock);
                return -17;
            }
            if (mask & IN_MASK_ADD)
                w->mask |= mask;
            else
                w->mask = mask;
            int wd = w->wd;
            spinlock_release(&inst->lock);
            return wd;
        }
        w = w->next;
    }

    inotify_watch_t *new_watch = (inotify_watch_t *)kzalloc(sizeof(inotify_watch_t));
    if (!new_watch) {
        spinlock_release(&inst->lock);
        return -12; /* -ENOMEM */
    }

    new_watch->wd = inst->next_wd++;
    new_watch->key = key;
    new_watch->mask = mask;
    new_watch->next = inst->watches;
    inst->watches = new_watch;

    int assigned_wd = new_watch->wd;
    spinlock_release(&inst->lock);
    return assigned_wd;
}

int64_t sys_inotify_add_watch(int fd, const char *pathname, uint32_t mask) {
    file_descriptor_t *file = fd_get(sched_get_current_process(), fd);
    if (!file) return -9;
    int rc = add_watch(file, pathname, mask);
    fd_release(file);
    return rc;
}

/* Caller holds inst->lock. Drop the remainder of an overflow burst until
 * the reader consumes the marker, so the embedded node is linked once. */
static void enqueue(inotify_instance_t *inst, int wd, uint32_t mask, uint32_t cookie, const char *name) {
    if (inst->events_tail == &inst->overflow) return;
    inotify_event_node_t *tail = inst->events_tail;
    if (mask == IN_MODIFY && tail && tail->wd == wd && tail->mask == mask &&
        !strcmp(tail->name, name ? name : "")) return;
    size_t len = name && *name ? strlen(name) + 1 : 0;
    inotify_event_node_t *ev = NULL;
    if (inst->event_count < INOTIFY_MAX_EVENTS && len <= sizeof(ev->name))
        ev = kzalloc(sizeof(*ev));
    if (!ev) {
        ev = &inst->overflow;
        ev->wd = -1;
        ev->mask = IN_Q_OVERFLOW;
    } else {
        ev->wd = wd;
        ev->mask = mask;
        ev->cookie = cookie;
        ev->len = (len + 3) & ~3U;
        if (len) memcpy(ev->name, name, len);
    }
    if (inst->events_tail) inst->events_tail->next = ev;
    else inst->events_head = ev;
    inst->events_tail = ev;
    inst->event_count++;
}

static void wake_readers(inotify_instance_t *inst) {
    wait_queue_wake_all(&inst->wq);
    vfs_poll_notify(inst->node, POLLIN | POLLRDNORM);
}

static int remove_watch(file_descriptor_t *fdesc, int wd) {
    if (!fdesc->node || fdesc->node->ops != &g_inotify_ops)
        return -22; /* -EINVAL: Not an inotify fd */

    inotify_instance_t *inst = (inotify_instance_t *)fdesc->node->device_data;
    if (!inst)
        return -22;

    spinlock_acquire(&inst->lock);
    inotify_watch_t *prev = NULL;
    inotify_watch_t *cur = inst->watches;
    while (cur) {
        if (cur->wd == wd) {
            if (prev)
                prev->next = cur->next;
            else
                inst->watches = cur->next;
            enqueue(inst, wd, IN_IGNORED, 0, NULL);
            kfree(cur);
            spinlock_release(&inst->lock);
            wake_readers(inst);
            return 0;
        }
        prev = cur;
        cur = cur->next;
    }
    spinlock_release(&inst->lock);
    return -22; /* -EINVAL: wd not found */
}

int64_t sys_inotify_rm_watch(int fd, int wd) {
    file_descriptor_t *file = fd_get(sched_get_current_process(), fd);
    if (!file) return -9;
    int rc = remove_watch(file, wd);
    fd_release(file);
    return rc;
}

typedef struct notification {
    inotify_key_t key;
    const char *name;
    uint32_t mask, cookie;
} notification_t;

/* Caller holds the global lock. Keep a rename pair together even when a
 * reader drains the queue concurrently or a one-shot watch expires. */
static void dispatch(const notification_t *events, size_t count) {
    for (inotify_instance_t *inst = g_inotify_head; inst; inst = inst->global_next) {
        spinlock_acquire(&inst->lock);
        size_t before = inst->event_count;
        for (size_t i = 0; i < count; ++i) {
            const notification_t *e = &events[i];
            if (!e->key.mount) continue;
            bool unmount = e->mask & IN_UNMOUNT;
            inotify_watch_t **link = &inst->watches;
            while (*link) {
                inotify_watch_t *w = *link;
                if (unmount ? w->key.mount != e->key.mount : !same(w->key, e->key)) {
                    link = &w->next;
                    continue;
                }
                bool deliver = unmount || (w->mask & e->mask & ~IN_ISDIR);
                if (deliver) enqueue(inst, w->wd, e->mask, e->cookie, e->name);
                if (unmount || (e->mask & IN_DELETE_SELF) || (deliver && (w->mask & IN_ONESHOT))) {
                    *link = w->next;
                    enqueue(inst, w->wd, IN_IGNORED, 0, NULL);
                    kfree(w);
                } else link = &w->next;
                if (!unmount) break;
            }
        }
        bool queued = inst->event_count != before;
        spinlock_release(&inst->lock);
        if (queued) wake_readers(inst);
    }
}

void inotify_emit(vfs_node_t *node, const char *name, uint32_t mask) {
    notification_t event = {key_of(node), name, mask, 0};
    spinlock_acquire(&g_inotify_global_lock);
    dispatch(&event, 1);
    spinlock_release(&g_inotify_global_lock);
}

void inotify_unmount(struct vfs_mount *mount) {
    notification_t event = {.key.mount = mount, .mask = IN_UNMOUNT};
    spinlock_acquire(&g_inotify_global_lock);
    dispatch(&event, 1);
    spinlock_release(&g_inotify_global_lock);
}

static void change(inotify_key_t object, inotify_key_t parent, const char *name, uint32_t mask) {
    notification_t events[] = {{object, NULL, mask, 0}, {parent, name, mask, 0}};
    dispatch(events, 2);
}

void inotify_change(vfs_node_t *node, const vfs_entry_t *entry, uint32_t mask) {
    inotify_key_t object = key_of(node), parent = key_of(entry->parent);
    if (node->flags == VFS_TYPE_DIRECTORY) mask |= IN_ISDIR;
    spinlock_acquire(&g_inotify_global_lock);
    change(object, parent, entry->name, mask);
    spinlock_release(&g_inotify_global_lock);
}

int inotify_bind(file_descriptor_t *file, const vfs_entry_t *entry) {
    inotify_binding_t *b = kzalloc(sizeof(*b));
    if (!b) return -12;
    b->object = key_of(file->node);
    b->parent = key_of(entry->parent);
    if (!b->object.mount || (entry->parent && !b->parent.mount)) {
        kfree(b);
        return -12;
    }
    strcpy(b->name, entry->name);
    spinlock_acquire(&g_inotify_global_lock);
    if (vfs_managed_node(file->node) && !file->node->nlink) b->parent.mount = NULL;
    b->next = bindings;
    b->prev = &bindings;
    if (bindings) bindings->prev = &b->next;
    bindings = file->notify = b;
    spinlock_release(&g_inotify_global_lock);
    return 0;
}

void inotify_file_event(file_descriptor_t *file, uint32_t mask) {
    if (!file->open_path) return;
    inotify_binding_t *b = file->notify;
    if (!b) return;
    if (file->node->flags == VFS_TYPE_DIRECTORY) mask |= IN_ISDIR;
    spinlock_acquire(&g_inotify_global_lock);
    change(b->object, b->parent, b->name, mask);
    spinlock_release(&g_inotify_global_lock);
}

void inotify_unbind(file_descriptor_t *file, uint32_t mask) {
    if (!file->open_path) return;
    inotify_binding_t *b = file->notify;
    if (!b) return;
    spinlock_acquire(&g_inotify_global_lock);
    if (mask) change(b->object, b->parent, b->name, mask);
    *b->prev = b->next;
    if (b->next) b->next->prev = b->prev;
    file->notify = NULL;
    spinlock_release(&g_inotify_global_lock);
    kfree(b);
}

/* Match the actual link, not just the inode: other hard links stay put. */
static void retarget(inotify_key_t object, inotify_key_t parent, const char *name,
                     inotify_key_t new_parent, const char *new_name) {
    for (inotify_binding_t *b = bindings; b; b = b->next) {
        if (!same(b->object, object) || !same(b->parent, parent) || strcmp(b->name, name)) continue;
        b->parent = new_parent;
        if (new_name) strcpy(b->name, new_name);
    }
}

/* Some filesystems release the victim inside rename/unlink. Capture the
 * identity and link count before calling into the filesystem. */
inotify_victim_t inotify_snapshot(vfs_node_t *node) {
    if (!node) return (inotify_victim_t){0};
    uint32_t mask = node->flags == VFS_TYPE_DIRECTORY ? IN_DELETE_SELF | IN_ISDIR :
                    node->nlink > 1 ? IN_ATTRIB : IN_DELETE_SELF;
    return (inotify_victim_t){key_of(node), mask};
}

void inotify_remove(vfs_node_t *parent, const char *name, inotify_victim_t victim, uint32_t type) {
    notification_t events[] = {{key_of(parent), name, IN_DELETE | type, 0}, {victim.key, NULL, victim.mask, 0}};
    spinlock_acquire(&g_inotify_global_lock);
    retarget(events[1].key, events[0].key, name, (inotify_key_t){0}, NULL);
    dispatch(events, 2);
    spinlock_release(&g_inotify_global_lock);
}

void inotify_move(vfs_node_t *from, const char *old_name, vfs_node_t *source,
                  vfs_node_t *to, const char *new_name, inotify_victim_t dest) {
    static uint32_t cookie;
    uint32_t type = source && source->flags == VFS_TYPE_DIRECTORY ? IN_ISDIR : 0;
    notification_t events[] = {
        {key_of(from), old_name, IN_MOVED_FROM | type, 0},
        {key_of(to), new_name, IN_MOVED_TO | type, 0},
        {dest.key, NULL, dest.mask, 0},
        {key_of(source), NULL, IN_MOVE_SELF | type, 0},
    };
    spinlock_acquire(&g_inotify_global_lock);
    if (!++cookie) ++cookie;
    events[0].cookie = events[1].cookie = cookie;
    if (dest.key.mount) retarget(dest.key, events[1].key, new_name, (inotify_key_t){0}, NULL);
    retarget(events[3].key, events[0].key, old_name, events[1].key, new_name);
    dispatch(events, 4);
    spinlock_release(&g_inotify_global_lock);
}
