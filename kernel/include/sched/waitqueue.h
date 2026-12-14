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

#define POLL_WAIT_SET_MAX 16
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
void wait_queue_wait(wait_queue_t *wq);
bool wait_queue_wait_timeout(wait_queue_t *wq, uint64_t timeout_ms);
void wait_queue_wake_one(wait_queue_t *wq);
void wait_queue_wake_all(wait_queue_t *wq);

void vfs_poll_wq_init(void);
void vfs_poll_wake(const void *node);
void vfs_poll_prepare_nodes(const void *const *nodes, size_t count, poll_wait_set_t *set);
bool vfs_poll_finish(poll_wait_set_t *set, uint64_t timeout_ms, bool has_timeout, bool wait_if_not_ready);

#endif /* SZPONTOS_SCHED_WAITQUEUE_H */
