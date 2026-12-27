/*
 * SzpontOS - Wait Queue & Event Synchronization Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 *
 * Provides event-driven thread blocking and wakeups without CPU polling.
 * Inspired by Vinix OS event system and Linux wait queues.
 */

#ifndef SZPONTOS_SCHED_WAITQUEUE_H
#define SZPONTOS_SCHED_WAITQUEUE_H

#include <kernel/types.h>
#include <kernel/list.h>
#include <kernel/spinlock.h>
#include <sched/thread.h>

typedef struct wait_queue {
    spinlock_t lock;
    list_node_t waiters;
} wait_queue_t;

typedef struct wait_node {
    thread_t *thread;
    list_node_t node;
    volatile bool woken;
    volatile bool *ext_woken;
} wait_node_t;

/* Enough slots to register every shared wait bucket without a 16-node limit. */
#define POLL_WAIT_SET_MAX 64
typedef struct poll_wait_set {
    wait_queue_t *queues[POLL_WAIT_SET_MAX];
    wait_node_t nodes[POLL_WAIT_SET_MAX];
    size_t count;
    bool overflow;
    volatile bool woken;
} poll_wait_set_t;

void wait_queue_init(wait_queue_t *wq);
void wait_queue_prepare(wait_queue_t *wq, wait_node_t *node, volatile bool *ext_woken);
void wait_queue_cancel(wait_queue_t *wq, wait_node_t *node);
bool wait_queue_commit_timeout(wait_queue_t *wq, wait_node_t *node, uint64_t timeout_ms, bool has_timeout);
/* Internal resource acquisition only. Recheck ownership after waking. */
void wait_queue_commit_uninterruptible(wait_queue_t *wq, wait_node_t *node);
void wait_queue_wait(wait_queue_t *wq);
bool wait_queue_wait_timeout(wait_queue_t *wq, uint64_t timeout_ms);
void wait_queue_wake_one(wait_queue_t *wq);
void wait_queue_wake_all(wait_queue_t *wq);

void vfs_poll_wq_init(void);
/* Persistent, exact-source readiness observers. The shared IRQ-safe lock
 * serializes observer lifetime with callbacks. Callbacks may queue work and
 * wake waiters, but must never poll devices, sleep, or change the watch list. */
typedef struct poll_watch {
    const void *source;
    uint32_t events;
    bool exclusive;
    bool (*notify)(struct poll_watch *watch, uint32_t events);
    struct poll_watch *next;
} poll_watch_t;
uint64_t vfs_poll_lock(void);
void vfs_poll_unlock(uint64_t flags);
void vfs_poll_watch_add_locked(poll_watch_t *watch);
void vfs_poll_watch_del_locked(poll_watch_t *watch);
void vfs_poll_notify_locked(const void *node, uint32_t events);
void vfs_poll_notify(const void *node, uint32_t events);
void vfs_poll_wake(const void *node);
void vfs_poll_prepare_nodes(const void *const *nodes, size_t count, poll_wait_set_t *set);
bool vfs_poll_finish(poll_wait_set_t *set, uint64_t timeout_ms, bool has_timeout, bool wait_if_not_ready);

#endif /* SZPONTOS_SCHED_WAITQUEUE_H */
