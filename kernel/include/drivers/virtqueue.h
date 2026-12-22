/*
 * SzpontOS - VirtIO split virtqueues (optional INDIRECT_DESC, no EVENT_IDX)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#ifndef SZPONTOS_DRIVERS_VIRTQUEUE_H
#define SZPONTOS_DRIVERS_VIRTQUEUE_H

#include <kernel/types.h>
#include <kernel/spinlock.h>

#define VRING_DESC_F_NEXT 1
#define VRING_DESC_F_WRITE 2
#define VRING_DESC_F_INDIRECT 4
#define VRING_AVAIL_F_NO_INTERRUPT 1
#define VIRTIO_F_INDIRECT_DESC (1ULL << 28)

typedef struct {
    uint64_t addr;
    uint32_t len;
    uint16_t flags, next;
} vring_desc_t;

typedef struct {
    uint16_t flags, idx;
    uint16_t ring[];
} vring_avail_t;

typedef struct {
    uint32_t id, len;
} vring_used_elem_t;

typedef struct {
    uint16_t flags, idx;
    vring_used_elem_t ring[];
} vring_used_t;

/* Scatter-gather entries describe physical DMA ranges, not virtual addresses.
 * The caller pins every range until completion or a confirmed device reset. */
typedef struct {
    uint64_t addr;
    uint32_t len;
    bool writable;
} virtqueue_buffer_t;

/* Private bookkeeping must never reside in device-writable DMA memory. */
typedef struct {
    void *cookie;
    uint32_t writable_bytes;
    uint16_t next, count, tail;
    bool active;
} virtqueue_slot_t;

typedef struct {
    spinlock_t lock;
    vring_desc_t *desc;
    vring_avail_t *avail;
    volatile vring_used_t *used;
    uint64_t desc_phys, avail_phys, used_phys;
    virtqueue_slot_t *slots;
    uint16_t size, free_head, num_free, num_pending;
    uint16_t avail_idx, last_used_idx;
    bool broken;
    bool indirect;
} virtqueue_t;

typedef struct {
    void *cookie;
    uint32_t len;
    uint16_t id;
} virtqueue_completion_t;

size_t virtqueue_bytes(uint16_t size);
/* ring is 16-byte aligned coherent DMA memory; slots has size elements.
 * Initialize/reinitialize ONLY while the device is stopped. Memory ownership
 * stays with the caller. Interrupt suppression is enabled initially. */
int virtqueue_init(virtqueue_t *queue, uint16_t size, void *ring, uint64_t phys,
                  size_t bytes, virtqueue_slot_t *slots);
/* Publish one chain; -EAGAIN leaves the queue unchanged when it is full.
 * The transport rings its doorbell after a successful submit. */
int virtqueue_submit(virtqueue_t *queue, const virtqueue_buffer_t *buffers,
                     uint16_t count, void *cookie, uint16_t *id);
/* A negotiated INDIRECT_DESC chain consumes one main-ring descriptor.
 * table is aligned coherent DMA memory, remains pinned/unchanged until the
 * completion, and must not alias the main ring or another active table.
 * Failure leaves both rings/tables unchanged. The total descriptor count is
 * still limited by queue size. No nested indirect descriptors. */
int virtqueue_submit_indirect(virtqueue_t *queue, const virtqueue_buffer_t *buffers,
                              uint16_t count, vring_desc_t *table, uint64_t table_phys,
                              size_t table_bytes, void *cookie, uint16_t *id);
/* 1: completion (and descriptors reclaimed), 0: empty, -EIO: corrupt ring.
 * Out-of-order completions are permitted; each outstanding head completes once. */
int virtqueue_pop(virtqueue_t *queue, virtqueue_completion_t *completion);
/* Stop accepting work WITHOUT reclaiming outstanding DMA. A timeout alone
 * never establishes that the device has stopped accessing its buffers. */
void virtqueue_break(virtqueue_t *queue);

#endif
