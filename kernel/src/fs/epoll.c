/*
 * SzpontOS - epoll interest sets and persistent ready queues
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <fs/epoll.h>
#include <mm/heap.h>
#include <mm/usercopy.h>
#include <sched/sched.h>
#include <arch/x86_64/pit.h>
#include <drivers/keyboard.h>
#include <drivers/usb.h>
#include <net/net.h>
#include <net/socket.h>
#include <kernel/string.h>
#include <kernel/kprint.h>

/* The shared readiness lock protects watches, entries and ready lists. Device
 * polling, allocation, usercopy and dropping file references happen OUTSIDE it.
 * No descriptor table number is used to resolve an existing registration. */
static epoll_instance_t *g_epoll_instances;
static vfs_ops_t g_epoll_ops;
#define EPOLL_IO_BITS 0x2fffU
#define EPOLL_ALWAYS (EPOLLERR | EPOLLHUP)

static void entry_put(epoll_entry_t *entry) {
    if (__atomic_sub_fetch(&entry->refs, 1, __ATOMIC_ACQ_REL) == 0) kfree(entry);
}

static void ready_remove(epoll_entry_t *entry) {
    if (!entry->queued) return;
    list_remove(&entry->ready);
    entry->queued = false;
    --entry->instance->ready_count;
}

static void ready_add(epoll_entry_t *entry, uint32_t mask) {
    if (entry->dead || entry->disabled || !mask) return;
    entry->pending |= mask;
    if (entry->queued || entry->in_flight) return;
    epoll_instance_t *inst = entry->instance;
    bool was_empty = !inst->ready_count;
    list_add_tail(&inst->ready, &entry->ready);
    entry->queued = true;
    ++inst->ready_count;
    wait_queue_wake_all(&inst->wq);
    if (was_empty) vfs_poll_notify_locked(inst->node, POLLIN | POLLRDNORM);
}

static bool source_ready(poll_watch_t *watch, uint32_t events) {
    epoll_entry_t *entry = container_of(watch, epoll_entry_t, watch);
    if (entry->dead || entry->disabled) return false;
    ++entry->sequence;
    ready_add(entry, events);
    return true;
}

static epoll_entry_t *entry_detach(epoll_instance_t *inst, epoll_entry_t **link) {
    epoll_entry_t *entry = *link;
    *link = entry->next;
    entry->dead = true;
    ready_remove(entry);
    vfs_poll_watch_del_locked(&entry->watch);
    --inst->num_entries;
    return entry;
}

/* A weak registration never keeps a pipe writer/socket alive. Final release
 * removes it from every epoll, including inherited or SCM_RIGHTS descriptions.
 * Polling callers can pin a nonzero refcount under this same lock; zero is
 * never resurrected while final release waits to acquire it. */
void epoll_file_release(file_descriptor_t *file) {
    epoll_entry_t *retired = NULL;
    uint64_t flags = vfs_poll_lock();
    for (epoll_instance_t *inst = g_epoll_instances; inst; inst = inst->next) {
        epoll_entry_t **link = &inst->entries;
        while (*link) {
            if ((*link)->file == file) {
                epoll_entry_t *entry = entry_detach(inst, link);
                entry->next = retired;
                retired = entry;
            }
            else link = &(*link)->next;
        }
    }
    vfs_poll_unlock(flags);
    while (retired) {
        epoll_entry_t *next = retired->next;
        entry_put(retired);
        retired = next;
    }
}

static int epoll_vfs_close(vfs_node_t *node) {
    epoll_instance_t *inst = node->device_data;
    epoll_entry_t *retired = NULL;
    uint64_t flags = vfs_poll_lock();
    epoll_instance_t **link = &g_epoll_instances;
    while (*link && *link != inst) link = &(*link)->next;
    if (*link) *link = inst->next;
    while (inst->entries) {
        epoll_entry_t *entry = entry_detach(inst, &inst->entries);
        entry->next = retired;
        retired = entry;
    }
    vfs_poll_unlock(flags);
    while (retired) {
        epoll_entry_t *next = retired->next;
        entry_put(retired);
        retired = next;
    }
    kfree(inst);
    kfree(node);
    return 0;
}

/* References in the snapshot pin both registration and open description.
 * Notifications received during polling remain on the ready list, even when
 * the sampled state has since become empty. Delivery revalidates readiness. */
static bool epoll_refresh(epoll_instance_t *inst) {
    struct sample { epoll_entry_t *entry; file_descriptor_t *file; uint32_t events; uint64_t revision, sequence; } items[MAX_FD];
    size_t count = 0;
    bool external = false;
    uint64_t flags = vfs_poll_lock();
    for (epoll_entry_t *e = inst->entries; e; e = e->next) {
        if (e->disabled || !fd_try_retain(e->file)) continue;
        __atomic_add_fetch(&e->refs, 1, __ATOMIC_RELAXED);
        items[count++] = (struct sample){ e, e->file, e->events, e->revision, e->sequence };
        vfs_node_t *node = e->file->node;
        if (!node->ops || !node->ops->poll) external = true;
        if (node->flags == VFS_TYPE_SOCKET && node->device_data &&
            ((socket_t *)node->device_data)->domain != AF_UNIX) external = true;
    }
    vfs_poll_unlock(flags);
    for (size_t i = 0; i < count; ++i) {
        struct sample *s = &items[i];
        uint32_t current = (uint16_t)vfs_poll_node(s->file, s->events & EPOLL_IO_BITS);
        current &= (s->events & EPOLL_IO_BITS) | EPOLL_ALWAYS;
        flags = vfs_poll_lock();
        epoll_entry_t *e = s->entry;
        if (!e->dead && e->revision == s->revision && e->sequence == s->sequence && !e->in_flight) {
            if (!current) {
                ready_remove(e);
                e->pending = 0;
            }
            /* Exact notifications, not mask comparisons, preserve edges
             * occurring between waits. This scan also supports legacy drivers
             * until their readiness callbacks/notifications are migrated. */
            uint32_t newly_ready = current & ~e->last_ready;
            e->last_ready = current;
            if (!(e->events & EPOLLEXCLUSIVE) &&
                (!(e->events & EPOLLET) || !s->file->node->ops || !s->file->node->ops->poll))
                ready_add(e, e->events & EPOLLET ? newly_ready : current);
        }
        vfs_poll_unlock(flags);
        fd_release(s->file);
        entry_put(e);
    }
    return external;
}

bool epoll_has_pollin(vfs_node_t *node) {
    epoll_instance_t *inst = node->device_data;
    epoll_refresh(inst);
    uint64_t flags = vfs_poll_lock();
    bool ready = inst->ready_count != 0;
    vfs_poll_unlock(flags);
    return ready;
}

static short epoll_vfs_poll(file_descriptor_t *file, short events) {
    return (events & (POLLIN | POLLRDNORM)) && epoll_has_pollin(file->node) ?
           events & (POLLIN | POLLRDNORM) : 0;
}

static vfs_ops_t g_epoll_ops = { .close = epoll_vfs_close, .poll = epoll_vfs_poll };

int64_t sys_epoll_create1(int flags) {
    if (flags & ~EPOLL_CLOEXEC) return -22;
    process_t *proc = sched_get_current_process();
    if (!proc) return -1;
    int fd;
    for (fd = 0; fd < MAX_FD && proc->fds[fd]; ++fd) {}
    if (fd == MAX_FD) return -24;
    epoll_instance_t *inst = kzalloc(sizeof(*inst));
    vfs_node_t *node = kzalloc(sizeof(*node));
    file_descriptor_t *file = kzalloc(sizeof(*file));
    if (!inst || !node || !file) {
        kfree(inst); kfree(node); kfree(file);
        return -12;
    }
    list_init(&inst->ready);
    wait_queue_init(&inst->wq);
    inst->node = node;
    node->flags = VFS_TYPE_CHARDEVICE;
    node->ops = &g_epoll_ops;
    node->device_data = inst;
    ksnprintf(node->name, sizeof(node->name), "epoll:[%d]", fd);
    file->node = node;
    file->flags = O_RDWR;
    file->refcount = 1;
    uint64_t irq_flags = vfs_poll_lock();
    inst->next = g_epoll_instances;
    g_epoll_instances = inst;
    vfs_poll_unlock(irq_flags);
    proc->fd_cloexec[fd] = (flags & EPOLL_CLOEXEC) != 0;
    proc->fds[fd] = file;
    return fd;
}

int64_t sys_epoll_ctl(int epfd, int op, int fd, struct epoll_event *event) {
    process_t *proc = sched_get_current_process();
    file_descriptor_t *epfile = fd_get(proc, epfd), *file = fd_get(proc, fd);
    int rc = -9;
    epoll_entry_t *allocated = NULL;
    epoll_entry_t *retired = NULL;
    if (!epfile || !file) goto out;
    rc = -22;
    if (epfile == file || epfile->node->ops != &g_epoll_ops) goto out;
    if (op != EPOLL_CTL_ADD && op != EPOLL_CTL_MOD && op != EPOLL_CTL_DEL) goto out;
    struct epoll_event ev = {0};
    if (op != EPOLL_CTL_DEL && !copy_from_user(&ev, (uintptr_t)event, sizeof(ev))) { rc = -14; goto out; }
    if (op != EPOLL_CTL_DEL && (ev.events & ~(EPOLL_IO_BITS | EPOLLET | EPOLLONESHOT | EPOLLWAKEUP | EPOLLEXCLUSIVE))) goto out;
    if ((ev.events & EPOLLEXCLUSIVE) && (op != EPOLL_CTL_ADD ||
        (ev.events & ~(EPOLLIN | EPOLLOUT | EPOLLET | EPOLLWAKEUP | EPOLLEXCLUSIVE | EPOLL_ALWAYS)))) goto out;
    /* Nested interest sets are rejected rather than risking recursive cycles.
     * Ordinary poll/select of an epoll descriptor uses its readiness callback. */
    if (file->node->ops == &g_epoll_ops) { rc = -40; goto out; }
    if (file->node->flags == VFS_TYPE_FILE || file->node->flags == VFS_TYPE_DIRECTORY) { rc = -1; goto out; }
    if (op == EPOLL_CTL_ADD) {
        allocated = kzalloc(sizeof(*allocated));
        if (!allocated) { rc = -12; goto out; }
    }
    epoll_instance_t *inst = epfile->node->device_data;
    uint64_t revision = 0, sequence = 0;
    uint64_t flags = vfs_poll_lock();
    epoll_entry_t **link = &inst->entries;
    while (*link && ((*link)->fd != fd || (*link)->file != file)) link = &(*link)->next;
    epoll_entry_t *entry = *link;
    rc = 0;
    if (op == EPOLL_CTL_ADD) {
        if (entry) rc = -17;
        else if (inst->num_entries == MAX_FD) rc = -28;
        else {
            entry = allocated;
            allocated = NULL;
            entry->refs = 1;
            entry->fd = fd;
            entry->file = file;
            entry->instance = inst;
            list_init(&entry->ready);
            entry->next = inst->entries;
            inst->entries = entry;
            ++inst->num_entries;
            entry->watch.source = file->node;
            entry->watch.notify = source_ready;
            vfs_poll_watch_add_locked(&entry->watch);
        }
    } else if (!entry) rc = -2;
    else if (op == EPOLL_CTL_MOD && (entry->events & EPOLLEXCLUSIVE)) rc = -22;
    else if (op == EPOLL_CTL_DEL) retired = entry_detach(inst, link);
    if (!rc && op != EPOLL_CTL_DEL) {
        ready_remove(entry);
        entry->events = ev.events;
        entry->data = ev.data;
        entry->disabled = false;
        entry->pending = entry->last_ready = 0;
        ++entry->revision;
        revision = entry->revision;
        sequence = ++entry->sequence;
        entry->watch.events = (ev.events & EPOLL_IO_BITS) | EPOLL_ALWAYS;
        entry->watch.exclusive = (ev.events & EPOLLEXCLUSIVE) != 0;
        /* Register before sampling. A racing notification is retained. */
        __atomic_add_fetch(&entry->refs, 1, __ATOMIC_RELAXED);
    }
    vfs_poll_unlock(flags);
    if (!rc && op != EPOLL_CTL_DEL) {
        uint32_t current = (uint16_t)vfs_poll_node(file, ev.events & EPOLL_IO_BITS);
        current &= (ev.events & EPOLL_IO_BITS) | EPOLL_ALWAYS;
        flags = vfs_poll_lock();
        if (!entry->dead && entry->revision == revision && entry->sequence == sequence) {
            entry->last_ready = current;
            /* MOD can rearm a new generation while an older one is being
             * copied to userspace. Record its sampled readiness even then;
             * ready_add defers queueing until the older delivery completes. */
            ready_add(entry, current);
        }
        vfs_poll_unlock(flags);
        entry_put(entry);
    }
out:
    if (retired) entry_put(retired);
    kfree(allocated);
    if (file) fd_release(file);
    if (epfile) fd_release(epfile);
    return rc;
}

static int epoll_deliver(epoll_instance_t *inst, struct epoll_event *events, int maxevents) {
    int delivered = 0;
    epoll_entry_t *seen[MAX_FD];
    size_t seen_count = 0;
    uint64_t flags = vfs_poll_lock();
    size_t budget = inst->ready_count;
    vfs_poll_unlock(flags);
    while (budget-- && delivered < maxevents) {
        flags = vfs_poll_lock();
        if (list_is_empty(&inst->ready)) { vfs_poll_unlock(flags); break; }
        epoll_entry_t *entry = list_first_entry(&inst->ready, epoll_entry_t, ready);
        bool repeated = false;
        for (size_t i = 0; i < seen_count; ++i) if (seen[i] == entry) repeated = true;
        if (repeated) { vfs_poll_unlock(flags); break; }
        ready_remove(entry);
        entry->in_flight = true;
        ++entry->sequence;
        uint32_t pending = entry->pending;
        entry->pending = 0;
        uint64_t revision = entry->revision;
        uint32_t interest = entry->events;
        epoll_data_t data = entry->data;
        __atomic_add_fetch(&entry->refs, 1, __ATOMIC_RELAXED);
        seen[seen_count++] = entry;
        file_descriptor_t *file = fd_try_retain(entry->file) ? entry->file : NULL;
        vfs_poll_unlock(flags);
        uint32_t current = file ? (uint16_t)vfs_poll_node(file, interest & EPOLL_IO_BITS) : 0;
        current &= (interest & EPOLL_IO_BITS) | EPOLL_ALWAYS;
        flags = vfs_poll_lock();
        bool valid = !entry->dead && !entry->disabled && entry->revision == revision;
        vfs_poll_unlock(flags);
        struct epoll_event ev = { .events = current, .data = data };
        bool copied = !valid || !current || copy_to_user((uintptr_t)events + delivered * sizeof(ev), &ev, sizeof(ev));
        if (valid && current && copied) ++delivered;
        flags = vfs_poll_lock();
        entry->in_flight = false;
        if (!entry->dead && entry->revision == revision) {
            /* Completing an older generation must not invalidate MOD's
             * outstanding readiness sample for the newly armed generation. */
            ++entry->sequence;
            entry->last_ready = current;
            if (!copied) entry->pending |= pending;
            else if (valid && current && (interest & EPOLLONESHOT)) {
                entry->disabled = true;
                entry->pending = 0;
            } else if (!(interest & EPOLLET)) entry->pending |= current;
        }
        ready_add(entry, entry->pending);
        vfs_poll_unlock(flags);
        if (file) fd_release(file);
        if (!copied) {
            if (!delivered) delivered = -14;
            break;
        }
    }
    for (size_t i = 0; i < seen_count; ++i) entry_put(seen[i]);
    return delivered;
}

int64_t sys_epoll_pwait(int epfd, struct epoll_event *events, int maxevents, int timeout,
                       const void *sigmask, size_t sigsetsize) {
    if (maxevents <= 0 || maxevents > 4096) return -22;
    if (!events || (uintptr_t)events > USER_ADDR_MAX ||
        (size_t)maxevents > (USER_ADDR_MAX - (uintptr_t)events) / sizeof(*events)) return -14;
    process_t *proc = sched_get_current_process();
    file_descriptor_t *epfile = fd_get(proc, epfd);
    if (!epfile) return -9;
    int result = -22;
    if (epfile->node->ops != &g_epoll_ops) goto out;
    thread_t *thread = sched_get_current_thread();
    sigset_t mask;
    uint32_t saved_mask = thread->blocked_signals;
    if (sigmask) {
        if (sigsetsize != sizeof(mask)) goto out;
        if (!copy_from_user(&mask, (uintptr_t)sigmask, sizeof(mask))) { result = -14; goto out; }
        thread->blocked_signals = mask & ~((1U << SIGKILL) | (1U << SIGSTOP));
    }
    epoll_instance_t *inst = epfile->node->device_data;
    uint64_t start = pit_get_ticks();
    uint32_t frequency = pit_get_frequency();
    uint64_t duration = timeout > 0 ? ((uint64_t)timeout * frequency + 999) / 1000 : 0;
    netif_poll_all();
    for (;;) {
        wait_node_t waiter;
        wait_queue_prepare(&inst->wq, &waiter, NULL);
        bool external = epoll_refresh(inst);
        result = epoll_deliver(inst, events, maxevents);
        if (result || !timeout) { wait_queue_cancel(&inst->wq, &waiter); break; }
        if ((proc->pending_signals | thread->thread_pending) & ~thread->blocked_signals) {
            wait_queue_cancel(&inst->wq, &waiter);
            result = -4;
            break;
        }
        uint64_t elapsed = pit_get_ticks() - start;
        if (timeout > 0 && elapsed >= duration) { wait_queue_cancel(&inst->wq, &waiter); break; }
        uint64_t ms = timeout > 0 ? ((duration - elapsed) * 1000 + frequency - 1) / frequency : 0;
        if (external) {
            netif_poll_all();
            usb_poll();
            keyboard_poll_hardware();
            if (!ms || ms > 2) ms = 2;
        }
        wait_queue_commit_timeout(&inst->wq, &waiter, ms, timeout > 0 || external);
    }
    thread->blocked_signals = saved_mask;
out:
    fd_release(epfile);
    return result;
}

int64_t sys_epoll_wait(int epfd, struct epoll_event *events, int maxevents, int timeout) {
    return sys_epoll_pwait(epfd, events, maxevents, timeout, NULL, 0);
}
