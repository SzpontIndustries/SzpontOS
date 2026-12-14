#include <mm/vmm.h>
#include <mm/pmm.h>
#include <mm/heap.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/idt.h>
#include <drivers/ioapic.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/panic.h>
#include <kernel/spinlock.h>
#include <kernel/smp.h>
#include <sched/process.h>
#include <sched/thread.h>

pagemap_t g_kernel_pagemap;
uint64_t g_hhdm_base = 0;
static spinlock_t g_vmm_lock = SPINLOCK_INIT;
static spinlock_t g_tlb_ipi_lock = SPINLOCK_INIT;
static volatile uint32_t g_tlb_shootdown_pending = 0;
static volatile uintptr_t g_tlb_shootdown_cr3 = 0;

static inline size_t pml4_index(uintptr_t v) {
    return (v >> 39) & 0x1FF;
}
static inline size_t pdpt_index(uintptr_t v) {
    return (v >> 30) & 0x1FF;
}
static inline size_t pd_index(uintptr_t v) {
    return (v >> 21) & 0x1FF;
}
static inline size_t pt_index(uintptr_t v) {
    return (v >> 12) & 0x1FF;
}

static page_table_t *get_next_level(page_table_t *current, size_t index, int level, bool allocate, uint64_t flags) {
    uint64_t entry = current->entries[index];

    if (entry & VMM_FLAG_PRESENT) {
        if (entry & (1 << 7)) {
            /* Huge page entry (2 MiB in PD or 1 GiB in PDPT) */
            if (!allocate) {
                return NULL;
            }
            uintptr_t new_table_phys = pmm_alloc_page();
            if (!new_table_phys) {
                return NULL;
            }
            page_table_t *new_table_virt = (page_table_t *)PHYS_TO_VIRT(new_table_phys);

            if (level == 2) {
                /* Splitting 1 GiB huge page in PDPT into 512 2 MiB huge pages in PD */
                uintptr_t base_phys = entry & 0x000FFFFFFC000000ULL;
                uint64_t page_flags = entry & 0xFFF; /* Keeps bit 7 (PS) */

                for (size_t p = 0; p < 512; p++) {
                    new_table_virt->entries[p] = (base_phys + p * 0x200000ULL) | page_flags;
                }
            } else {
                /* Splitting 2 MiB huge page in PD into 512 4 KiB pages in PT */
                uintptr_t base_phys = entry & 0x000FFFFFFFF00000ULL;
                uint64_t page_flags = (entry & 0xFFF) & ~(1ULL << 7); /* Clears bit 7 (PS) */

                for (size_t p = 0; p < 512; p++) {
                    new_table_virt->entries[p] = (base_phys + p * PAGE_SIZE) | page_flags;
                }
            }

            current->entries[index] = new_table_phys | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | (entry & (VMM_FLAG_USER | flags));
            return new_table_virt;
        }
        uintptr_t phys = entry & PHYS_ADDR_MASK;
        return (page_table_t *)PHYS_TO_VIRT(phys);
    }

    if (!allocate) {
        return NULL;
    }

    uintptr_t new_table_phys = pmm_alloc_page();
    if (!new_table_phys) {
        return NULL;
    }
    page_table_t *new_table_virt = (page_table_t *)PHYS_TO_VIRT(new_table_phys);
    memset(new_table_virt, 0, sizeof(page_table_t));

    current->entries[index] = new_table_phys | flags | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE;
    return new_table_virt;
}

static uint64_t *user_leaf(pagemap_t *map, uintptr_t virt);

static void vmm_tlb_ipi_handler(interrupt_frame_t *frame) {
    (void)frame;
    uintptr_t cur = read_cr3() & PHYS_ADDR_MASK;
    uintptr_t target = __atomic_load_n(&g_tlb_shootdown_cr3, __ATOMIC_ACQUIRE);
    if (target == 0 || cur == target) {
        write_cr3(read_cr3());
    }
    __atomic_sub_fetch(&g_tlb_shootdown_pending, 1, __ATOMIC_RELEASE);
}

static bool vmm_map_page_locked(pagemap_t *map, uintptr_t virt, uintptr_t phys, uint64_t flags, bool flush_tlb) {
    virt = ALIGN_DOWN(virt, PAGE_SIZE);
    phys = ALIGN_DOWN(phys, PAGE_SIZE);

    page_table_t *pml4 = map->pml4_virt;
    page_table_t *pdpt = get_next_level(pml4, pml4_index(virt), 3, true, flags & VMM_FLAG_USER);
    if (!pdpt)
        return false;

    page_table_t *pd = get_next_level(pdpt, pdpt_index(virt), 2, true, flags & VMM_FLAG_USER);
    if (!pd)
        return false;

    page_table_t *pt = get_next_level(pd, pd_index(virt), 1, true, flags & VMM_FLAG_USER);
    if (!pt)
        return false;

    pt->entries[pt_index(virt)] = phys | flags | VMM_FLAG_PRESENT;
    if (flush_tlb)
        invlpg(virt);
    return true;
}

static bool vmm_cow_resolve_locked(pagemap_t *map, uintptr_t vpage) {
    uint64_t *entry = user_leaf(map, vpage);
    if (!entry || !(*entry & VMM_FLAG_PRESENT) || !(*entry & VMM_FLAG_USER))
        return false;
    if (!(*entry & VMM_FLAG_COW))
        return false;

    uintptr_t old_phys = *entry & PHYS_ADDR_MASK;
    uint64_t new_flags = ((*entry & ~PHYS_ADDR_MASK) & ~VMM_FLAG_COW) | VMM_FLAG_WRITABLE;

    if (pmm_page_refcount(old_phys) <= 1) {
        *entry = old_phys | new_flags | VMM_FLAG_PRESENT;
        invlpg(vpage);
        return true;
    }

    uintptr_t new_phys = pmm_alloc_page();
    if (!new_phys)
        return false;
    memcpy(PHYS_TO_VIRT(new_phys), PHYS_TO_VIRT(old_phys), PAGE_SIZE);
    *entry = new_phys | new_flags | VMM_FLAG_PRESENT;
    invlpg(vpage);
    pmm_free_page(old_phys);
    return true;
}

static bool vmm_demand_stack_locked(pagemap_t *map, uintptr_t vpage) {
    if (vpage < VMM_USER_STACK_BASE || vpage >= VMM_USER_STACK_BASE + VMM_USER_STACK_SIZE)
        return false;
    uint64_t *existing = user_leaf(map, vpage);
    if (existing && (*existing & VMM_FLAG_PRESENT))
        return true;

    uintptr_t phys = pmm_alloc_page();
    if (!phys)
        return false;
    memset(PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
    if (!vmm_map_page_locked(map, vpage, phys, VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_PRESENT, true)) {
        pmm_free_page(phys);
        return false;
    }
    return true;
}

bool vmm_handle_page_fault(pagemap_t *map, uintptr_t fault_addr, bool is_write) {
    if (!map || map == &g_kernel_pagemap || fault_addr < PAGE_SIZE || fault_addr >= VMM_USER_END)
        return false;

    uintptr_t vpage = ALIGN_DOWN(fault_addr, PAGE_SIZE);
    spinlock_acquire(&g_vmm_lock);
    uint64_t *entry = user_leaf(map, vpage);
    if (entry && (*entry & VMM_FLAG_PRESENT)) {
        bool ok = (is_write && (*entry & VMM_FLAG_USER) && (*entry & VMM_FLAG_COW))
                      ? vmm_cow_resolve_locked(map, vpage)
                      : false;
        spinlock_release(&g_vmm_lock);
        return ok;
    }

    bool ok = vmm_demand_stack_locked(map, vpage);
    spinlock_release(&g_vmm_lock);
    return ok;
}

bool vmm_map_page(pagemap_t *map, uintptr_t virt, uintptr_t phys, uint64_t flags) {
    if (!map || !map->pml4_virt ||
        (map != &g_kernel_pagemap && !vmm_user_range(virt, PAGE_SIZE)))
        return false;

    spinlock_acquire(&g_vmm_lock);
    bool ok = vmm_map_page_locked(map, virt, phys, flags, true);
    spinlock_release(&g_vmm_lock);
    return ok;
}

bool vmm_unmap_page(pagemap_t *map, uintptr_t virt) {
    if (!map || !map->pml4_virt)
        return false;

    virt = ALIGN_DOWN(virt, PAGE_SIZE);

    spinlock_acquire(&g_vmm_lock);

    page_table_t *pml4 = map->pml4_virt;
    page_table_t *pdpt = get_next_level(pml4, pml4_index(virt), 3, false, 0);
    if (!pdpt) {
        spinlock_release(&g_vmm_lock);
        return false;
    }

    page_table_t *pd = get_next_level(pdpt, pdpt_index(virt), 2, false, 0);
    if (!pd) {
        spinlock_release(&g_vmm_lock);
        return false;
    }

    page_table_t *pt = get_next_level(pd, pd_index(virt), 1, false, 0);
    if (!pt) {
        spinlock_release(&g_vmm_lock);
        return false;
    }

    pt->entries[pt_index(virt)] = 0;
    invlpg(virt);

    spinlock_release(&g_vmm_lock);
    return true;
}

uintptr_t vmm_virt_to_phys(pagemap_t *map, uintptr_t virt) {
    if (!map || !map->pml4_virt)
        return 0;

    page_table_t *pml4 = map->pml4_virt;
    uint64_t pml4e = pml4->entries[pml4_index(virt)];
    if (!(pml4e & VMM_FLAG_PRESENT))
        return 0;

    page_table_t *pdpt = (page_table_t *)PHYS_TO_VIRT(pml4e & PHYS_ADDR_MASK);
    uint64_t pdpte = pdpt->entries[pdpt_index(virt)];
    if (!(pdpte & VMM_FLAG_PRESENT))
        return 0;

    if (pdpte & (1 << 7)) {
        /* 1 GiB Huge Page */
        return (pdpte & 0x000FFFFFFC000000ULL) | (virt & 0x3FFFFFFFULL);
    }

    page_table_t *pd = (page_table_t *)PHYS_TO_VIRT(pdpte & PHYS_ADDR_MASK);
    uint64_t pde = pd->entries[pd_index(virt)];
    if (!(pde & VMM_FLAG_PRESENT))
        return 0;

    if (pde & (1 << 7)) {
        /* 2 MiB Huge Page */
        return (pde & 0x000FFFFFFFF00000ULL) | (virt & 0x1FFFFFULL);
    }

    page_table_t *pt = (page_table_t *)PHYS_TO_VIRT(pde & PHYS_ADDR_MASK);
    uint64_t pte = pt->entries[pt_index(virt)];
    if (!(pte & VMM_FLAG_PRESENT))
        return 0;

    return (pte & PHYS_ADDR_MASK) | (virt & 0xFFFULL);
}

uintptr_t vmm_user_page_phys(pagemap_t *map, uintptr_t virt, bool write) {
    if (!map || !map->pml4_virt || virt < PAGE_SIZE || virt >= VMM_USER_END)
        return 0;

    uintptr_t vpage = ALIGN_DOWN(virt, PAGE_SIZE);
    spinlock_acquire(&g_vmm_lock);
    uint64_t *entry = user_leaf(map, vpage);
    if (!entry || !(*entry & VMM_FLAG_PRESENT)) {
        if (!vmm_demand_stack_locked(map, vpage)) {
            spinlock_release(&g_vmm_lock);
            return 0;
        }
        entry = user_leaf(map, vpage);
        if (!entry || !(*entry & VMM_FLAG_PRESENT)) {
            spinlock_release(&g_vmm_lock);
            return 0;
        }
    }

    if (!(*entry & VMM_FLAG_USER)) {
        spinlock_release(&g_vmm_lock);
        return 0;
    }

    if (write && !(*entry & VMM_FLAG_WRITABLE)) {
        if (!(*entry & VMM_FLAG_COW) || !vmm_cow_resolve_locked(map, vpage)) {
            spinlock_release(&g_vmm_lock);
            return 0;
        }
    }

    uintptr_t phys = (*entry & PHYS_ADDR_MASK) | (virt & 0xFFF);
    spinlock_release(&g_vmm_lock);
    return phys;
}

pagemap_t *vmm_get_kernel_pagemap(void) {
    return &g_kernel_pagemap;
}

void vmm_switch_address_space(pagemap_t *map) {
    if (!map || map->pml4_phys == 0)
        return;
    write_cr3(map->pml4_phys);
}

bool vmm_alloc_user_page(pagemap_t *map, uintptr_t virt, uint64_t flags) {
    if (vmm_virt_to_phys(map, virt) != 0) {
        return true;
    }

    uintptr_t phys = pmm_alloc_page();
    if (!phys)
        return false;

    void *ptr = PHYS_TO_VIRT(phys);
    memset(ptr, 0, PAGE_SIZE);

    if (!vmm_map_page(map, virt, phys, flags | VMM_FLAG_USER | VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE)) {
        pmm_free_page(phys);
        return false;
    }
    return true;
}

pagemap_t *vmm_create_address_space(void) {
    uintptr_t pml4_phys = pmm_alloc_page();
    if (!pml4_phys) {
        klog_error("vmm_create_address_space: pmm_alloc_page failed!");
        return NULL;
    }

    page_table_t *pml4_virt = (page_table_t *)PHYS_TO_VIRT(pml4_phys);
    memset(pml4_virt, 0, sizeof(page_table_t));

    /* Copy Kernel Higher-Half mappings (entries 256..511) */
    for (size_t i = 256; i < 512; i++) {
        pml4_virt->entries[i] = g_kernel_pagemap.pml4_virt->entries[i];
    }

    pagemap_t *map = (pagemap_t *)kmalloc(sizeof(pagemap_t));
    if (!map) {
        klog_error("vmm_create_address_space: kmalloc failed!");
        pmm_free_page(pml4_phys);
        return NULL;
    }
    map->pml4_phys = pml4_phys;
    map->pml4_virt = pml4_virt;
    return map;
}

void vmm_destroy_address_space(pagemap_t *map) {
    if (!map || map == &g_kernel_pagemap)
        return;

    /* Free user space pages (entries 0..255) */
    for (size_t i = 0; i < 256; i++) {
        if (map->pml4_virt->entries[i] & VMM_FLAG_PRESENT) {
            uintptr_t pdpt_phys = map->pml4_virt->entries[i] & PHYS_ADDR_MASK;
            page_table_t *pdpt = (page_table_t *)PHYS_TO_VIRT(pdpt_phys);

            for (size_t j = 0; j < 512; j++) {
                if (pdpt->entries[j] & VMM_FLAG_PRESENT) {
                    uintptr_t pd_phys = pdpt->entries[j] & PHYS_ADDR_MASK;
                    page_table_t *pd = (page_table_t *)PHYS_TO_VIRT(pd_phys);

                    for (size_t k = 0; k < 512; k++) {
                        if (pd->entries[k] & VMM_FLAG_PRESENT) {
                            uintptr_t pt_phys = pd->entries[k] & PHYS_ADDR_MASK;
                            page_table_t *pt = (page_table_t *)PHYS_TO_VIRT(pt_phys);

                            for (size_t l = 0; l < 512; l++) {
                                if (pt->entries[l] & VMM_FLAG_PRESENT) {
                                    uintptr_t page_phys = pt->entries[l] & PHYS_ADDR_MASK;
                                    if (!(pt->entries[l] & VMM_FLAG_BORROWED))
                                        pmm_free_page(page_phys);
                                }
                            }
                            pmm_free_page(pt_phys);
                        }
                    }
                    pmm_free_page(pd_phys);
                }
            }
            pmm_free_page(pdpt_phys);
        }
    }

    pmm_free_page(map->pml4_phys);
    kfree(map);
}

size_t vmm_count_user_pages(pagemap_t *map) {
    if (!map || !map->pml4_virt)
        return 0;

    size_t count = 0;
    for (size_t i = 0; i < 256; i++) {
        if (map->pml4_virt->entries[i] & VMM_FLAG_PRESENT) {
            uintptr_t pdpt_phys = map->pml4_virt->entries[i] & PHYS_ADDR_MASK;
            page_table_t *pdpt = (page_table_t *)PHYS_TO_VIRT(pdpt_phys);

            for (size_t j = 0; j < 512; j++) {
                if (pdpt->entries[j] & VMM_FLAG_PRESENT) {
                    uintptr_t pd_phys = pdpt->entries[j] & PHYS_ADDR_MASK;
                    page_table_t *pd = (page_table_t *)PHYS_TO_VIRT(pd_phys);

                    for (size_t k = 0; k < 512; k++) {
                        if (pd->entries[k] & VMM_FLAG_PRESENT) {
                            uintptr_t pt_phys = pd->entries[k] & PHYS_ADDR_MASK;
                            page_table_t *pt = (page_table_t *)PHYS_TO_VIRT(pt_phys);

                            for (size_t l = 0; l < 512; l++) {
                                if (pt->entries[l] & VMM_FLAG_PRESENT) {
                                    count++;
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    return count;
}

static void vmm_flush_src_tlb_smp(pagemap_t *src) {
    if (!src)
        return;

    uintptr_t src_cr3 = src->pml4_phys & PHYS_ADDR_MASK;
    if ((read_cr3() & PHYS_ADDR_MASK) == src_cr3) {
        write_cr3(read_cr3());
    }

    if (smp_get_cpu_count() <= 1 || !ioapic_is_active())
        return;

    spinlock_acquire(&g_tlb_ipi_lock);
    cpu_t *self = smp_current_cpu();
    uint32_t self_id = self ? self->cpu_id : 0;
    uint32_t cpu_cnt = smp_get_cpu_count();

    uint32_t targets[SMP_MAX_CPUS];
    uint32_t n_targets = 0;
    for (uint32_t i = 0; i < cpu_cnt; i++) {
        if (i == self_id)
            continue;
        cpu_t *c = smp_get_cpu(i);
        if (!c || !__atomic_load_n(&c->online, __ATOMIC_ACQUIRE))
            continue;
        thread_t *t = c->current_thread;
        if (t && t->process && t->process->pagemap == src) {
            targets[n_targets++] = c->lapic_id;
        }
    }

    if (n_targets > 0) {
        __atomic_store_n(&g_tlb_shootdown_cr3, src_cr3, __ATOMIC_RELEASE);
        __atomic_store_n(&g_tlb_shootdown_pending, n_targets, __ATOMIC_RELEASE);
        for (uint32_t i = 0; i < n_targets; i++) {
            smp_send_ipi(targets[i], 0xFD);
        }
        for (uint32_t spin = 0; spin < 1000000U; spin++) {
            if (__atomic_load_n(&g_tlb_shootdown_pending, __ATOMIC_ACQUIRE) == 0)
                break;
            __builtin_ia32_pause();
        }
        __atomic_store_n(&g_tlb_shootdown_pending, 0, __ATOMIC_RELEASE);
    }
    spinlock_release(&g_tlb_ipi_lock);
}

pagemap_t *vmm_clone_address_space(pagemap_t *src) {
    if (!src)
        return NULL;

    pagemap_t *dst = vmm_create_address_space();
    if (!dst)
        return NULL;

    bool cow_marked = false;
    spinlock_acquire(&g_vmm_lock);

    /* Clone user pages via Copy-on-Write for normal frames */
    for (size_t i = 0; i < 256; i++) {
        if (src->pml4_virt->entries[i] & VMM_FLAG_PRESENT) {
            uintptr_t pdpt_phys = src->pml4_virt->entries[i] & PHYS_ADDR_MASK;
            page_table_t *pdpt = (page_table_t *)PHYS_TO_VIRT(pdpt_phys);

            for (size_t j = 0; j < 512; j++) {
                if (pdpt->entries[j] & VMM_FLAG_PRESENT) {
                    if (pdpt->entries[j] & (1 << 7)) {
                        continue; /* 1 GiB huge page */
                    }
                    uintptr_t pd_phys = pdpt->entries[j] & PHYS_ADDR_MASK;
                    page_table_t *pd = (page_table_t *)PHYS_TO_VIRT(pd_phys);

                    for (size_t k = 0; k < 512; k++) {
                        if (pd->entries[k] & VMM_FLAG_PRESENT) {
                            if (pd->entries[k] & (1 << 7)) {
                                continue; /* 2 MiB huge page */
                            }
                            uintptr_t pt_phys = pd->entries[k] & PHYS_ADDR_MASK;
                            page_table_t *pt = (page_table_t *)PHYS_TO_VIRT(pt_phys);

                            for (size_t l = 0; l < 512; l++) {
                                if (pt->entries[l] & VMM_FLAG_PRESENT) {
                                    uintptr_t virt = ((uintptr_t)i << 39) | ((uintptr_t)j << 30) |
                                                     ((uintptr_t)k << 21) | ((uintptr_t)l << 12);
                                    uintptr_t src_phys = pt->entries[l] & PHYS_ADDR_MASK;
                                    uint64_t flags = pt->entries[l] & ~PHYS_ADDR_MASK;

                                    if (!(flags & VMM_FLAG_BORROWED) && pmm_ref_page(src_phys)) {
                                        if (flags & VMM_FLAG_WRITABLE) {
                                            flags = (flags & ~VMM_FLAG_WRITABLE) | VMM_FLAG_COW;
                                            pt->entries[l] = src_phys | flags | VMM_FLAG_PRESENT;
                                            cow_marked = true;
                                        }
                                        if (!vmm_map_page_locked(dst, virt, src_phys, flags, false)) {
                                            pmm_free_page(src_phys);
                                            goto fail;
                                        }
                                    } else {
                                        flags &= ~(VMM_FLAG_BORROWED | VMM_FLAG_COW);
                                        uintptr_t dst_phys = pmm_alloc_page();
                                        if (!dst_phys) {
                                            klog_error("VMM: Out of physical memory while cloning address space (fork)!");
                                            goto fail;
                                        }
                                        memcpy(PHYS_TO_VIRT(dst_phys), PHYS_TO_VIRT(src_phys), PAGE_SIZE);
                                        if (!vmm_map_page_locked(dst, virt, dst_phys, flags, false)) {
                                            pmm_free_page(dst_phys);
                                            goto fail;
                                        }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }

    spinlock_release(&g_vmm_lock);
    if (cow_marked) {
        vmm_flush_src_tlb_smp(src);
    }
    return dst;
fail:
    spinlock_release(&g_vmm_lock);
    vmm_destroy_address_space(dst);
    return NULL;
}

/* Caller holds g_vmm_lock. User mappings use 4 KiB leaves. */
static uint64_t *user_leaf(pagemap_t *map, uintptr_t virt) {
    page_table_t *table = map->pml4_virt;
    for (int shift = 39; shift > 12; shift -= 9) {
        uint64_t entry = table->entries[(virt >> shift) & 511];
        if (!(entry & VMM_FLAG_PRESENT) || (entry & (1ULL << 7)))
            return NULL;
        table = PHYS_TO_VIRT(entry & PHYS_ADDR_MASK);
    }
    return &table->entries[pt_index(virt)];
}

bool vmm_user_range(uintptr_t addr, size_t size) {
    return addr >= PAGE_SIZE && addr < VMM_USER_END && size <= VMM_USER_END - addr;
}

bool vmm_user_access(pagemap_t *map, uintptr_t addr, size_t size, bool write) {
    if (size == 0)
        return true;
    if (!map || !map->pml4_virt || !vmm_user_range(addr, size))
        return false;
    bool ok = true;
    bool needs_cow = false;
    spinlock_acquire(&g_vmm_lock);
    uintptr_t end = addr + size;
    for (uintptr_t v = ALIGN_DOWN(addr, PAGE_SIZE); v < end; v += PAGE_SIZE) {
        uint64_t *leaf = user_leaf(map, v);
        if (!leaf || !(*leaf & VMM_FLAG_PRESENT)) {
            if (!vmm_demand_stack_locked(map, v)) {
                ok = false;
                goto done;
            }
            leaf = user_leaf(map, v);
            if (!leaf || !(*leaf & VMM_FLAG_PRESENT)) {
                ok = false;
                goto done;
            }
        }
        uint64_t entry = *leaf;
        if (!(entry & VMM_FLAG_USER)) {
            ok = false;
            goto done;
        }
        if (write && !(entry & VMM_FLAG_WRITABLE)) {
            if (!(entry & VMM_FLAG_COW)) {
                ok = false;
                goto done;
            }
            needs_cow = true;
        }
    }
    if (needs_cow) {
        for (uintptr_t v = ALIGN_DOWN(addr, PAGE_SIZE); v < end; v += PAGE_SIZE) {
            uint64_t *leaf = user_leaf(map, v);
            if (leaf && (*leaf & VMM_FLAG_PRESENT) && (*leaf & VMM_FLAG_COW) && !(*leaf & VMM_FLAG_WRITABLE)) {
                if (!vmm_cow_resolve_locked(map, v)) {
                    ok = false;
                    goto done;
                }
            }
        }
    }
done:
    spinlock_release(&g_vmm_lock);
    return ok;
}

bool vmm_is_user_page_borrowed(pagemap_t *map, uintptr_t virt) {
    if (!map || !map->pml4_virt || !vmm_user_range(virt, PAGE_SIZE))
        return false;
    spinlock_acquire(&g_vmm_lock);
    uint64_t *entry = user_leaf(map, virt);
    bool borrowed = entry && (*entry & VMM_FLAG_PRESENT) && (*entry & VMM_FLAG_BORROWED);
    spinlock_release(&g_vmm_lock);
    return borrowed;
}

uint64_t vmm_user_page_flags(pagemap_t *map, uintptr_t virt) {
    if (!map || !map->pml4_virt || !vmm_user_range(virt, PAGE_SIZE))
        return 0;
    spinlock_acquire(&g_vmm_lock);
    uint64_t *entry = user_leaf(map, virt);
    uint64_t flags = (entry && (*entry & VMM_FLAG_PRESENT)) ? (*entry & ~PHYS_ADDR_MASK) : 0;
    spinlock_release(&g_vmm_lock);
    return flags;
}

bool vmm_release_user_page(pagemap_t *map, uintptr_t virt) {
    if (!map || map == &g_kernel_pagemap || !vmm_user_range(virt, PAGE_SIZE))
        return false;
    spinlock_acquire(&g_vmm_lock);
    uint64_t *entry = user_leaf(map, virt);
    if (entry && (*entry & VMM_FLAG_PRESENT)) {
        uint64_t old = *entry;
        *entry = 0;
        invlpg(virt);
        if (!(old & VMM_FLAG_BORROWED))
            pmm_free_page(old & PHYS_ADDR_MASK);
        /* Reclaim empty intermediate tables as well, otherwise repeated
         * mmap(NULL)/munmap leaks one PT per 2 MiB of virtual addresses. */
        page_table_t *tables[4] = {map->pml4_virt};
        size_t indices[4] = {pml4_index(virt), pdpt_index(virt), pd_index(virt), pt_index(virt)};
        for (int level = 0; level < 3; level++)
            tables[level + 1] = PHYS_TO_VIRT(tables[level]->entries[indices[level]] & PHYS_ADDR_MASK);
        for (int level = 3; level > 0; level--) {
            bool empty = true;
            for (size_t i = 0; i < 512; i++) {
                if (tables[level]->entries[i]) {
                    empty = false;
                    break;
                }
            }
            if (!empty)
                break;
            uint64_t *parent = &tables[level - 1]->entries[indices[level - 1]];
            uintptr_t phys = *parent & PHYS_ADDR_MASK;
            *parent = 0;
            pmm_free_page(phys);
        }
    }
    spinlock_release(&g_vmm_lock);
    return true;
}

bool vmm_set_range_flags(pagemap_t *map, uintptr_t virt, size_t size, uint64_t flags) {
    if (!map || !map->pml4_virt || size == 0 || !vmm_user_range(virt, size))
        return false;
    uintptr_t start = ALIGN_DOWN(virt, PAGE_SIZE);
    uintptr_t end = ALIGN_UP(virt + size, PAGE_SIZE);
    spinlock_acquire(&g_vmm_lock);
    /* Validate the whole range before changing any protection. */
    for (uintptr_t v = start; v < end; v += PAGE_SIZE) {
        uint64_t *entry = user_leaf(map, v);
        if (!entry || !(*entry & VMM_FLAG_PRESENT)) {
            spinlock_release(&g_vmm_lock);
            return false;
        }
    }
    for (uintptr_t v = start; v < end; v += PAGE_SIZE) {
        uint64_t *entry = user_leaf(map, v);
        if ((flags & VMM_FLAG_WRITABLE) && !(*entry & VMM_FLAG_BORROWED)) {
            if (*entry & VMM_FLAG_COW) {
                vmm_cow_resolve_locked(map, v);
            } else {
                uintptr_t old_phys = *entry & PHYS_ADDR_MASK;
                if (pmm_page_refcount(old_phys) > 1) {
                    uintptr_t new_phys = pmm_alloc_page();
                    if (new_phys) {
                        memcpy(PHYS_TO_VIRT(new_phys), PHYS_TO_VIRT(old_phys), PAGE_SIZE);
                        uint64_t meta = *entry & ~PHYS_ADDR_MASK;
                        *entry = new_phys | meta;
                        pmm_free_page(old_phys);
                    }
                }
            }
        }
        uint64_t preserve = PHYS_ADDR_MASK | VMM_FLAG_BORROWED |
                            VMM_FLAG_WRITE_THROUGH | VMM_FLAG_CACHE_DISABLE | (1ULL << 7);
        *entry = (*entry & preserve) | flags | VMM_FLAG_PRESENT;
        invlpg(v);
    }
    spinlock_release(&g_vmm_lock);
    return true;
}

void vmm_init(uint64_t hhdm_offset) {
    g_hhdm_base = hhdm_offset;

    /* Initialize IA32_PAT (MSR 0x277) to enable Write-Combining on PA1 */
    uint64_t pat = 0x0007010600070106ULL;
    wrmsr(0x277, pat);

    /* Register SMP TLB shootdown IPI handler */
    isr_register_handler(0xFD, vmm_tlb_ipi_handler);

    /* Get current PML4 from CR3 */
    uintptr_t cr3 = read_cr3() & PHYS_ADDR_MASK;
    g_kernel_pagemap.pml4_phys = cr3;
    g_kernel_pagemap.pml4_virt = (page_table_t *)PHYS_TO_VIRT(cr3);

    klog_info("VMM initialized (PML4 phys: 0x%016lx, HHDM base: 0x%016lx, PAT: WC enabled)", g_kernel_pagemap.pml4_phys,
              g_hhdm_base);
}
