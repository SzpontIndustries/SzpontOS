/*
 * SzpontOS - Shared VirtIO split-ring descriptor management
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/virtqueue.h>
#include <kernel/string.h>

_Static_assert(sizeof(vring_desc_t) == 16, "VirtIO descriptor layout");
_Static_assert(sizeof(vring_used_elem_t) == 8, "VirtIO used element layout");

static size_t used_offset(uint16_t size) {
    /* Include the unused event fields, but never negotiate EVENT_IDX. */
    return ALIGN_UP(sizeof(vring_desc_t) * size + (3UL + size) * sizeof(uint16_t), 4UL);
}

size_t virtqueue_bytes(uint16_t size) {
    if (!size || size > 32768 || (size & (size - 1))) return 0;
    return used_offset(size) + 3 * sizeof(uint16_t) + size * sizeof(vring_used_elem_t);
}

int virtqueue_init(virtqueue_t *q, uint16_t size, void *ring, uint64_t phys,
                  size_t bytes, virtqueue_slot_t *slots) {
    size_t needed = virtqueue_bytes(size);
    if (!q || !ring || !slots || !needed || bytes < needed ||
        ((uintptr_t)ring & 15) || (phys & 15) || phys > UINT64_MAX - needed)
        return -22;
    memset(q, 0, sizeof(*q));
    memset(ring, 0, needed);
    memset(slots, 0, size * sizeof(*slots));
    spinlock_init(&q->lock);
    q->size = q->num_free = size;
    q->slots = slots;
    q->desc = ring;
    q->avail = (vring_avail_t *)((uint8_t *)ring + sizeof(vring_desc_t) * size);
    q->used = (volatile vring_used_t *)((uint8_t *)ring + used_offset(size));
    q->desc_phys = phys;
    q->avail_phys = phys + sizeof(vring_desc_t) * size;
    q->used_phys = phys + used_offset(size);
    q->avail->flags = VRING_AVAIL_F_NO_INTERRUPT;
    for (uint16_t i = 0; i < size; ++i) slots[i].next = i + 1;
    return 0;
}

static int writable_bytes(const virtqueue_buffer_t *buffers, uint16_t count, uint32_t *bytes) {
    if (!buffers || !count) return -22;
    uint64_t writable = 0;
    bool seen_write = false;
    for (uint16_t i = 0; i < count; ++i) {
        const virtqueue_buffer_t *b = &buffers[i];
        if (!b->len || b->addr > UINT64_MAX - (b->len - 1ULL) ||
            (seen_write && !b->writable)) return -22;
        if (b->writable) {
            seen_write = true;
            writable += b->len;
            if (writable > UINT32_MAX) return -22;
        }
    }
    *bytes = writable;
    return 0;
}

static void publish_head(virtqueue_t *q, uint16_t head, uint16_t count, uint32_t writable, void *cookie) {
    q->num_free -= count;
    ++q->num_pending;
    q->slots[head].count = count;
    q->slots[head].writable_bytes = writable;
    q->slots[head].cookie = cookie;
    q->slots[head].active = true;
    q->avail->ring[q->avail_idx % q->size] = head;
    ++q->avail_idx;
    /* DMA descriptors and ring entry must precede idx, and idx must reach
     * the device before a subsequent transport/MMIO notification. */
    __atomic_store_n(&q->avail->idx, q->avail_idx, __ATOMIC_RELEASE);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

int virtqueue_submit(virtqueue_t *q, const virtqueue_buffer_t *buffers,
                     uint16_t count, void *cookie, uint16_t *id) {
    uint32_t writable;
    if (!q || !q->size || count > q->size || !id || writable_bytes(buffers, count, &writable)) return -22;

    uint64_t flags;
    spinlock_acquire_irqsave(&q->lock, &flags);
    int rc = 0;
    if (q->broken) { rc = -5; goto out; }
    if (q->num_free < count) { rc = -11; goto out; }

    uint16_t head = q->free_head, index = head;
    for (uint16_t i = 0; i < count; ++i) {
        uint16_t next = q->slots[index].next;
        q->desc[index] = (vring_desc_t){
            .addr = buffers[i].addr, .len = buffers[i].len,
            .flags = (buffers[i].writable ? VRING_DESC_F_WRITE : 0) |
                     (i + 1 < count ? VRING_DESC_F_NEXT : 0),
            .next = i + 1 < count ? next : 0,
        };
        if (i + 1 == count) q->slots[head].tail = index;
        index = next;
    }
    q->free_head = index;
    *id = head;
    publish_head(q, head, count, writable, cookie);
out:
    spinlock_release_irqrestore(&q->lock, flags);
    return rc;
}

int virtqueue_submit_indirect(virtqueue_t *q, const virtqueue_buffer_t *buffers,
                              uint16_t count, vring_desc_t *table, uint64_t table_phys,
                              size_t table_bytes, void *cookie, uint16_t *id) {
    uint32_t writable;
    size_t bytes = count * sizeof(*table);
    if (!q || !q->size || count > q->size || !q->indirect || !table || !id || bytes > table_bytes ||
        ((uintptr_t)table & 15) || (table_phys & 15) || table_phys > UINT64_MAX - bytes ||
        writable_bytes(buffers, count, &writable)) return -22;
    uint64_t flags;
    spinlock_acquire_irqsave(&q->lock, &flags);
    int rc = 0;
    if (q->broken) { rc = -5; goto out; }
    if (!q->num_free) { rc = -11; goto out; }
    for (uint16_t i = 0; i < count; ++i) {
        table[i] = (vring_desc_t){
            .addr = buffers[i].addr, .len = buffers[i].len,
            .flags = (buffers[i].writable ? VRING_DESC_F_WRITE : 0) |
                     (i + 1 < count ? VRING_DESC_F_NEXT : 0),
            .next = i + 1 < count ? i + 1 : 0,
        };
    }
    uint16_t head = q->free_head;
    q->free_head = q->slots[head].next;
    q->slots[head].tail = head;
    q->desc[head] = (vring_desc_t){ .addr = table_phys, .len = bytes, .flags = VRING_DESC_F_INDIRECT };
    *id = head;
    publish_head(q, head, 1, writable, cookie);
out:
    spinlock_release_irqrestore(&q->lock, flags);
    return rc;
}

int virtqueue_pop(virtqueue_t *q, virtqueue_completion_t *completion) {
    if (!q || !q->size || !completion) return -22;
    uint64_t flags;
    spinlock_acquire_irqsave(&q->lock, &flags);
    int rc = 0;
    if (q->broken) { rc = -5; goto out; }
    uint16_t used = __atomic_load_n(&q->used->idx, __ATOMIC_ACQUIRE);
    uint16_t count = (uint16_t)(used - q->last_used_idx);
    if (!count) goto out;
    if (count > q->num_pending) goto corrupt;
    vring_used_elem_t elem = q->used->ring[q->last_used_idx % q->size];
    if (elem.id >= q->size) goto corrupt;
    virtqueue_slot_t *head = &q->slots[elem.id];
    if (!head->active || elem.len > head->writable_bytes) goto corrupt;

    *completion = (virtqueue_completion_t){ .cookie = head->cookie, .len = elem.len, .id = elem.id };
    q->slots[head->tail].next = q->free_head;
    q->free_head = elem.id;
    q->num_free += head->count;
    head->active = false;
    head->cookie = NULL;
    --q->num_pending;
    ++q->last_used_idx;
    rc = 1;
    goto out;
corrupt:
    /* Do not trust another used entry or recycle this request's DMA. */
    q->broken = true;
    rc = -5;
out:
    spinlock_release_irqrestore(&q->lock, flags);
    return rc;
}

void virtqueue_break(virtqueue_t *q) {
    if (!q) return;
    uint64_t flags;
    spinlock_acquire_irqsave(&q->lock, &flags);
    q->broken = true;
    spinlock_release_irqrestore(&q->lock, flags);
}
