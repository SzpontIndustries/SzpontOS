/*
 * SzpontOS - Time-bounded early polling and IRQ-driven runtime waiting
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/virtqueue_wait.h>
#include <drivers/rtc.h>
#include <sched/sched.h>
#include <arch/x86_64/io.h>

static int used_ready(virtqueue_t *q, uint16_t needed) {
    uint64_t flags;
    spinlock_acquire_irqsave(&q->lock, &flags);
    uint16_t count = (uint16_t)(__atomic_load_n(&q->used->idx, __ATOMIC_ACQUIRE) - q->last_used_idx);
    if (count > q->num_pending) q->broken = true;
    int ready = q->broken ? -5 : needed > q->num_pending ? -22 : count >= needed;
    spinlock_release_irqrestore(&q->lock, flags);
    return ready;
}

int virtqueue_wait_used(virtqueue_t *q, uint16_t count, wait_queue_t *irq_queue,
                        uint64_t timeout_ns, bool sleepable, uint64_t *sleeps) {
    if (!q || !q->size || !q->used || !count || count > q->size) return -22;
    if (sleepable && (!sched_is_started() || !sched_get_current_thread() || !interrupts_enabled())) return -22;
    uint64_t start = rtc_get_monotonic_ns();
    for (;;) {
        int ready = used_ready(q, count);
        if (ready) return ready < 0 ? ready : 0;
        uint64_t elapsed = rtc_get_monotonic_ns() - start;
        if (elapsed >= timeout_ns) return -110;
        if (!sleepable) { udelay(5); continue; }
        uint64_t remaining_ns = timeout_ns - elapsed;
        uint64_t remaining_ms = remaining_ns / 1000000ULL + (remaining_ns % 1000000ULL != 0);
        if (!irq_queue) {
            if (sleeps) __atomic_fetch_add(sleeps, 1, __ATOMIC_RELAXED);
            thread_sleep(1);
            continue;
        }
        wait_node_t waiter;
        wait_queue_prepare(irq_queue, &waiter, NULL);
        /* Register before rechecking: an interrupt before the scheduler blocks
         * sets waiter.woken and cannot be lost. Periodic rechecks also tolerate
         * a lost/spurious device interrupt without exceeding the deadline. */
        ready = used_ready(q, count);
        if (ready) {
            wait_queue_cancel(irq_queue, &waiter);
            return ready < 0 ? ready : 0;
        }
        /* Registration/recheck can be preempted. Do not start a fresh wait
         * with a deadline calculated before that delay. */
        elapsed = rtc_get_monotonic_ns() - start;
        if (elapsed >= timeout_ns) {
            wait_queue_cancel(irq_queue, &waiter);
            return -110;
        }
        remaining_ns = timeout_ns - elapsed;
        remaining_ms = remaining_ns / 1000000ULL + (remaining_ns % 1000000ULL != 0);
        if (sleeps) __atomic_fetch_add(sleeps, 1, __ATOMIC_RELAXED);
        wait_queue_commit_timeout(irq_queue, &waiter, MIN(remaining_ms, 50ULL), true);
    }
}
