/*
 * SzpontOS - Coherent contiguous and scatter-gather DMA on x86 (no IOMMU)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/dma.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <kernel/string.h>

static bool dma_range_valid(uintptr_t phys, size_t bytes, bool dma64) {
    uint64_t limit = dma64 ? (PHYS_ADDR_MASK | (PAGE_SIZE - 1)) : UINT32_MAX;
    if (!phys || (phys & (PAGE_SIZE - 1)) || !bytes || phys > limit || bytes - 1 > limit - phys)
        return false;
    uintptr_t last = phys + bytes - 1;
    if (last > UINT64_MAX - g_hhdm_base) return false;
    uintptr_t first_virt = (uintptr_t)PHYS_TO_VIRT(phys), last_virt = (uintptr_t)PHYS_TO_VIRT(last);
    return ((first_virt >> 47) == 0 || (first_virt >> 47) == 0x1ffff) &&
           ((last_virt >> 47) == 0 || (last_virt >> 47) == 0x1ffff);
}

void *dma_alloc_zero(size_t bytes, uintptr_t *phys, bool dma64) {
    if (!phys) return NULL;
    *phys = 0;
    if (!bytes || bytes > UINT64_MAX - (PAGE_SIZE - 1)) return NULL;
    size_t pages = DIV_ROUND_UP(bytes, PAGE_SIZE);
    uintptr_t allocated = dma64 ? pmm_alloc_pages(pages) : pmm_alloc_pages_below(pages, 1ULL << 32);
    if (!allocated) return NULL;
    if (!dma_range_valid(allocated, pages * PAGE_SIZE, dma64)) {
        pmm_free_pages(allocated, pages);
        return NULL;
    }
    void *ptr = PHYS_TO_VIRT(allocated);
    memset(ptr, 0, pages * PAGE_SIZE);
    *phys = allocated;
    return ptr;
}

int dma_sg_alloc_zero(dma_sg_buffer_t *buffer, size_t bytes, bool dma64) {
    if (!buffer || buffer->pages || buffer->length || buffer->page_count || !bytes ||
        bytes > UINT64_MAX - (PAGE_SIZE - 1)) return -22;
    size_t count = DIV_ROUND_UP(bytes, PAGE_SIZE);
    if (count > UINT64_MAX / sizeof(uintptr_t)) return -22;
    uintptr_t *pages = kmalloc(count * sizeof(*pages));
    if (!pages) return -12;
    size_t allocated = 0;
    while (allocated < count) {
        uintptr_t phys = dma64 ? pmm_alloc_page() : pmm_alloc_page_below(1ULL << 32);
        if (!phys) break;
        if (!dma_range_valid(phys, PAGE_SIZE, dma64)) {
            pmm_free_page(phys);
            break;
        }
        memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
        pages[allocated++] = phys;
    }
    if (allocated != count) {
        while (allocated) pmm_free_page(pages[--allocated]);
        kfree(pages);
        return -12;
    }
    *buffer = (dma_sg_buffer_t){ pages, bytes, count };
    return 0;
}

void dma_sg_free(dma_sg_buffer_t *buffer) {
    if (!buffer) return;
    if (buffer->pages) {
        for (size_t i = 0; i < buffer->page_count; ++i) pmm_free_page(buffer->pages[i]);
        kfree(buffer->pages);
    }
    memset(buffer, 0, sizeof(*buffer));
}

static bool dma_sg_range(const dma_sg_buffer_t *buffer, size_t offset, size_t length) {
    return buffer && buffer->pages && offset <= buffer->length && length <= buffer->length - offset;
}

int dma_sg_write(dma_sg_buffer_t *buffer, size_t offset, const void *source, size_t length) {
    if (!dma_sg_range(buffer, offset, length) || (!source && length)) return -22;
    const uint8_t *src = source;
    while (length) {
        size_t in_page = offset % PAGE_SIZE;
        size_t span = MIN(length, PAGE_SIZE - in_page);
        memcpy((uint8_t *)PHYS_TO_VIRT(buffer->pages[offset / PAGE_SIZE]) + in_page, src, span);
        offset += span;
        src += span;
        length -= span;
    }
    return 0;
}

int dma_sg_read(const dma_sg_buffer_t *buffer, size_t offset, void *destination, size_t length) {
    if (!dma_sg_range(buffer, offset, length) || (!destination && length)) return -22;
    uint8_t *dst = destination;
    while (length) {
        size_t in_page = offset % PAGE_SIZE;
        size_t span = MIN(length, PAGE_SIZE - in_page);
        memcpy(dst, (uint8_t *)PHYS_TO_VIRT(buffer->pages[offset / PAGE_SIZE]) + in_page, span);
        offset += span;
        dst += span;
        length -= span;
    }
    return 0;
}

int dma_sg_segments(const dma_sg_buffer_t *buffer, size_t offset, size_t length,
                    uint32_t max_segment, dma_segment_t *segments, size_t capacity, size_t *count) {
    if (!count || !max_segment || !dma_sg_range(buffer, offset, length)) return -22;
    size_t needed = 0;
    uint64_t previous = 0;
    uint32_t span_bytes = 0;
    /* Count the complete slice before touching the output, so ENOSPC cannot
     * leave a usable-looking but truncated SG list. */
    size_t position = offset, remaining = length;
    while (remaining) {
        size_t in_page = position % PAGE_SIZE;
        size_t span = MIN(MIN(remaining, PAGE_SIZE - in_page), max_segment);
        uint64_t addr = buffer->pages[position / PAGE_SIZE] + in_page;
        if (needed && addr == previous + span_bytes && span <= max_segment - span_bytes)
            span_bytes += span;
        else { ++needed; previous = addr; span_bytes = span; }
        position += span;
        remaining -= span;
    }
    *count = needed;
    if (needed > capacity) return -28;
    if (needed && !segments) return -22;
    size_t i = 0;
    while (length) {
        size_t in_page = offset % PAGE_SIZE;
        size_t span = MIN(MIN(length, PAGE_SIZE - in_page), max_segment);
        uint64_t addr = buffer->pages[offset / PAGE_SIZE] + in_page;
        if (i && addr == segments[i - 1].addr + segments[i - 1].length &&
            span <= max_segment - segments[i - 1].length)
            segments[i - 1].length += span;
        else segments[i++] = (dma_segment_t){ addr, span };
        offset += span;
        length -= span;
    }
    return 0;
}
