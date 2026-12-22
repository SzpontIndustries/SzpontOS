/* Actual PMM/VMM with RAM-backed HHDM and deterministic virtual CPUs. */
#include <stdio.h>
#include <stdlib.h>
#include <pthread.h>
#include <kernel/types.h>
#include <kernel/smp.h>
#include <kernel/spinlock.h>
static _Thread_local unsigned cpu_id;
static _Thread_local uint64_t irq_state = 1ULL << 9;
static uint64_t test_irqsave(void) { uint64_t old = irq_state; irq_state = 0; return old; }
static void test_irqrestore(uint64_t flags) { irq_state = flags; }
#define spinlock_irqsave test_irqsave
#define spinlock_irqrestore test_irqrestore
#include "kernel/src/mm/pmm.c"
#define SZPONTOS_ARCH_X86_64_IO_H
static uintptr_t cpu_cr3[SMP_MAX_CPUS];
static unsigned cpu_reloads[SMP_MAX_CPUS];
static uint64_t cached_leaf[SMP_MAX_CPUS];
static bool cache_valid[SMP_MAX_CPUS];
#define reloads cpu_reloads[cpu_id]
static void invlpg(uintptr_t v) { (void)v; cache_valid[cpu_id] = false; }
static void write_cr3(uint64_t v) { cpu_cr3[cpu_id] = v; cache_valid[cpu_id] = false; reloads++; }
static uint64_t read_cr3(void) { return cpu_cr3[cpu_id]; }
static unsigned cpu_count = 1;
static cpu_t cpus[SMP_MAX_CPUS];
static cpu_t *test_current_cpu(void) { return &cpus[cpu_id]; }
#define smp_current_cpu test_current_cpu
uint32_t smp_get_cpu_count(void) { return cpu_count; }
cpu_t *smp_get_cpu(uint32_t id) { return &cpus[id]; }
bool ioapic_is_active(void) { return true; }
static void wrmsr(uint32_t n, uint64_t v) { (void)n; (void)v; }
static void checked_free_page(uintptr_t phys);
static void test_pause(void);
#define __builtin_ia32_pause test_pause
#define pmm_free_page checked_free_page
#include "kernel/src/mm/vmm.c"
#undef pmm_free_page
#undef __builtin_ia32_pause
#define CHECK(x) do { if (!(x)) { printf("FAIL line %d: %s\n", __LINE__, #x); return 1; } } while (0)
static uint8_t ram[512 * PAGE_SIZE] __attribute__((aligned(4096)));
void panic(const char *fmt, ...) {
    printf("PMM panic: %s\n", fmt);
    __builtin_trap();
}
void *kmalloc(size_t n) { return malloc(n); }
void kfree(void *p) { free(p); }
void klog(log_level_t level, const char *fmt, ...) { (void)level; (void)fmt; }
static size_t allocated(void) {
    spinlock_acquire(&g_pmm_lock);
    size_t pages = pmm_get_used_memory() / PAGE_SIZE;
    spinlock_release(&g_pmm_lock);
    return pages;
}

static bool concurrent;
static uintptr_t retained_frame;
static bool retained_acked;
static unsigned deliveries;
static bool switch_remote_map;
static bool failing_fork;
static pagemap_t *unmapping;
static uintptr_t unmap_frames[4];
static unsigned unmap_refs[4];
static size_t unmap_used;
static unsigned detached;
static uint64_t expected_generation;
static _Thread_local unsigned delayed_polls;
#define require(ok) do { if (!(ok)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #ok); abort(); } } while (0)
static void checked_free_page(uintptr_t phys) {
    if (unmapping || (retained_frame && phys == retained_frame)) {
        require(!irq_state);
        for (unsigned id = 1; id <= 2; id++)
            require(g_tlb_mailbox[id].ack == expected_generation);
    }
    pmm_free_page(phys);
}
static uint64_t translate(pagemap_t *map) {
    if (read_cr3() != map->pml4_phys) write_cr3(map->pml4_phys);
    if (!cache_valid[cpu_id]) {
        uint64_t *leaf = user_leaf(map, 0x400000);
        cached_leaf[cpu_id] = leaf ? *leaf : 0;
        cache_valid[cpu_id] = true;
    }
    return cached_leaf[cpu_id];
}
static void deliver_ipi(unsigned id) {
    unsigned sender = cpu_id;
    uint64_t flags = irq_state;
    require(flags == 0);
    uint64_t old_ack = g_tlb_mailbox[id].ack;
    uint64_t request = g_tlb_mailbox[id].request;
    require(old_ack != request);
    /* Delay the receiver, inject duplicate vectors on the sender. They must
     * not satisfy another CPU's acknowledgement or release its old frame. */
    for (unsigned i = 0; i < 4; i++) {
        vmm_tlb_ipi_handler(NULL);
        require(g_tlb_mailbox[id].ack == old_ack);
        if (retained_frame && !retained_acked) require(pmm_page_refcount(retained_frame) == 2);
        if (unmapping) {
            require(vmm_virt_to_phys(unmapping, 0x400000) == 0);
            require(cache_valid[id] && (cached_leaf[id] & PHYS_ADDR_MASK) == unmap_frames[0]);
            page_table_t *parent = unmapping->pml4_virt;
            for (unsigned level = 1; level <= 3; level++) {
                uintptr_t link = parent->entries[level == 3 ? 2 : 0] & PHYS_ADDR_MASK;
                require(link == (level > 3 - detached ? 0 : unmap_frames[level]));
                parent = PHYS_TO_VIRT(unmap_frames[level]);
            }
            require(!parent->entries[0]);
            require(allocated() == unmap_used);
            for (unsigned j = 0; j < 4; j++)
                require(pmm_page_refcount(unmap_frames[j]) == unmap_refs[j]);
            /* A delayed CPU can still hold its translation, so PMM must
             * not hand any of these frames to an unrelated allocation. */
            uintptr_t scratch = pmm_alloc_page();
            require(scratch);
            for (unsigned j = 0; j < 4; j++) require(scratch != unmap_frames[j]);
            pmm_free_page(scratch);
        }
    }
    cpu_id = id;
    /* Alternate maps, including a CPU whose scheduler current_thread is NULL.
     * CR3 switches flush old non-PCID translations; either map is safe. */
    deliveries++;
    if (switch_remote_map) write_cr3(g_kernel_pagemap.pml4_phys);
    unsigned before = reloads;
    vmm_tlb_ipi_handler(NULL);
    require(g_tlb_mailbox[id].ack == request && reloads == before + 1);
    if (retained_frame && id == 2) retained_acked = true;
    for (unsigned i = 0; i < 3; i++) vmm_tlb_ipi_handler(NULL);
    require(g_tlb_mailbox[id].ack == request && reloads == before + 1);
    cpu_id = sender;
    irq_state = flags;
}

void smp_send_ipi(uint32_t id, uint8_t vector) {
    require(vector == 0xFD && id != cpu_id && id < cpu_count);
    if (concurrent) return; /* IF=0: receiver must poll, not take an interrupt. */
    if ((failing_fork || unmapping || (retained_frame && !retained_acked)) && id == 2) {
        /* Return from the send without an ack. A sender that merely posts
         * IPIs or waits for the first receiver must fail this test. */
        delayed_polls = 4;
        return;
    }
    deliver_ipi(id);
}

static void test_pause(void) {
    if (delayed_polls) {
        require(!irq_state && g_tlb_mailbox[1].ack == expected_generation);
        require(g_tlb_mailbox[2].ack != expected_generation);
        if (!--delayed_polls) deliver_ipi(2);
    }
    __builtin_ia32_pause();
}

static pagemap_t *parallel_map;
static unsigned ready, go;
static void *parallel_initiator(void *arg) {
    cpu_id = (unsigned)(uintptr_t)arg;
    irq_state = 0;
    __atomic_add_fetch(&ready, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&go, __ATOMIC_ACQUIRE)) __builtin_ia32_pause();
    /* Both acquire paths must poll with IF=0. The winner waits until the
     * loser is contending for the lock, not on interrupt delivery. */
    for (unsigned i = 0; i < 64; i++) {
        require(vmm_set_range_flags(parallel_map, 0x400000, PAGE_SIZE,
                                   VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE));
        require(irq_state == 0);
    }
    /* Keep servicing until both initiators have completed. */
    __atomic_sub_fetch(&ready, 1, __ATOMIC_RELEASE);
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE)) vmm_tlb_poll();
    return NULL;
}

static int shootdown_regression(void) {
    size_t initial = allocated();
    for (unsigned i = 0; i < 4; i++) {
        cpus[i].cpu_id = cpus[i].lapic_id = i;
        cpus[i].online = i != 3; /* Offline CPUs must never be selected. */
    }
    cpu_count = 4;
    pagemap_t *map = vmm_create_address_space();
    CHECK(map && vmm_alloc_user_page(map, 0x400000, 0));
    cpu_cr3[1] = map->pml4_phys;
    const uint64_t rights[] = {VMM_FLAG_USER, 0, VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE,
                              VMM_FLAG_USER | VMM_FLAG_WRITABLE};
    for (unsigned i = 0; i < 4; i++) {
        cpu_id = 1;
        uint64_t warm = translate(map);
        CHECK(warm & VMM_FLAG_PRESENT);
        cpu_id = 0;
        uint64_t before = g_tlb_mailbox[1].ack;
        unsigned flushed = cpu_reloads[1];
        CHECK(vmm_set_range_flags(map, 0x400000, PAGE_SIZE, rights[i]));
        CHECK(irq_state == (1ULL << 9));
        CHECK(g_tlb_mailbox[1].ack > before && cpu_reloads[1] > flushed);
        CHECK(g_tlb_mailbox[2].ack == g_tlb_mailbox[1].ack);
        CHECK(g_tlb_mailbox[3].request == 0 && cpu_reloads[3] == 0);
        CHECK((*user_leaf(map, 0x400000) & ~PHYS_ADDR_MASK) == (rights[i] | VMM_FLAG_PRESENT));
        cpu_id = 1;
        CHECK(translate(map) == *user_leaf(map, 0x400000));
        cpu_id = 0;
    }
    switch_remote_map = true;
    pagemap_t *child = vmm_clone_address_space(map);
    CHECK(child);
    CHECK(cpu_cr3[1] == g_kernel_pagemap.pml4_phys);
    switch_remote_map = false;
    retained_frame = vmm_virt_to_phys(child, 0x400000);
    expected_generation = g_tlb_generation + 1;
    CHECK(pmm_page_refcount(retained_frame) == 2);
    cpu_id = 1;
    CHECK((translate(child) & PHYS_ADDR_MASK) == retained_frame);
    cpu_id = 0;
    CHECK(vmm_set_range_flags(child, 0x400000, PAGE_SIZE, VMM_FLAG_USER | VMM_FLAG_WRITABLE));
    CHECK(pmm_page_refcount(retained_frame) == 1);
    cpu_id = 1;
    CHECK((translate(child) & PHYS_ADDR_MASK) != retained_frame);
    CHECK(translate(child) & VMM_FLAG_WRITABLE);
    write_cr3(g_kernel_pagemap.pml4_phys);
    cpu_id = 2;
    write_cr3(g_kernel_pagemap.pml4_phys);
    cpu_id = 0;
    retained_frame = 0;
    vmm_destroy_address_space(child);
    /* Fresh requests cannot be acknowledged by an old delayed vector. */
    uint64_t ack = g_tlb_mailbox[1].ack;
    cpu_id = 1;
    vmm_tlb_poll();
    CHECK(g_tlb_mailbox[1].ack == ack);
    cpu_id = 0;
    parallel_map = map;
    concurrent = true;
    cpu_count = 2;
    pthread_t threads[2];
    CHECK(!pthread_create(&threads[0], NULL, parallel_initiator, (void *)0));
    CHECK(!pthread_create(&threads[1], NULL, parallel_initiator, (void *)1));
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != 2) __builtin_ia32_pause();
    __atomic_store_n(&go, 1, __ATOMIC_RELEASE);
    CHECK(!pthread_join(threads[0], NULL) && !pthread_join(threads[1], NULL));
    concurrent = false;
    cpu_count = 1;
    vmm_destroy_address_space(map);
    CHECK(allocated() == initial);
    return 0;
}

static int cow_shootdown_regression(bool via_fault) {
    size_t initial = allocated();
    cpu_count = 4;
    uintptr_t va = 0x400000;
    pagemap_t *parent = vmm_create_address_space();
    CHECK(parent && vmm_alloc_user_page(parent, va, VMM_FLAG_NO_EXECUTE));
    uintptr_t old = vmm_virt_to_phys(parent, va);
    *(uint8_t *)PHYS_TO_VIRT(old) = 42;
    pagemap_t *child = vmm_clone_address_space(parent);
    CHECK(child);
    uint64_t cow = *user_leaf(child, va);
    CHECK((cow & VMM_FLAG_COW) && !(cow & VMM_FLAG_WRITABLE));
    CHECK(*user_leaf(parent, va) == cow);
    uintptr_t held[sizeof(ram) / PAGE_SIZE];
    size_t n = 0;
    while (pmm_get_free_memory()) {
        CHECK(n < sizeof(held) / sizeof(held[0]));
        held[n] = pmm_alloc_page();
        CHECK(held[n]);
        n++;
    }
    uint64_t generation = g_tlb_generation;
    CHECK(!(via_fault ? vmm_handle_page_fault(child, va, true)
                      : vmm_user_access(child, va, 1, true)));
    CHECK(g_tlb_generation == generation && !pmm_get_free_memory());
    CHECK(*user_leaf(child, va) == cow && *user_leaf(parent, va) == cow);
    CHECK(pmm_page_refcount(old) == 2);
    CHECK(n);
    pmm_free_page(held[--n]);

    /* Spend the last frame on the child. The parent must then promote in
     * place with no memory left, invalidating cached permissions as well. */
    for (unsigned pass = 0; pass < 2; pass++) {
        pagemap_t *map = pass ? parent : child;
        for (cpu_id = 0; cpu_id < 3; cpu_id++) CHECK(translate(map) == cow);
        cpu_id = 0;
        expected_generation = g_tlb_generation + 1;
        retained_frame = pass ? 0 : old;
        retained_acked = false;
        CHECK(via_fault ? vmm_handle_page_fault(map, va, true)
                        : vmm_user_access(map, va, 1, true));
        CHECK(pass || retained_acked);
        retained_frame = 0;
        CHECK(!pmm_get_free_memory() && pmm_page_refcount(old) == 1);
        uintptr_t frame = vmm_virt_to_phys(map, va);
        CHECK((pass ? frame == old : frame != old) && pmm_page_refcount(frame) == 1);
        uint64_t writable = frame | ((cow & ~(PHYS_ADDR_MASK | VMM_FLAG_COW)) | VMM_FLAG_WRITABLE);
        for (cpu_id = 0; cpu_id < 3; cpu_id++) {
            CHECK(translate(map) == writable);
            if (cpu_id) CHECK(g_tlb_mailbox[cpu_id].ack == expected_generation);
            write_cr3(g_kernel_pagemap.pml4_phys);
        }
        cpu_id = 0;
        CHECK(*(uint8_t *)PHYS_TO_VIRT(frame) == 42);
        *(uint8_t *)PHYS_TO_VIRT(frame) = 73;
    }
    while (n) pmm_free_page(held[--n]);
    vmm_destroy_address_space(child);
    vmm_destroy_address_space(parent);
    CHECK(allocated() == initial);
    return 0;
}

static int fork_oom_shootdown_regression(void) {
    size_t initial = allocated();
    cpu_count = 4;
    const uintptr_t first = 0x400000, second = 0x600000;
    pagemap_t *parent = vmm_create_address_space();
    CHECK(parent && vmm_alloc_user_page(parent, first, VMM_FLAG_NO_EXECUTE));
    CHECK(vmm_alloc_user_page(parent, second, VMM_FLAG_NO_EXECUTE));
    uintptr_t original = vmm_virt_to_phys(parent, first);
    uintptr_t other = vmm_virt_to_phys(parent, second);
    *(uint8_t *)PHYS_TO_VIRT(original) = 42;
    size_t parent_used = allocated();

    /* PML4 + PDPT + PD + PT cover the first mapping. The next 2 MiB
     * region needs a fifth frame for its own PT. */
    uintptr_t held[sizeof(ram) / PAGE_SIZE];
    size_t n = 0;
    while (pmm_get_free_memory() > 4 * PAGE_SIZE) {
        held[n] = pmm_alloc_page();
        CHECK(held[n]);
        n++;
    }
    CHECK(pmm_get_free_memory() == 4 * PAGE_SIZE);
    uint64_t warm = *user_leaf(parent, first);
    CHECK(warm & VMM_FLAG_WRITABLE);
    for (cpu_id = 1; cpu_id <= 2; cpu_id++) CHECK(translate(parent) == warm);
    cpu_id = 0;
    expected_generation = g_tlb_generation + 1;
    failing_fork = true;
    CHECK(!vmm_clone_address_space(parent));
    failing_fork = false;
    CHECK(!delayed_polls && g_tlb_generation == expected_generation);
    uint64_t cow = (warm & ~VMM_FLAG_WRITABLE) | VMM_FLAG_COW;
    CHECK(*user_leaf(parent, first) == cow);
    for (cpu_id = 1; cpu_id <= 2; cpu_id++) {
        CHECK(g_tlb_mailbox[cpu_id].ack == expected_generation);
        CHECK(read_cr3() == parent->pml4_phys && translate(parent) == cow);
    }
    cpu_id = 0;
    CHECK(allocated() == parent_used + n);
    CHECK(pmm_page_refcount(original) == 1 && pmm_page_refcount(other) == 1);
    while (n) pmm_free_page(held[--n]);

    /* Retry without promoting the parent's COW page first. */
    pagemap_t *child = vmm_clone_address_space(parent);
    CHECK(child && *user_leaf(child, first) == cow);
    CHECK(vmm_virt_to_phys(child, second) == other);
    CHECK(pmm_page_refcount(original) == 2 && pmm_page_refcount(other) == 2);
    cpu_id = 2;
    CHECK(!(translate(parent) & VMM_FLAG_WRITABLE));
    CHECK(vmm_handle_page_fault(parent, first, true));
    uint64_t writable = translate(parent);
    uintptr_t copy = writable & PHYS_ADDR_MASK;
    CHECK((writable & VMM_FLAG_WRITABLE) && copy && copy != original);
    CHECK(pmm_page_refcount(copy) == 1 && pmm_page_refcount(original) == 1);
    CHECK(*(uint8_t *)PHYS_TO_VIRT(copy) == 42);
    *(uint8_t *)PHYS_TO_VIRT(copy) = 73;
    CHECK(*user_leaf(child, first) == cow && *(uint8_t *)PHYS_TO_VIRT(original) == 42);
    for (cpu_id = 1; cpu_id <= 2; cpu_id++) write_cr3(g_kernel_pagemap.pml4_phys);
    cpu_id = 0;
    vmm_destroy_address_space(child);
    CHECK(allocated() == parent_used && pmm_page_refcount(other) == 1);
    vmm_destroy_address_space(parent);
    CHECK(allocated() == initial);
    return 0;
}

static int mprotect_oom(unsigned pages, bool cow) {
    size_t initial = allocated();
    uintptr_t v = 0x800000;
    uint64_t initial_flags = VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE |
                             (cow ? VMM_FLAG_WRITABLE : 0);
    uint64_t writable = VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_NO_EXECUTE;
    pagemap_t *parent = vmm_create_address_space();
    CHECK(parent);
    for (unsigned i = 1; i <= pages; i++) {
        CHECK(vmm_alloc_user_page(parent, v + i * PAGE_SIZE, initial_flags));
        CHECK(vmm_set_range_flags(parent, v + i * PAGE_SIZE, PAGE_SIZE, initial_flags));
        memset(PHYS_TO_VIRT(vmm_virt_to_phys(parent, v + i * PAGE_SIZE)), 40 + i, PAGE_SIZE);
    }
    pagemap_t *child = vmm_clone_address_space(parent);
    CHECK(child);
    /* Include a non-shared page before the copies and a borrowed page after
     * them: failure must not change even allocation-free protections. */
    CHECK(vmm_alloc_user_page(child, v, VMM_FLAG_NO_EXECUTE));
    CHECK(vmm_set_range_flags(child, v, PAGE_SIZE, VMM_FLAG_NO_EXECUTE));
    uintptr_t borrowed = pmm_alloc_page();
    CHECK(borrowed);
    CHECK(vmm_map_page(child, v + (pages + 1) * PAGE_SIZE, borrowed,
                       VMM_FLAG_USER | VMM_FLAG_BORROWED | VMM_FLAG_CACHE_DISABLE));
    uint64_t before[5], parent_before[3];
    for (unsigned i = 0; i < pages + 2; i++)
        before[i] = *user_leaf(child, v + i * PAGE_SIZE);
    for (unsigned i = 0; i < pages; i++) {
        parent_before[i] = *user_leaf(parent, v + (i + 1) * PAGE_SIZE);
        CHECK(!!(parent_before[i] & VMM_FLAG_COW) == cow);
    }

    uintptr_t held[sizeof(ram) / PAGE_SIZE];
    size_t n = 0;
    while (pmm_get_free_memory()) {
        CHECK(n < sizeof(held) / sizeof(held[0]));
        held[n] = pmm_alloc_page();
        CHECK(held[n]);
        n++;
    }
    for (unsigned budget = 0; budget < pages; budget++) {
        /* Zero frames fails on the first copy; one/two fail mid-range. Repeat
         * at each budget to expose leaks of already prepared frames. */
        for (unsigned attempt = 0; attempt < 2; attempt++) {
            size_t used = allocated();
            uint64_t generation = g_tlb_generation;
            CHECK(!vmm_set_range_flags(child, v, (pages + 2) * PAGE_SIZE, writable));
            CHECK(g_tlb_generation == generation);
            CHECK(allocated() == used);
            CHECK(pmm_get_free_memory() == budget * PAGE_SIZE);
            for (unsigned i = 0; i < pages + 2; i++) {
                CHECK(*user_leaf(child, v + i * PAGE_SIZE) == before[i]);
                CHECK(pmm_page_refcount(before[i] & PHYS_ADDR_MASK) ==
                      ((i > 0 && i <= pages) ? 2U : 1U));
            }
            for (unsigned i = 0; i < pages; i++) {
                CHECK(*user_leaf(parent, v + (i + 1) * PAGE_SIZE) == parent_before[i]);
                const uint8_t *data = PHYS_TO_VIRT(parent_before[i] & PHYS_ADDR_MASK);
                for (size_t j = 0; j < PAGE_SIZE; j++) CHECK(data[j] == 41 + i);
            }
        }
        CHECK(n);
        pmm_free_page(held[--n]);
    }
    /* Exactly enough frames: metadata itself must not need heap/PMM space. */
    CHECK(vmm_set_range_flags(child, v, (pages + 2) * PAGE_SIZE, writable));
    CHECK(pmm_get_free_memory() == 0);
    for (unsigned i = 0; i < pages + 2; i++) {
        uint64_t leaf = *user_leaf(child, v + i * PAGE_SIZE);
        CHECK((leaf & (VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_NO_EXECUTE | VMM_FLAG_COW)) == writable);
        if (i > 0 && i <= pages) {
            uintptr_t phys = leaf & PHYS_ADDR_MASK;
            uintptr_t original = parent_before[i - 1] & PHYS_ADDR_MASK;
            CHECK(phys != original && pmm_page_refcount(phys) == 1);
            CHECK(pmm_page_refcount(original) == 1);
            CHECK(memcmp(PHYS_TO_VIRT(phys), PHYS_TO_VIRT(original), PAGE_SIZE) == 0);
            memset(PHYS_TO_VIRT(phys), 90, PAGE_SIZE);
            const uint8_t *data = PHYS_TO_VIRT(original);
            for (size_t j = 0; j < PAGE_SIZE; j++) CHECK(data[j] == 40 + i);
        } else {
            CHECK((leaf & PHYS_ADDR_MASK) == (before[i] & PHYS_ADDR_MASK));
        }
    }
    CHECK(vmm_is_user_page_borrowed(child, v + (pages + 1) * PAGE_SIZE));
    CHECK(*user_leaf(child, v + (pages + 1) * PAGE_SIZE) & VMM_FLAG_CACHE_DISABLE);
    while (n) pmm_free_page(held[--n]);
    vmm_destroy_address_space(child);
    CHECK(pmm_page_refcount(borrowed) == 1);
    pmm_free_page(borrowed);
    vmm_destroy_address_space(parent);
    CHECK(allocated() == initial);
    return 0;
}

static int unmap_shootdown_regression(void) {
    size_t initial = allocated();
    cpu_count = 4; /* Two online receivers: the first ack is not enough. */
    const uintptr_t siblings[] = {0x401000, 0x600000, 0x40000000, 0x8000000000, 0};
    enum { OWNED, BORROWED, COW, CALLER_OWNED };
    for (unsigned mode = OWNED; mode <= CALLER_OWNED; mode++) {
        for (unsigned s = 0; s < 5; s++) {
            pagemap_t *map = vmm_create_address_space();
            CHECK(map && vmm_alloc_user_page(map, 0x400000, VMM_FLAG_NO_EXECUTE));
            if (siblings[s]) CHECK(vmm_alloc_user_page(map, siblings[s], 0));
            uintptr_t frame = vmm_virt_to_phys(map, 0x400000);
            if (mode == BORROWED) *user_leaf(map, 0x400000) |= VMM_FLAG_BORROWED;
            if (mode == COW) {
                CHECK(pmm_ref_page(frame));
                *user_leaf(map, 0x400000) |= VMM_FLAG_COW;
                *user_leaf(map, 0x400000) &= ~VMM_FLAG_WRITABLE;
            }
            unmap_frames[0] = frame;
            page_table_t *table = map->pml4_virt;
            for (unsigned level = 0; level < 3; level++) {
                unmap_frames[level + 1] = table->entries[(0x400000UL >> (39 - level * 9)) & 511] & PHYS_ADDR_MASK;
                table = PHYS_TO_VIRT(unmap_frames[level + 1]);
            }
            for (unsigned j = 0; j < 4; j++) unmap_refs[j] = pmm_page_refcount(unmap_frames[j]);
            for (cpu_id = 1; cpu_id <= 2; cpu_id++) CHECK(translate(map) & VMM_FLAG_PRESENT);
            cpu_id = 0;
            unmap_used = allocated();
            unmapping = map;
            detached = mode == CALLER_OWNED ? 0 : (s < 3 ? s : 3);
            expected_generation = g_tlb_generation + 1;
            uint64_t flags = irq_state;
            if (s % 2 == 0) irq_state = 0;
            if (mode == CALLER_OWNED) CHECK(vmm_unmap_page(map, 0x400000));
            else CHECK(vmm_release_user_page(map, 0x400000));
            CHECK(irq_state == (s % 2 == 0 ? 0 : flags));
            irq_state = flags;
            unmapping = NULL;
            CHECK(!delayed_polls && g_tlb_generation == expected_generation);
            CHECK(g_tlb_mailbox[1].ack == g_tlb_generation && g_tlb_mailbox[2].ack == g_tlb_generation);
            CHECK(allocated() == unmap_used - detached - (mode == OWNED));
            CHECK(pmm_page_refcount(frame) == (mode != OWNED));
            for (unsigned j = 1; j <= 3; j++)
                CHECK(pmm_page_refcount(unmap_frames[j]) == (j <= 3 - detached));
            for (cpu_id = 1; cpu_id <= 2; cpu_id++) CHECK(!(translate(map) & VMM_FLAG_PRESENT));
            cpu_id = 0;
            /* Reuse the original frame elsewhere: the revoked VA must not
             * alias it. For borrowed/unmap, the owner releases only now. */
            if (mode != OWNED) pmm_free_page(frame);
            CHECK(pmm_page_refcount(frame) == 0);
            g_last_page_idx = frame / PAGE_SIZE;
            CHECK(pmm_alloc_page() == frame);
            CHECK(vmm_map_page(map, 0x10000000000, frame, VMM_FLAG_USER | VMM_FLAG_WRITABLE));
            memset(PHYS_TO_VIRT(frame), 0xa5, PAGE_SIZE);
            for (cpu_id = 1; cpu_id <= 2; cpu_id++) {
                CHECK(!(translate(map) & VMM_FLAG_PRESENT));
                write_cr3(g_kernel_pagemap.pml4_phys);
            }
            cpu_id = 0;
            if (siblings[s]) CHECK(vmm_virt_to_phys(map, siblings[s]));
            CHECK(vmm_release_user_page(map, 0x400000)); /* Idempotent hole. */
            vmm_destroy_address_space(map);
            CHECK(allocated() == initial);
        }
    }
    cpu_count = 1;
    return 0;
}

int main(void) {
    g_hhdm_base = (uintptr_t)ram;
    struct limine_memmap_entry memory = {.length = sizeof(ram), .type = LIMINE_MEMMAP_USABLE};
    struct limine_memmap_entry *entries[] = {&memory};
    struct limine_memmap_response layout = {.entry_count = 1, .entries = entries};
    pmm_init(&layout, g_hhdm_base);
    g_kernel_pagemap.pml4_phys = pmm_alloc_page();
    CHECK(g_kernel_pagemap.pml4_phys);
    g_kernel_pagemap.pml4_virt = PHYS_TO_VIRT(g_kernel_pagemap.pml4_phys);
    write_cr3(g_kernel_pagemap.pml4_phys);
    size_t initial = allocated();
    CHECK(shootdown_regression() == 0);
    CHECK(unmap_shootdown_regression() == 0);
    CHECK(cow_shootdown_regression(true) == 0);
    CHECK(cow_shootdown_regression(false) == 0);
    CHECK(fork_oom_shootdown_regression() == 0);
    cpu_count = 4;
    CHECK(mprotect_oom(1, true) == 0);
    CHECK(mprotect_oom(3, true) == 0);
    CHECK(mprotect_oom(1, false) == 0);
    CHECK(mprotect_oom(3, false) == 0);
    cpu_count = 1;
    pagemap_t *map = vmm_create_address_space();
    CHECK(map);
    CHECK(!vmm_user_range(0xffff800000000000ULL, 1));
    CHECK(!vmm_user_range(VMM_USER_END - 1, 2));
    CHECK(!vmm_user_range(4096, (size_t)-1));
    CHECK(!vmm_map_page(map, 0xffffffff80000000ULL, 4096, VMM_FLAG_USER));
    size_t base = allocated();
    for (int i=0;i<1024;i++) {
        uintptr_t v = 0x600000000000ULL + (uintptr_t)i * 0x200000;
        CHECK(vmm_alloc_user_page(map, v, VMM_FLAG_NO_EXECUTE));
        CHECK(vmm_release_user_page(map, v));
        CHECK(allocated() == base);
    }
    uintptr_t v = 0x400000;
    CHECK(vmm_alloc_user_page(map, v, VMM_FLAG_NO_EXECUTE));
    CHECK(vmm_user_access(map, v, 4096, true));
    CHECK(!vmm_user_access(map, v + 4095, 2, false));
    CHECK(vmm_set_range_flags(map, v, 4096, VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE));
    CHECK(vmm_user_access(map, v, 4096, false));
    CHECK(!vmm_user_access(map, v, 1, true));
    CHECK(!vmm_set_range_flags(map, v, 8192, VMM_FLAG_USER | VMM_FLAG_WRITABLE));
    CHECK(!vmm_user_access(map, v, 1, true));
    pagemap_t *child = vmm_clone_address_space(map);
    CHECK(child);
    CHECK(*user_leaf(child, v) & VMM_FLAG_NO_EXECUTE);
    uintptr_t original = vmm_virt_to_phys(map, v);
    CHECK(vmm_virt_to_phys(child, v) == original && pmm_page_refcount(original) == 2);
    CHECK(!vmm_handle_page_fault(child, v, true));
    vmm_destroy_address_space(child);
    CHECK(pmm_page_refcount(original) == 1);
    CHECK(vmm_set_range_flags(map, v, 4096, VMM_FLAG_NO_EXECUTE));
    CHECK(!vmm_user_access(map, v, 1, false));
    child = vmm_clone_address_space(map);
    CHECK(child && !vmm_user_access(child, v, 1, false));
    vmm_destroy_address_space(child);
    CHECK(vmm_set_range_flags(map, v, 4096, VMM_FLAG_USER | VMM_FLAG_WRITABLE));
    CHECK(vmm_user_access(map, v, 1, true));
    *(uint8_t *)PHYS_TO_VIRT(original) = 42;
    write_cr3(map->pml4_phys);
    unsigned before_fork = reloads;
    child = vmm_clone_address_space(map);
    CHECK(child && reloads > before_fork && read_cr3() == map->pml4_phys);
    CHECK(vmm_virt_to_phys(child, v) == original && pmm_page_refcount(original) == 2);
    CHECK((*user_leaf(map, v) & (VMM_FLAG_COW | VMM_FLAG_WRITABLE)) == VMM_FLAG_COW);
    CHECK((*user_leaf(child, v) & (VMM_FLAG_COW | VMM_FLAG_WRITABLE)) == VMM_FLAG_COW);
    unsigned before_fault = reloads;
    CHECK(vmm_handle_page_fault(child, v + 5, true) && reloads > before_fault);
    uintptr_t copy = vmm_user_page_phys(child, v, true);
    CHECK(copy && copy != original && *(uint8_t *)PHYS_TO_VIRT(copy) == 42);
    *(uint8_t *)PHYS_TO_VIRT(copy) = 73;
    CHECK(*(uint8_t *)PHYS_TO_VIRT(original) == 42);
    CHECK(pmm_page_refcount(original) == 1);
    CHECK(vmm_user_page_phys(map, v, true) == original);
    vmm_destroy_address_space(child);
    CHECK(pmm_page_refcount(copy) == 0);
    /* Exhaust real frames during the four page-table allocations of fork. */
    uintptr_t held[sizeof(ram) / PAGE_SIZE];
    size_t n = 0;
    while (pmm_get_free_memory()) held[n++] = pmm_alloc_page();
    for (unsigned budget = 0; budget < 4; budget++) {
        size_t before = allocated();
        CHECK(vmm_clone_address_space(map) == NULL);
        CHECK(allocated() == before && pmm_page_refcount(original) == 1);
        pmm_free_page(held[--n]);
    }
    while (n) pmm_free_page(held[--n]);
    uintptr_t borrowed=pmm_alloc_page();
    CHECK(vmm_map_page(map, v+4096, borrowed, VMM_FLAG_USER | VMM_FLAG_BORROWED));
    CHECK(vmm_release_user_page(map, v+4096));
    CHECK(pmm_page_refcount(borrowed) == 1);
    pmm_free_page(borrowed);
    vmm_destroy_address_space(map);
    CHECK(allocated() == initial && pmm_page_refcount(original) == 0);
    printf("PASS: PMM/VMM ranges, NX, fork/COW, partial fork OOM shootdown/retry, SMP generations/delayed/duplicate IPI, CR3/offline, parallel IF=0, deferred refs/tables, mprotect OOM atomicity/retry, owned/borrowed/COW unmap and reuse\n");
    return 0;
}
