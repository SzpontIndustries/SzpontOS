#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/panic.h>
#include <kernel/spinlock.h>

#define HEAP_ALIGNMENT 16
#define HEAP_MAGIC_ALLOC 0x5A504F4E /* "SZPON" */
#define HEAP_MAGIC_FREE 0x46524545  /* "FREE" */
#define HEAP_NUM_BINS 32

typedef struct heap_block {
    uint32_t magic;
    uint32_t is_free;
    size_t size; /* Usable data size */
    struct heap_block *next;
    struct heap_block *prev;
} heap_block_t;

typedef struct heap_free_links {
    heap_block_t *next;
    heap_block_t *prev;
} heap_free_links_t;

#define BLOCK_HEADER_SIZE ALIGN_UP(sizeof(heap_block_t), HEAP_ALIGNMENT)

static heap_block_t *g_heap_head = NULL;
static heap_block_t *g_heap_tail = NULL;
static heap_block_t *g_heap_bins[HEAP_NUM_BINS] = {0};
static uint32_t g_heap_free_mask = 0;
static spinlock_t g_heap_lock = SPINLOCK_INIT;
static size_t g_heap_allocated_bytes = 0;
static size_t g_heap_total_bytes = 0;

static inline int heap_size_to_bin(size_t size) {
    if (size <= 256) {
        return (int)((size >> 4) - 1);
    }
    int msb = 63 - __builtin_clzll((unsigned long long)size);
    int bin = 16 + (msb - 8);
    if (bin >= HEAP_NUM_BINS)
        bin = HEAP_NUM_BINS - 1;
    return bin;
}

static inline heap_free_links_t *heap_blk_links(heap_block_t *blk) {
    return (heap_free_links_t *)((uintptr_t)blk + BLOCK_HEADER_SIZE);
}

static void heap_bin_insert(heap_block_t *blk) {
    int bin = heap_size_to_bin(blk->size);
    heap_free_links_t *fl = heap_blk_links(blk);
    heap_block_t *head = g_heap_bins[bin];
    fl->prev = NULL;
    fl->next = head;
    if (head) {
        heap_blk_links(head)->prev = blk;
    }
    g_heap_bins[bin] = blk;
    g_heap_free_mask |= (1U << bin);
}

static void heap_bin_remove(heap_block_t *blk) {
    int bin = heap_size_to_bin(blk->size);
    heap_free_links_t *fl = heap_blk_links(blk);
    if (fl->prev) {
        heap_blk_links(fl->prev)->next = fl->next;
    } else {
        g_heap_bins[bin] = fl->next;
        if (!fl->next) {
            g_heap_free_mask &= ~(1U << bin);
        }
    }
    if (fl->next) {
        heap_blk_links(fl->next)->prev = fl->prev;
    }
    fl->prev = NULL;
    fl->next = NULL;
}

static heap_block_t *heap_find_free(size_t size) {
    int bin = heap_size_to_bin(size);
    uint32_t avail = g_heap_free_mask & (~0U << bin);
    if (!avail)
        return NULL;

    if (avail & (1U << bin)) {
        heap_block_t *curr = g_heap_bins[bin];
        int steps = 0;
        while (curr && steps < 16) {
            if (curr->size >= size) {
                heap_bin_remove(curr);
                return curr;
            }
            curr = heap_blk_links(curr)->next;
            steps++;
        }
        avail &= ~(1U << bin);
    }

    if (!avail)
        return NULL;

    int bigger = __builtin_ctz(avail);
    heap_block_t *curr = g_heap_bins[bigger];
    if (curr) {
        heap_bin_remove(curr);
    }
    return curr;
}

static void heap_split_and_mark(heap_block_t *blk, size_t size) {
    if (blk->size >= size + BLOCK_HEADER_SIZE + HEAP_ALIGNMENT) {
        heap_block_t *split = (heap_block_t *)((uintptr_t)blk + BLOCK_HEADER_SIZE + size);
        split->magic = HEAP_MAGIC_FREE;
        split->is_free = 1;
        split->size = blk->size - size - BLOCK_HEADER_SIZE;
        split->next = blk->next;
        split->prev = blk;
        if (blk->next) {
            blk->next->prev = split;
        } else {
            g_heap_tail = split;
        }
        blk->next = split;
        blk->size = size;
        heap_bin_insert(split);
    }
    blk->is_free = 0;
    blk->magic = HEAP_MAGIC_ALLOC;
    g_heap_allocated_bytes += blk->size;
}

static heap_block_t *heap_expand(size_t size) {
    size = ALIGN_UP(size + BLOCK_HEADER_SIZE, PAGE_SIZE);
    size_t pages = size / PAGE_SIZE;

    uintptr_t phys = pmm_alloc_pages(pages);
    if (!phys) {
        return NULL;
    }
    void *virt = PHYS_TO_VIRT(phys);

    heap_block_t *new_block = (heap_block_t *)virt;
    new_block->magic = HEAP_MAGIC_FREE;
    new_block->is_free = 1;
    new_block->size = size - BLOCK_HEADER_SIZE;
    new_block->next = NULL;
    new_block->prev = g_heap_tail;

    g_heap_total_bytes += size;

    if (g_heap_tail) {
        g_heap_tail->next = new_block;
    } else {
        g_heap_head = new_block;
    }
    g_heap_tail = new_block;
    return new_block;
}

void heap_init(size_t initial_size) {
    spinlock_init(&g_heap_lock);
    heap_block_t *blk = heap_expand(initial_size);
    if (blk) {
        heap_bin_insert(blk);
    }
    klog_info("Kernel heap initialized (%lu KiB initial pool)", initial_size / 1024);
}

void *kmalloc(size_t size) {
    if (size == 0)
        return NULL;

    size = ALIGN_UP(size, HEAP_ALIGNMENT);

    spinlock_acquire(&g_heap_lock);

    heap_block_t *curr = heap_find_free(size);
    if (curr) {
        heap_split_and_mark(curr, size);
        void *res = (void *)((uintptr_t)curr + BLOCK_HEADER_SIZE);
        spinlock_release(&g_heap_lock);
        return res;
    }

    size_t expand_req = (size * 2 < 64 * 1024) ? (64 * 1024) : (size * 2);
    heap_block_t *expanded = heap_expand(expand_req);
    if (!expanded && expand_req > size) {
        expanded = heap_expand(size);
    }
    if (expanded && expanded->size >= size) {
        heap_split_and_mark(expanded, size);
        void *res = (void *)((uintptr_t)expanded + BLOCK_HEADER_SIZE);
        spinlock_release(&g_heap_lock);
        return res;
    }

    spinlock_release(&g_heap_lock);
    panic("Heap: Out of memory during kmalloc(%lu)!", size);
}

void *kzalloc(size_t size) {
    void *ptr = kmalloc(size);
    if (ptr) {
        memset(ptr, 0, size);
    }
    return ptr;
}

void *kcalloc(size_t num, size_t size) {
    if (num != 0 && size > ((size_t)-1 / num)) {
        /* num * size would overflow */
        return NULL;
    }
    return kzalloc(num * size);
}

void kfree(void *ptr) {
    if (!ptr)
        return;

    spinlock_acquire(&g_heap_lock);

    heap_block_t *block = (heap_block_t *)((uintptr_t)ptr - BLOCK_HEADER_SIZE);
    if (block->magic != HEAP_MAGIC_ALLOC) {
        spinlock_release(&g_heap_lock);
        klog_error("Heap: Corrupted block header or double-free detected at %p (magic=0x%x)!", ptr, block->magic);
        return;
    }

    block->is_free = 1;
    block->magic = HEAP_MAGIC_FREE;
    g_heap_allocated_bytes -= block->size;

    /* Coalesce with next block if adjacent in memory and free */
    if (block->next && block->next->is_free) {
        uintptr_t expected_next = (uintptr_t)block + BLOCK_HEADER_SIZE + block->size;
        if ((uintptr_t)block->next == expected_next) {
            heap_block_t *nxt = block->next;
            heap_bin_remove(nxt);
            block->size += BLOCK_HEADER_SIZE + nxt->size;
            block->next = nxt->next;
            if (nxt->next) {
                nxt->next->prev = block;
            } else {
                g_heap_tail = block;
            }
        }
    }

    /* Coalesce with previous block if adjacent in memory and free */
    if (block->prev && block->prev->is_free) {
        uintptr_t expected_curr = (uintptr_t)block->prev + BLOCK_HEADER_SIZE + block->prev->size;
        if ((uintptr_t)block == expected_curr) {
            heap_block_t *prv = block->prev;
            heap_bin_remove(prv);
            prv->size += BLOCK_HEADER_SIZE + block->size;
            prv->next = block->next;
            if (block->next) {
                block->next->prev = prv;
            } else {
                g_heap_tail = prv;
            }
            block = prv;
        }
    }

    heap_bin_insert(block);
    spinlock_release(&g_heap_lock);
}

void *krealloc(void *ptr, size_t new_size) {
    if (!ptr)
        return kmalloc(new_size);
    if (new_size == 0) {
        kfree(ptr);
        return NULL;
    }

    size_t aligned_new = ALIGN_UP(new_size, HEAP_ALIGNMENT);
    spinlock_acquire(&g_heap_lock);
    heap_block_t *block = (heap_block_t *)((uintptr_t)ptr - BLOCK_HEADER_SIZE);
    size_t old_size = block->size;
    if (old_size >= aligned_new) {
        spinlock_release(&g_heap_lock);
        return ptr;
    }
    if (block->next && block->next->is_free) {
        uintptr_t expected_next = (uintptr_t)block + BLOCK_HEADER_SIZE + block->size;
        if ((uintptr_t)block->next == expected_next &&
            (block->size + BLOCK_HEADER_SIZE + block->next->size) >= aligned_new) {
            heap_block_t *nxt = block->next;
            heap_bin_remove(nxt);
            block->size += BLOCK_HEADER_SIZE + nxt->size;
            block->next = nxt->next;
            if (nxt->next) {
                nxt->next->prev = block;
            } else {
                g_heap_tail = block;
            }
            g_heap_allocated_bytes -= old_size;
            heap_split_and_mark(block, aligned_new);
            spinlock_release(&g_heap_lock);
            return ptr;
        }
    }
    spinlock_release(&g_heap_lock);

    void *new_ptr = kmalloc(new_size);
    if (new_ptr) {
        memcpy(new_ptr, ptr, old_size);
        kfree(ptr);
    }
    return new_ptr;
}

void heap_dump_stats(void) {
    klog_info("Heap stats: %lu KiB total, %lu KiB allocated, %lu KiB free", g_heap_total_bytes / 1024,
              g_heap_allocated_bytes / 1024, (g_heap_total_bytes - g_heap_allocated_bytes) / 1024);
}
