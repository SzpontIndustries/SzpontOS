/* Ivy Bridge GGTT. (C) Copyright by Szpont Industries. All rights reserved. */
#include <drivers/i915/i915_drv.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <kernel/string.h>

#define GFX_FLSH_CNTL_GEN6 0x101008

static volatile uint32_t *table(i915_device_t *dev) {
    return (volatile uint32_t *)(dev->mmio_base + GEN6_GTT_PTE_OFFSET);
}

static void invalidate(void) {
    __asm__ volatile("mfence" ::: "memory");
    i915_write32(GFX_FLSH_CNTL_GEN6, 1);
    i915_posting_read(GFX_FLSH_CNTL_GEN6);
}

void i915_flush_range(void *ptr, size_t bytes) {
    uintptr_t end = (uintptr_t)ptr + bytes;
    for (uintptr_t p = (uintptr_t)ptr & ~63UL; p < end; p += 64)
        __asm__ volatile("clflush (%0)" :: "r"(p) : "memory");
    __asm__ volatile("mfence" ::: "memory");
}

int i915_gtt_init(i915_device_t *dev) {
    pci_device_t *p = dev->pci_dev;
    unsigned ggms = (pci_read16(p->bus, p->slot, p->func, 0x50) >> 8) & 3;
    if (!ggms || ggms > 2) return -22;
    size_t bytes = (size_t)ggms << 20, count = bytes / 4;
    dev->gtt_total_size = count * PAGE_SIZE;
    uintptr_t phys = pmm_alloc_pages(bytes / PAGE_SIZE);
    if (!phys) return -12;
    dev->original_ptes = PHYS_TO_VIRT(phys);
    /* Leave the entire firmware aperture alone. Some BIOSes populate
     * every unused entry with the same scratch page instead of zero. */
    volatile uint32_t *pt = table(dev);
    uint32_t scratch = pt[count - 1];
    size_t first = dev->aperture_size / PAGE_SIZE;
    size_t repeated = 0;
    for (size_t i = first; i < count; ++i) {
        dev->original_ptes[i] = pt[i];
        if (dev->original_ptes[i] == scratch) ++repeated;
    }
    memset(dev->occupied, 0xff, sizeof(dev->occupied));
    for (size_t i = first; i + 1 < count; ++i) {
        uint32_t old = dev->original_ptes[i];
        if ((old & GEN6_PTE_VALID) && (old != scratch || scratch == UINT32_MAX ||
                                       repeated <= (count - first) / 2)) continue;
        dev->occupied[i / 64] &= ~(1ULL << (i % 64));
        dev->gtt_free_bytes += PAGE_SIZE;
    }
    return 0;
}

void i915_gtt_fini(i915_device_t *dev) {
    if (dev->original_ptes)
        pmm_free_pages(VIRT_TO_PHYS(dev->original_ptes), dev->gtt_total_size / PAGE_SIZE * 4 / PAGE_SIZE);
    dev->original_ptes = NULL;
}

int64_t i915_gtt_alloc(i915_device_t *dev, size_t size, size_t alignment) {
    if (!size || size > dev->gtt_total_size || alignment > dev->gtt_total_size ||
        (alignment & (alignment - 1))) return -1;
    size_t n = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
    size_t step = MAX(alignment, PAGE_SIZE) / PAGE_SIZE;
    size_t limit = dev->gtt_total_size / PAGE_SIZE;
    spinlock_acquire(&dev->lock);
    size_t i = ALIGN_UP(dev->aperture_size / PAGE_SIZE, step);
    while (i + n <= limit) {
        size_t j = i;
        while (j < i + n && !(dev->occupied[j / 64] & (1ULL << (j % 64)))) ++j;
        if (j == i + n) {
            for (j = i; j < i + n; ++j) dev->occupied[j / 64] |= 1ULL << (j % 64);
            dev->gtt_free_bytes -= n * PAGE_SIZE;
            spinlock_release(&dev->lock);
            return i * PAGE_SIZE;
        }
        i = ALIGN_UP(j + 1, step);
    }
    spinlock_release(&dev->lock);
    return -1;
}

static bool valid_range(i915_device_t *dev, uint64_t off, size_t n) {
    return off >= dev->aperture_size && !(off % PAGE_SIZE) && off < dev->gtt_total_size &&
           n && n <= (dev->gtt_total_size - off) / PAGE_SIZE;
}

void i915_gtt_free(i915_device_t *dev, uint64_t off, size_t size) {
    size_t n = ALIGN_UP(size, PAGE_SIZE) / PAGE_SIZE;
    if (!valid_range(dev, off, n)) return;
    spinlock_acquire(&dev->lock);
    for (size_t i = off / PAGE_SIZE; i < off / PAGE_SIZE + n; ++i)
        dev->occupied[i / 64] &= ~(1ULL << (i % 64));
    dev->gtt_free_bytes += n * PAGE_SIZE;
    spinlock_release(&dev->lock);
}

int i915_gtt_bind_pages(i915_device_t *dev, uint64_t off, uintptr_t *pages, size_t n, uint32_t cache) {
    if (!pages || !valid_range(dev, off, n)) return -22;
    for (size_t i = 0; i < n; ++i)
        if (!pages[i] || pages[i] % PAGE_SIZE || pages[i] >> 40) return -22;
    volatile uint32_t *pt = table(dev) + off / PAGE_SIZE;
    uint32_t bits = GEN6_PTE_VALID | (cache == I915_CACHE_LLC ? GEN6_PTE_CACHE_LLC : GEN6_PTE_UNCACHED);
    for (size_t i = 0; i < n; ++i)
        pt[i] = (uint32_t)pages[i] | ((pages[i] >> 28) & 0xff0) | bits;
    invalidate();
    return 0;
}

void i915_gtt_unbind(i915_device_t *dev, uint64_t off, size_t n) {
    if (!valid_range(dev, off, n)) return;
    volatile uint32_t *pt = table(dev);
    for (size_t i = off / PAGE_SIZE; i < off / PAGE_SIZE + n; ++i)
        pt[i] = dev->original_ptes[i];
    invalidate();
}

bool i915_buffer_alloc(i915_device_t *dev, i915_buffer_t *buf, size_t size, uint32_t cache) {
    size = ALIGN_UP(size, PAGE_SIZE);
    size_t n = size / PAGE_SIZE;
    uintptr_t *pages = kmalloc(n * sizeof(*pages));
    if (!pages) return false;
    uintptr_t phys = pmm_alloc_pages(n);
    if (phys) {
        for (size_t i = 0; i < n; ++i) pages[i] = phys + i * PAGE_SIZE;
        int64_t off = i915_gtt_alloc(dev, size, 256 * 1024);
        if (off >= 0 && !i915_gtt_bind_pages(dev, off, pages, n, cache)) {
            *buf = (i915_buffer_t){phys, off, size, PHYS_TO_VIRT(phys)};
            memset(buf->cpu, 0, size);
            i915_flush_range(buf->cpu, size);
        } else {
            if (off >= 0) i915_gtt_free(dev, off, size);
            pmm_free_pages(phys, n);
        }
    }
    kfree(pages);
    return buf->phys != 0;
}

void i915_buffer_free(i915_device_t *dev, i915_buffer_t *buf) {
    if (!buf->phys) return;
    i915_gtt_unbind(dev, buf->offset, buf->size / PAGE_SIZE);
    i915_gtt_free(dev, buf->offset, buf->size);
    pmm_free_pages(buf->phys, buf->size / PAGE_SIZE);
    *buf = (i915_buffer_t){0};
}
