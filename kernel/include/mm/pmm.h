#ifndef SZPONTOS_MM_PMM_H
#define SZPONTOS_MM_PMM_H

#include <kernel/types.h>
#include <limine.h>

void pmm_init(struct limine_memmap_response *memmap, uint64_t hhdm_offset);
uintptr_t pmm_alloc_page(void);
uintptr_t pmm_alloc_pages(size_t count);
uintptr_t pmm_alloc_page_below(uintptr_t max_phys);
uintptr_t pmm_alloc_pages_below(size_t count, uintptr_t max_phys);
void pmm_free_page(uintptr_t phys_addr);
void pmm_free_pages(uintptr_t phys_addr, size_t count);
bool pmm_ref_page(uintptr_t phys_addr);
uint16_t pmm_page_refcount(uintptr_t phys_addr);

size_t pmm_get_total_memory(void);
size_t pmm_get_free_memory(void);
size_t pmm_get_used_memory(void);

#endif /* SZPONTOS_MM_PMM_H */
