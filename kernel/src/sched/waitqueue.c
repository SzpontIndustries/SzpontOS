/*
 * SzpontOS - Wait Queue & Event Synchronization Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <sched/waitqueue.h>
#include <sched/sched.h>
#include <kernel/spinlock.h>

#define POLL_WQ_BUCKETS 64
static wait_queue_t g_poll_wq[POLL_WQ_BUCKETS];
static volatile bool g_poll_wq_inited = false;
static spinlock_t g_poll_source_lock = SPINLOCK_INIT;
static poll_watch_t *g_poll_watches;

void wait_queue_init(wait_queue_t *wq) {
    if (!wq)
        return;
    spinlock_init(&wq->lock);
    list_init(&wq->waiters);
}

void wait_queue_prepare(wait_queue_t *wq, wait_node_t *node, volatile bool *ext_woken) {
    thread_t *curr = sched_get_current_thread();
    if (!curr || !wq || !node)
        return;

    node->thread = curr;
    __atomic_store_n(&node->woken, false, __ATOMIC_RELEASE);
    node->ext_woken = ext_woken;
    list_init(&node->node);

    uint64_t flags;
    spinlock_acquire_irqsave(&wq->lock, &flags);
    list_add_tail(&wq->waiters, &node->node);
    spinlock_release_irqrestore(&wq->lock, flags);
}

void wait_queue_cancel(wait_queue_t *wq, wait_node_t *node) {
    if (!wq || !node)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&wq->lock, &flags);
    if (node->node.next != NULL && node->node.prev != NULL &&
        node->node.next != &node->node) {
        list_remove(&node->node);
    }
    spinlock_release_irqrestore(&wq->lock, flags);
}

bool wait_queue_commit_timeout(wait_queue_t *wq, wait_node_t *node, uint64_t timeout_ms, bool has_timeout) {
    if (!wq || !node)
        return false;
    bool woken = sched_block_on_waitq_timeout(&node->woken, timeout_ms, has_timeout);
    wait_queue_cancel(wq, node);
    return woken;
}

void wait_queue_wait(wait_queue_t *wq) {
    thread_t *curr = sched_get_current_thread();
    if (!curr || !wq)
        return;

    wait_node_t node;
    wait_queue_prepare(wq, &node, NULL);
    wait_queue_commit_timeout(wq, &node, 0, false);
}

bool wait_queue_wait_timeout(wait_queue_t *wq, uint64_t timeout_ms) {
    thread_t *curr = sched_get_current_thread();
    if (!curr || !wq)
        return false;

    wait_node_t node;
    wait_queue_prepare(wq, &node, NULL);
    return wait_queue_commit_timeout(wq, &node, timeout_ms, true);
}

void wait_queue_wake_one(wait_queue_t *wq) {
    if (!wq)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&wq->lock, &flags);
    if (!list_is_empty(&wq->waiters)) {
        list_node_t *first = wq->waiters.next;
        wait_node_t *node = container_of(first, wait_node_t, node);
        list_remove(first);
        __atomic_store_n(&node->woken, true, __ATOMIC_RELEASE);
        if (node->ext_woken)
            __atomic_store_n(node->ext_woken, true, __ATOMIC_RELEASE);
        sched_unblock_thread(node->thread);
    }
    spinlock_release_irqrestore(&wq->lock, flags);
}

void wait_queue_wake_all(wait_queue_t *wq) {
    if (!wq)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&wq->lock, &flags);
    list_node_t *pos, *n;
    list_for_each_safe(pos, n, &wq->waiters) {
        wait_node_t *node = container_of(pos, wait_node_t, node);
        list_remove(pos);
        __atomic_store_n(&node->woken, true, __ATOMIC_RELEASE);
        if (node->ext_woken)
            __atomic_store_n(node->ext_woken, true, __ATOMIC_RELEASE);
        sched_unblock_thread(node->thread);
    }
    spinlock_release_irqrestore(&wq->lock, flags);
}

void vfs_poll_wq_init(void) {
    if (__atomic_load_n(&g_poll_wq_inited, __ATOMIC_ACQUIRE))
        return;
    for (size_t i = 0; i < POLL_WQ_BUCKETS; i++)
        wait_queue_init(&g_poll_wq[i]);
    __atomic_store_n(&g_poll_wq_inited, true, __ATOMIC_RELEASE);
}

static inline wait_queue_t *poll_bucket_for(const void *node) {
    size_t idx = (((uintptr_t)node >> 6) ^ ((uintptr_t)node >> 13)) & (POLL_WQ_BUCKETS - 1);
    return &g_poll_wq[idx];
}

uint64_t vfs_poll_lock(void) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_poll_source_lock, &flags);
    return flags;
}

void vfs_poll_unlock(uint64_t flags) {
    spinlock_release_irqrestore(&g_poll_source_lock, flags);
}

void vfs_poll_watch_add_locked(poll_watch_t *watch) {
    watch->next = g_poll_watches;
    g_poll_watches = watch;
}

void vfs_poll_watch_del_locked(poll_watch_t *watch) {
    poll_watch_t **link = &g_poll_watches;
    while (*link && *link != watch) link = &(*link)->next;
    if (*link) *link = watch->next;
    watch->next = NULL;
}

void vfs_poll_notify_locked(const void *node, uint32_t events) {
    if (!node || !__atomic_load_n(&g_poll_wq_inited, __ATOMIC_ACQUIRE))
        return;
    bool exclusive_woken = false;
    for (poll_watch_t *w = g_poll_watches; w; w = w->next) {
        uint32_t matched = events & w->events;
        if (w->source == node && matched && (!w->exclusive || !exclusive_woken)) {
            bool accepted = w->notify(w, matched);
            if (w->exclusive && accepted) exclusive_woken = true;
        }
    }
    wait_queue_wake_all(poll_bucket_for(node));
}

void vfs_poll_notify(const void *node, uint32_t events) {
    uint64_t flags = vfs_poll_lock();
    vfs_poll_notify_locked(node, events);
    vfs_poll_unlock(flags);
}

void vfs_poll_wake(const void *node) {
    vfs_poll_notify(node, 0xffffU);
}

void vfs_poll_prepare_nodes(const void *const *nodes, size_t count, poll_wait_set_t *set) {
    if (!set)
        return;
    if (!__atomic_load_n(&g_poll_wq_inited, __ATOMIC_ACQUIRE))
        vfs_poll_wq_init();

    set->count = 0;
    set->overflow = false;
    __atomic_store_n(&set->woken, false, __ATOMIC_RELEASE);

    if (!nodes || count == 0)
        return;

    for (size_t i = 0; i < count; i++) {
        if (!nodes[i])
            continue;
        wait_queue_t *wq = poll_bucket_for(nodes[i]);
        bool dup = false;
        for (size_t k = 0; k < set->count; k++) {
            if (set->queues[k] == wq) {
                dup = true;
                break;
            }
        }
        if (dup)
            continue;
        if (set->count < POLL_WAIT_SET_MAX) {
            set->queues[set->count] = wq;
            wait_queue_prepare(wq, &set->nodes[set->count], &set->woken);
            set->count++;
        } else {
            set->overflow = true;
            break;
        }
    }
}

bool vfs_poll_finish(poll_wait_set_t *set, uint64_t timeout_ms, bool has_timeout, bool wait_if_not_ready) {
    if (!set)
        return false;
    bool woken = false;
    if (wait_if_not_ready) {
        if (set->overflow && (!has_timeout || timeout_ms > 2)) {
            timeout_ms = 2;
            has_timeout = true;
        }
        woken = sched_block_on_waitq_timeout(&set->woken, timeout_ms, has_timeout);
    }
    for (size_t i = 0; i < set->count; i++) {
        wait_queue_cancel(set->queues[i], &set->nodes[i]);
    }
    return woken;
}
