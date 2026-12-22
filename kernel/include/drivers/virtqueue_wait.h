/*
 * SzpontOS - Sleepable split-queue completion wait
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#ifndef SZPONTOS_DRIVERS_VIRTQUEUE_WAIT_H
#define SZPONTOS_DRIVERS_VIRTQUEUE_WAIT_H
#include <drivers/virtqueue.h>
#include <sched/waitqueue.h>

/* One completion consumer, caller-owned/pinned requests and queue. Wait for
 * count used entries without consuming them. sleepable requires a scheduler
 * thread with IRQs enabled and NO held spinlocks. irq_queue may be NULL for
 * timed polling (1ms sleeps). IRQ handler acknowledges hardware then wakes it.
 * Early boot uses a bounded monotonic-clock poll. Return 0, -ETIMEDOUT, -EIO
 * or -EINVAL. Neither timeout nor a corrupt queue authorizes freeing DMA.
 * Runtime waits with IRQs disabled return -EINVAL rather than sleeping.
 * sleeps, when non-NULL, is an atomic diagnostic counter of committed waits. */
int virtqueue_wait_used(virtqueue_t *q, uint16_t count, wait_queue_t *irq_queue,
                        uint64_t timeout_ns, bool sleepable, uint64_t *sleeps);
#endif
