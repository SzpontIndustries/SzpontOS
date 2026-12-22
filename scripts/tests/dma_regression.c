/* Hosted production PMM + DMA + split-ring code. A sparse HHDM includes RAM
 * above 4 GiB; fragmentation and OOM use the real PMM bitmap/refcounts. */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <kernel/spinlock.h>
#define spinlock_acquire_irqsave(lock, flags) do { *(flags) = 0; spinlock_acquire(lock); } while (0)
#define spinlock_release_irqrestore(lock, flags) do { (void)(flags); spinlock_release(lock); } while (0)
#include "kernel/src/mm/pmm.c"
#include "kernel/src/drivers/dma.c"
#include "kernel/src/drivers/virtqueue.c"

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define HIGH_RAM (1ULL << 32)
#define LOW_BYTES (8 * 1024 * 1024UL)
#define HIGH_BYTES (1024 * 1024UL)

uint64_t g_hhdm_base;
static uint8_t *ram;
static size_t heap_blocks;
static bool fail_heap;
static uintptr_t held[LOW_BYTES / PAGE_SIZE + HIGH_BYTES / PAGE_SIZE];
static size_t held_count;

void *kmalloc(size_t bytes) {
    if (fail_heap) return NULL;
    void *p = malloc(bytes);
    if (p) ++heap_blocks;
    return p;
}
void kfree(void *p) {
    if (p) { CHECK(heap_blocks); --heap_blocks; free(p); }
}
void klog(log_level_t level, const char *fmt, ...) { (void)level; (void)fmt; }
void panic(const char *fmt, ...) {
    fprintf(stderr, "PMM panic: %s\n", fmt);
    abort();
}

static size_t allocated(void) {
    /* Snapshot allocator state across calls in this hosted single-TU build. */
    __asm__ volatile("" ::: "memory");
    return pmm_get_used_memory() / PAGE_SIZE;
}
static void init_memory(void) {
    memset(ram, 0xa5, LOW_BYTES);
    memset(ram + HIGH_RAM, 0xa5, HIGH_BYTES);
    struct limine_memmap_entry low = { .base = 0, .length = LOW_BYTES, .type = LIMINE_MEMMAP_USABLE };
    struct limine_memmap_entry high = { .base = HIGH_RAM, .length = HIGH_BYTES, .type = LIMINE_MEMMAP_USABLE };
    struct limine_memmap_entry *entries[] = { &low, &high };
    struct limine_memmap_response layout = { .entry_count = 2, .entries = entries };
    CHECK(!heap_blocks);
    g_last_page_idx = 0;
    g_hhdm_base = (uintptr_t)ram;
    pmm_init(&layout, g_hhdm_base);
    held_count = 0;
    fail_heap = false;
}

static void check_zero(uintptr_t phys, size_t length) {
    const uint8_t *ptr = PHYS_TO_VIRT(phys);
    for (size_t i = 0; i < length; ++i) CHECK(!ptr[i]);
}

static void widths_and_contiguous(void) {
    init_memory();
    size_t before = allocated();
    uintptr_t phys = 123;
    CHECK(!dma_alloc_zero(0, &phys, true) && !phys);
    CHECK(!dma_alloc_zero(UINT64_MAX, &phys, true) && !phys);
    CHECK(!dma_alloc_zero(1, NULL, true));
    g_last_page_idx = HIGH_RAM / PAGE_SIZE;
    void *ptr = dma_alloc_zero(1, &phys, true);
    CHECK(ptr && phys >= HIGH_RAM && allocated() == before + 1);
    check_zero(phys, PAGE_SIZE);
    pmm_free_page(phys);
    ptr = dma_alloc_zero(PAGE_SIZE + 1, &phys, false);
    CHECK(ptr && phys + 2 * PAGE_SIZE <= HIGH_RAM && allocated() == before + 2);
    check_zero(phys, 2 * PAGE_SIZE);
    pmm_free_pages(phys, 2);

    dma_sg_buffer_t buffer = {0};
    g_last_page_idx = HIGH_RAM / PAGE_SIZE;
    CHECK(!dma_sg_alloc_zero(&buffer, 3 * PAGE_SIZE + 1, true));
    CHECK(buffer.page_count == 4 && allocated() == before + 4 && heap_blocks == 1);
    for (size_t i = 0; i < buffer.page_count; ++i) {
        CHECK(buffer.pages[i] >= HIGH_RAM && pmm_page_refcount(buffer.pages[i]) == 1);
        check_zero(buffer.pages[i], PAGE_SIZE);
    }
    CHECK(dma_sg_alloc_zero(&buffer, 1, true) == -22); /* No overwrite/leak. */
    dma_sg_free(&buffer);
    CHECK(!buffer.pages && !buffer.length && !buffer.page_count && allocated() == before && !heap_blocks);
    g_last_page_idx = HIGH_RAM / PAGE_SIZE;
    CHECK(!dma_sg_alloc_zero(&buffer, 3 * PAGE_SIZE + 1, false));
    for (size_t i = 0; i < buffer.page_count; ++i) CHECK(buffer.pages[i] + PAGE_SIZE <= HIGH_RAM);
    dma_sg_free(&buffer);
    dma_sg_free(&buffer);
    dma_sg_free(NULL);
    CHECK(allocated() == before && !heap_blocks);
}

static void fragmented_pages(void) {
    init_memory();
    size_t before = allocated();
    while (pmm_get_free_memory()) {
        CHECK(held_count < sizeof(held) / sizeof(*held));
        held[held_count] = pmm_alloc_page();
        CHECK(held[held_count]);
        ++held_count;
    }
    /* No two available physical frames are adjacent, including above 4 GiB. */
    for (size_t i = 0; i < held_count; ++i)
        if (!((held[i] / PAGE_SIZE) & 1)) pmm_free_page(held[i]);
    size_t fragmented = allocated();
    uintptr_t phys = 7;
    CHECK(!dma_alloc_zero(2 * PAGE_SIZE, &phys, true) && !phys && allocated() == fragmented);
    dma_sg_buffer_t buffer = {0};
    CHECK(!dma_sg_alloc_zero(&buffer, 128 * PAGE_SIZE - 17, true));
    CHECK(buffer.page_count == 128 && allocated() == fragmented + 128);
    for (size_t i = 0; i < buffer.page_count; ++i) {
        CHECK(!((buffer.pages[i] / PAGE_SIZE) & 1));
        if (i) CHECK(buffer.pages[i] != buffer.pages[i - 1] + PAGE_SIZE);
        check_zero(buffer.pages[i], PAGE_SIZE);
    }
    dma_sg_free(&buffer);
    CHECK(allocated() == fragmented && !heap_blocks);
    for (size_t i = 0; i < held_count; ++i)
        if ((held[i] / PAGE_SIZE) & 1) pmm_free_page(held[i]);
    CHECK(allocated() == before);
}

static void copies_and_slices(void) {
    init_memory();
    size_t before = allocated();
    dma_sg_buffer_t buffer = {0};
    size_t bytes = 4 * PAGE_SIZE + 37;
    CHECK(!dma_sg_alloc_zero(&buffer, bytes, true));
    uint8_t *source = malloc(bytes), *copy = malloc(bytes);
    CHECK(source && copy);
    for (size_t i = 0; i < bytes; ++i) source[i] = i * 37 + 11;
    CHECK(!dma_sg_write(&buffer, 0, source, bytes));
    CHECK(!dma_sg_read(&buffer, 0, copy, bytes) && !memcmp(copy, source, bytes));
    size_t offsets[] = { 0, 1, PAGE_SIZE - 1, PAGE_SIZE, PAGE_SIZE + 7, 4 * PAGE_SIZE, bytes };
    dma_segment_t segments[5];
    for (size_t i = 0; i < sizeof(offsets) / sizeof(*offsets); ++i) {
        for (size_t length = 0; length <= bytes - offsets[i]; length += 17) {
            size_t count = 999, total = 0;
            CHECK(!dma_sg_segments(&buffer, offsets[i], length, PAGE_SIZE, segments, 5, &count));
            for (size_t j = 0; j < count; ++j) {
                CHECK(segments[j].length && segments[j].length <= PAGE_SIZE);
                CHECK(!memcmp(PHYS_TO_VIRT(segments[j].addr), source + offsets[i] + total, segments[j].length));
                total += segments[j].length;
            }
            CHECK(total == length);
        }
    }
    CHECK(!dma_sg_write(&buffer, PAGE_SIZE - 5, "SG-cross-page", 14));
    CHECK(!dma_sg_read(&buffer, PAGE_SIZE - 5, copy, 14) && !memcmp(copy, "SG-cross-page", 14));
    for (size_t i = 37; i < PAGE_SIZE; ++i) CHECK(!((uint8_t *)PHYS_TO_VIRT(buffer.pages[4]))[i]);
    dma_sg_free(&buffer);
    CHECK(allocated() == before && !heap_blocks);
    free(source);
    free(copy);
}

static void failures_and_rollback(void) {
    init_memory();
    size_t before = allocated();
    dma_sg_buffer_t buffer = {0};
    CHECK(dma_sg_alloc_zero(NULL, 1, true) == -22);
    CHECK(dma_sg_alloc_zero(&buffer, 0, true) == -22);
    CHECK(dma_sg_alloc_zero(&buffer, UINT64_MAX, true) == -22);
    fail_heap = true;
    CHECK(dma_sg_alloc_zero(&buffer, PAGE_SIZE, true) == -12 && !buffer.pages && !heap_blocks);
    fail_heap = false;
    while (pmm_get_free_memory()) held[held_count++] = pmm_alloc_page();
    /* Actual OOM after each partially allocated page, not a replacement PMM. */
    for (unsigned budget = 0; budget < 8; ++budget) {
        size_t used = allocated();
        CHECK(dma_sg_alloc_zero(&buffer, 8 * PAGE_SIZE, true) == -12);
        CHECK(allocated() == used && !heap_blocks && !buffer.pages && !buffer.length && !buffer.page_count);
        pmm_free_page(held[--held_count]);
    }
    while (held_count) pmm_free_page(held[--held_count]);
    CHECK(allocated() == before);
    CHECK(!dma_sg_alloc_zero(&buffer, PAGE_SIZE + 1, true));
    uint8_t data[16];
    memset(data, 0x55, sizeof(data));
    CHECK(dma_sg_write(&buffer, buffer.length, data, 1) == -22);
    CHECK(dma_sg_write(&buffer, UINT64_MAX, data, 1) == -22);
    CHECK(dma_sg_write(&buffer, 1, data, UINT64_MAX) == -22);
    CHECK(dma_sg_write(&buffer, 0, NULL, 1) == -22);
    CHECK(dma_sg_read(&buffer, 0, NULL, 1) == -22);
    CHECK(dma_sg_read(&buffer, buffer.length, data, 1) == -22 && data[0] == 0x55);
    CHECK(!dma_sg_write(&buffer, buffer.length, NULL, 0));
    CHECK(!dma_sg_read(&buffer, buffer.length, NULL, 0));
    dma_segment_t output[2], unchanged[2];
    memset(output, 0x3c, sizeof(output));
    memcpy(unchanged, output, sizeof(output));
    size_t count = 0;
    CHECK(dma_sg_segments(&buffer, 0, buffer.length, PAGE_SIZE, output, 1, &count) == -28 && count == 2);
    CHECK(!memcmp(output, unchanged, sizeof(output)));
    CHECK(dma_sg_segments(&buffer, 0, 1, PAGE_SIZE, NULL, 1, &count) == -22);
    CHECK(dma_sg_segments(&buffer, 0, 1, PAGE_SIZE, output, 2, NULL) == -22);
    CHECK(dma_sg_segments(&buffer, 0, 1, 0, output, 2, &count) == -22);
    CHECK(dma_sg_segments(&buffer, UINT64_MAX, 1, PAGE_SIZE, output, 2, &count) == -22);
    CHECK(!dma_sg_segments(&buffer, buffer.length, 0, PAGE_SIZE, NULL, 0, &count) && !count);
    for (size_t i = 0; i < buffer.page_count; ++i) check_zero(buffer.pages[i], PAGE_SIZE);
    dma_sg_free(&buffer);
    CHECK(allocated() == before && !heap_blocks);

    /* Invalid HHDM ranges must roll back frames before dereferencing them. */
    uint64_t saved_hhdm = g_hhdm_base;
    g_hhdm_base = 0x0000800000000000ULL;
    CHECK(dma_sg_alloc_zero(&buffer, PAGE_SIZE, true) == -12 && allocated() == before && !heap_blocks);
    uintptr_t phys = 1;
    CHECK(!dma_alloc_zero(PAGE_SIZE, &phys, true) && !phys && allocated() == before);
    g_hhdm_base = saved_hhdm;

    /* A 32-bit device must fail rather than silently consume high RAM. */
    init_memory();
    before = allocated();
    while (1) {
        uintptr_t low = pmm_alloc_page_below(HIGH_RAM);
        if (!low) break;
        CHECK(held_count < sizeof(held) / sizeof(*held));
        held[held_count++] = low;
    }
    size_t used = allocated();
    CHECK(pmm_get_free_memory() == HIGH_BYTES);
    CHECK(dma_sg_alloc_zero(&buffer, PAGE_SIZE, false) == -12);
    CHECK(!buffer.pages && !heap_blocks && allocated() == used);
    CHECK(!dma_alloc_zero(PAGE_SIZE, &phys, false) && !phys && allocated() == used);
    CHECK(!dma_sg_alloc_zero(&buffer, PAGE_SIZE, true) && buffer.pages[0] >= HIGH_RAM);
    dma_sg_free(&buffer);
    while (held_count) pmm_free_page(held[--held_count]);
    CHECK(allocated() == before && !heap_blocks);
}

static void descriptor_chain(void) {
    init_memory();
    size_t before = allocated();
    dma_sg_buffer_t buffer = {0};
    CHECK(!dma_sg_alloc_zero(&buffer, 128 * PAGE_SIZE, true));
    dma_segment_t segments[128];
    size_t count;
    CHECK(!dma_sg_segments(&buffer, 3, buffer.length - 7, PAGE_SIZE, segments, 128, &count) && count == 128);
    virtqueue_buffer_t buffers[128];
    for (size_t i = 0; i < count; ++i)
        buffers[i] = (virtqueue_buffer_t){ segments[i].addr, segments[i].length, false };
    void *ring = aligned_alloc(16, ALIGN_UP(virtqueue_bytes(128), 16UL));
    virtqueue_slot_t slots[128];
    virtqueue_t queue;
    CHECK(ring && !virtqueue_init(&queue, 128, ring, 0x2000, virtqueue_bytes(128), slots));
    uint16_t id;
    CHECK(!virtqueue_submit(&queue, buffers, count, &buffer, &id) && !queue.num_free);
    size_t total = 0;
    for (size_t i = 0, index = id; i < count; ++i) {
        CHECK(queue.desc[index].addr == segments[i].addr && queue.desc[index].len == segments[i].length);
        CHECK(queue.desc[index].flags == (i + 1 == count ? 0 : VRING_DESC_F_NEXT));
        total += queue.desc[index].len;
        index = queue.desc[index].next;
    }
    CHECK(total == buffer.length - 7);
    queue.used->ring[0] = (vring_used_elem_t){ id, 0 };
    __atomic_store_n(&queue.used->idx, 1, __ATOMIC_RELEASE);
    virtqueue_completion_t completion;
    CHECK(virtqueue_pop(&queue, &completion) == 1 && completion.cookie == &buffer && queue.num_free == 128);
    /* Indirect table uses one main descriptor, but still obeys queue size. */
    CHECK(!virtqueue_init(&queue, 128, ring, 0x2000, virtqueue_bytes(128), slots));
    queue.indirect = true;
    _Alignas(16) vring_desc_t table[128];
    CHECK(!virtqueue_submit_indirect(&queue, buffers, count, table, 0x100000000ULL, sizeof(table), &buffer, &id));
    CHECK(queue.num_free == 127 && queue.desc[id].flags == VRING_DESC_F_INDIRECT);
    total = 0;
    for (size_t i = 0; i < count; ++i) {
        CHECK(table[i].addr == segments[i].addr && table[i].len == segments[i].length);
        total += table[i].len;
    }
    CHECK(total == buffer.length - 7);
    queue.used->ring[0] = (vring_used_elem_t){ id, 0 };
    __atomic_store_n(&queue.used->idx, 1, __ATOMIC_RELEASE);
    CHECK(virtqueue_pop(&queue, &completion) == 1 && completion.cookie == &buffer && queue.num_free == 128);
    dma_sg_free(&buffer);
    free(ring);
    CHECK(allocated() == before && !heap_blocks);
}

int main(void) {
    size_t span = HIGH_RAM + HIGH_BYTES;
    ram = mmap(NULL, span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(ram != MAP_FAILED);
    widths_and_contiguous();
    fragmented_pages();
    copies_and_slices();
    failures_and_rollback();
    descriptor_chain();
    CHECK(!munmap(ram, span));
    puts("PASS: DMA real PMM, 32/64-bit limits, zeroing, fragmentation, page-boundary copies, SG chains, OOM rollback");
    return 0;
}
