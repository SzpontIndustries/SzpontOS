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

static vfs_ops_t g_inotify_ops = {
    .file_read = inotify_vfs_read, .close = inotify_vfs_close, .poll = inotify_poll,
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

    proc->fds[fd] = fdesc;
    if (flags & IN_CLOEXEC)
        proc->fd_cloexec[fd] = true;

    /* Register globally */
    spinlock_acquire(&g_inotify_global_lock);
    inst->global_next = g_inotify_head;
    g_inotify_head = inst;
    spinlock_release(&g_inotify_global_lock);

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
    vfs_node_t *target = vfs_lookup(resolved);
    if (!target)
        return -2; /* -ENOENT */

    if ((mask & IN_ONLYDIR) && target->flags != VFS_TYPE_DIRECTORY)
        return -20; /* -ENOTDIR */

    spinlock_acquire(&inst->lock);

    /* Check if watch already exists for this path */
    inotify_watch_t *w = inst->watches;
    while (w) {
        if (strcmp(w->path, resolved) == 0) {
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
    strncpy(new_watch->path, resolved, sizeof(new_watch->path) - 1);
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

void inotify_emit(const char *path, const char *name, uint32_t mask, uint32_t cookie) {
    if (!path)
        return;

    spinlock_acquire(&g_inotify_global_lock);
    inotify_instance_t *inst = g_inotify_head;
    while (inst) {
        spinlock_acquire(&inst->lock);
        size_t before = inst->event_count;
        bool lost = mask & (IN_DELETE_SELF | IN_MOVE_SELF | IN_UNMOUNT);
        size_t len = strlen(path);
        inotify_watch_t **link = &inst->watches;
        while (*link) {
            inotify_watch_t *w = *link;
            bool exact = !strcmp(w->path, path);
            bool descendant = lost && (mask & IN_ISDIR) && !strncmp(w->path, path, len) && w->path[len] == '/';
            bool deliver = (exact && (w->mask & mask & ~IN_ISDIR)) ||
                           ((exact || descendant) && (mask & IN_UNMOUNT));
            if (deliver) enqueue(inst, w->wd, mask, cookie, name);
            /* Path-based watches cannot follow a renamed ancestor. */
            if ((lost && (exact || descendant)) || (deliver && (w->mask & IN_ONESHOT))) {
                *link = w->next;
                enqueue(inst, w->wd, IN_IGNORED, 0, NULL);
                kfree(w);
            } else {
                link = &w->next;
            }
        }
        bool queued = inst->event_count != before;
        spinlock_release(&inst->lock);
        if (queued) wake_readers(inst);
        inst = inst->global_next;
    }
    spinlock_release(&g_inotify_global_lock);
}
