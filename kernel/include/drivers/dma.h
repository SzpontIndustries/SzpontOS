#ifndef SZPONTOS_DRIVERS_DMA_H
#define SZPONTOS_DRIVERS_DMA_H

#include <kernel/types.h>

/* Coherent DMA on x86, without an IOMMU. Keep the physical address for the
 * device and access the same pages through the HHDM in the kernel. */
void *dma_alloc_zero(size_t bytes, uintptr_t *phys, bool dma64);

typedef struct {
    uintptr_t *pages;
    size_t length, page_count;
} dma_sg_buffer_t;

typedef struct {
    uint64_t addr;
    uint32_t length;
} dma_segment_t;

/* Allocate zeroed individual pages within the 32/64-bit device address limit.
 * buffer must be zero-initialized and unused. Failure leaves it unchanged.
 * pages is CPU-only bookkeeping, never a DMA target. No contiguous CPU alias
 * is created; access data through the checked kernel-buffer copy helpers. */
int dma_sg_alloc_zero(dma_sg_buffer_t *buffer, size_t bytes, bool dma64);
/* Caller must stop all device access (completion/reset acknowledgement) before
 * free or modification. A timeout alone is never permission to free DMA. */
void dma_sg_free(dma_sg_buffer_t *buffer);
int dma_sg_write(dma_sg_buffer_t *buffer, size_t offset, const void *source, size_t length);
int dma_sg_read(const dma_sg_buffer_t *buffer, size_t offset, void *destination, size_t length);
/* Build physical segments, coalescing adjacent pages with exact slice bounds.
 * max_segment limits each entry (PAGE_SIZE disables cross-page coalescing).
 * Each segment fits a 32-bit descriptor length. ENOSPC reports
 * the required count without modifying segments; no hidden allocation or DMA
 * publication occurs here. A zero-length slice produces no descriptors. */
int dma_sg_segments(const dma_sg_buffer_t *buffer, size_t offset, size_t length,
                    uint32_t max_segment, dma_segment_t *segments, size_t capacity, size_t *count);

#endif
