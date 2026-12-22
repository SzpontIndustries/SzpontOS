/* Opt-in, pre-scheduler hardware test. No user-controlled pointers are used.
 * Run with scripts/test_vmm_smp.py; built only with VMM_SMP_SELFTEST=1.
 * (C) Copyright by Szpont Industries. All rights reserved. */
#include <mm/vmm.h>
#include <mm/pmm.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/idt.h>
#include <kernel/smp.h>
#include <kernel/panic.h>
#include <kernel/kprint.h>
#include <sched/process.h>
#include <sched/thread.h>
#include <syscall/syscall.h>
#include <fs/memfd.h>

extern uint64_t syscall_dispatcher(uint64_t nr, uint64_t a1, uint64_t a2, uint64_t a3,
                                   uint64_t a4, uint64_t a5, uint64_t a6);

#define TEST_VA 0x400000UL
#define NEIGHBOR (TEST_VA + PAGE_SIZE)
#define MODULE_VA 0xffffffffc0000000UL
static pagemap_t *test_map;
static pagemap_t *cow_child;
static unsigned stage;
static uintptr_t resume_ip;
static unsigned faults;
static uint64_t fault_error;
static uintptr_t memfd_frame;
enum { UNMAP, FIXED_ANON, FIXED_MEMFD, MEMFD_CASES };
enum { COW_START = 21 + 4 * MEMFD_CASES };

static void publish(unsigned value) { __atomic_store_n(&stage, value, __ATOMIC_RELEASE); }
static void await(unsigned value, bool poll) {
    while (__atomic_load_n(&stage, __ATOMIC_ACQUIRE) != value) {
        if (poll) vmm_tlb_poll();
        __builtin_ia32_pause();
    }
}

bool vmm_smp_test_fault(interrupt_frame_t *frame) {
    if (frame->int_no != 14 || smp_current_cpu()->cpu_id != 1 ||
        !resume_ip || (read_cr2() != TEST_VA && read_cr2() != MODULE_VA))
        return false;
    frame->rip = resume_ip;
    fault_error = frame->err_code;
    faults++;
    resume_ip = 0;
    return true;
}

static void probe_write(void) {
    __asm__ volatile("leaq 1f(%%rip), %%rax; movq %%rax, %0; movb $7, (%1); 1:"
                     : "=m"(resume_ip) : "r"(TEST_VA) : "rax", "memory");
    resume_ip = 0;
}

static void probe_read(uintptr_t va) {
    __asm__ volatile("leaq 1f(%%rip), %%rax; movq %%rax, %0; movb (%1), %%al; 1:"
                     : "=m"(resume_ip) : "r"(va) : "rax", "memory");
    resume_ip = 0;
}

static void probe_execute(void) {
    /* The test page contains jmp *%r11, returning without a stack change. */
    __asm__ volatile("leaq 1f(%%rip), %%r11; movq %%r11, %0; jmp *%1; 1:"
                     : "=m"(resume_ip) : "r"(TEST_VA) : "r11", "memory");
    resume_ip = 0;
}

void vmm_smp_test_ap(void) {
    if (smp_current_cpu()->cpu_id != 1)
        for (;;) vmm_tlb_poll();
    await(1, true);
    vmm_switch_address_space(test_map);
    /* CR0.WP makes supervisor writes obey the leaf's write permission. */
    uint64_t cr0;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    __asm__ volatile("mov %0, %%cr0" :: "r"(cr0 | (1UL << 16)) : "memory");
    probe_execute();
    KASSERT(!faults);
    /* Warm a writable DTLB entry without touching the instruction bytes. */
    *(volatile uint8_t *)(TEST_VA + 128) = 42;
    sti();
    publish(2);
    await(3, false); /* Actual LAPIC IPI, no cooperative polling. */
    probe_write();
    KASSERT(faults == 1 && (fault_error & 3) == 3);
    probe_execute();
    KASSERT(faults == 2 && (fault_error & 17) == 17);
    cli();
    KASSERT(*(volatile uint8_t *)(TEST_VA + 128) == 42);
    publish(4);
    await(5, true); /* IF=0: exercise the cooperative path on real hardware. */
    KASSERT(*(volatile uint8_t *)(TEST_VA + 128) == 73);
    sti();
    publish(6);
    await(7, false);
    probe_read(TEST_VA);
    KASSERT(faults == 3 && !(fault_error & 1));
    publish(8);
    await(9, false);
    KASSERT(*(volatile uint8_t *)TEST_VA == 91);
    KASSERT(*(volatile uint8_t *)NEIGHBOR == 37);
    cli();
    publish(10);
    await(11, true);
    probe_write();
    KASSERT(faults == 4 && (fault_error & 3) == 2);
    KASSERT(*(volatile uint8_t *)NEIGHBOR == 37);
    sti();
    publish(12);
    await(13, false);
    KASSERT(*(volatile uint8_t *)TEST_VA == 65);
    publish(14);
    await(15, false);
    KASSERT(*(volatile uint8_t *)TEST_VA == 0);
    *(volatile uint8_t *)TEST_VA = 99;
    publish(16);
    await(17, false);
    probe_read(TEST_VA);
    KASSERT(faults == 5 && !(fault_error & 1));
    KASSERT(*(volatile uint8_t *)MODULE_VA == 65);
    publish(18);
    await(19, false);
    probe_read(MODULE_VA);
    KASSERT(faults == 6 && !(fault_error & 1));
    cli();
    publish(20);
    for (unsigned i = 0; i < MEMFD_CASES; i++) {
        unsigned base = 21 + 4 * i;
        await(base, true);
        KASSERT(*(volatile uint8_t *)TEST_VA == 83);
        publish(base + 1);
        /* IF=0: withhold the ack until the BSP has cleared the leaf. The
         * neighboring mapping keeps its PT live for this lockless lookup. */
        while (vmm_virt_to_phys(test_map, TEST_VA))
            __builtin_ia32_pause();
        KASSERT(pmm_page_refcount(memfd_frame) == 1);
        await(base + 2, true);
        if (i == UNMAP) {
            probe_read(TEST_VA);
            KASSERT(faults == 7 && !(fault_error & 1));
        } else {
            KASSERT(*(volatile uint8_t *)TEST_VA == 0);
        }
        if (i + 1 == MEMFD_CASES)
            vmm_switch_address_space(&g_kernel_pagemap);
        publish(base + 3);
    }
    for (unsigned i = 0; i < 2; i++) {
        unsigned base = COW_START + 4 * i;
        await(base, true);
        if (i == 0) {
            vmm_switch_address_space(cow_child);
            sti();
        }
        volatile uint8_t *byte = (volatile uint8_t *)(TEST_VA + i * PAGE_SIZE);
        KASSERT(*byte == 40 + i); /* Warm the shared, read-only translation. */
        publish(base + 1);
        await(base + 2, false);
        KASSERT(*byte == 50 + i);
        *byte = 60 + i;
        if (i == 1) {
            cli();
            vmm_switch_address_space(&g_kernel_pagemap);
        }
        publish(base + 3);
    }
    for (;;) vmm_tlb_poll();
}

static void test_cow(void) {
    KASSERT(vmm_alloc_user_page(test_map, TEST_VA, VMM_FLAG_NO_EXECUTE));
    uintptr_t old[2];
    for (unsigned i = 0; i < 2; i++) {
        old[i] = vmm_virt_to_phys(test_map, TEST_VA + i * PAGE_SIZE);
        KASSERT(old[i]);
        *(uint8_t *)PHYS_TO_VIRT(old[i]) = 40 + i;
    }
    cow_child = vmm_clone_address_space(test_map);
    KASSERT(cow_child);
    vmm_switch_address_space(cow_child);
    for (unsigned i = 0; i < 2; i++) {
        unsigned base = COW_START + 4 * i;
        uintptr_t va = TEST_VA + i * PAGE_SIZE;
        volatile uint8_t *byte = (volatile uint8_t *)va;
        publish(base);
        await(base + 1, true);
        KASSERT(*byte == 40 + i && pmm_page_refcount(old[i]) == 2);
        KASSERT(i ? vmm_user_access(cow_child, va, 1, true)
                  : vmm_handle_page_fault(cow_child, va, true));
        KASSERT(vmm_virt_to_phys(cow_child, va) != old[i] && *byte == 40 + i);
        *byte = 50 + i;
        publish(base + 2);
        await(base + 3, true);
        KASSERT(*byte == 60 + i && pmm_page_refcount(old[i]) == 1);
        KASSERT(*(uint8_t *)PHYS_TO_VIRT(old[i]) == 40 + i);
    }
    vmm_switch_address_space(&g_kernel_pagemap);
    vmm_destroy_address_space(cow_child);
}

static int test_memfd_create(size_t size) {
    /* NEIGHBOR contains the NUL-terminated name written by the BSP. */
    int fd = syscall_dispatcher(SYS_memfd_create, NEIGHBOR, 0, 0, 0, 0, 0);
    KASSERT(fd >= 0);
    KASSERT(syscall_dispatcher(SYS_ftruncate, fd, size, 0, 0, 0, 0) == 0);
    return fd;
}

static void test_memfd_unmap(process_t *proc) {
    uintptr_t start = TEST_VA - 2 * PAGE_SIZE;
    for (unsigned i = 0; i < MEMFD_CASES; i++) {
        unsigned base = 21 + 4 * i;
        int fd = test_memfd_create(3 * PAGE_SIZE);
        KASSERT(syscall_dispatcher(SYS_mmap, start, 3 * PAGE_SIZE, 3, 0x11, fd, 0) == start);
        KASSERT(syscall_dispatcher(SYS_close, fd, 0, 0, 0, 0, 0) == 0);
        memfd_frame = vmm_virt_to_phys(test_map, TEST_VA);
        KASSERT(memfd_frame && vmm_is_user_page_borrowed(test_map, TEST_VA));
        KASSERT(syscall_dispatcher(SYS_munmap, start + PAGE_SIZE, PAGE_SIZE, 0, 0, 0, 0) == 0);
        KASSERT(!vmm_virt_to_phys(test_map, start + PAGE_SIZE));
        KASSERT(syscall_dispatcher(SYS_munmap, start, PAGE_SIZE, 0, 0, 0, 0) == 0);
        memfd_mapping_t *last = proc->memfd_mappings;
        KASSERT(last && !last->next && last->vaddr == TEST_VA && last->span == PAGE_SIZE);
        KASSERT(last->offset == 2 * PAGE_SIZE && last->obj->refcount == 1 && last->obj->writable_maps == 1);
        *(uint8_t *)PHYS_TO_VIRT(memfd_frame) = 83;
        int target = i == FIXED_MEMFD ? test_memfd_create(PAGE_SIZE) : -1;
        publish(base);
        await(base + 1, true);
        if (i == UNMAP) {
            KASSERT(syscall_dispatcher(SYS_munmap, TEST_VA, PAGE_SIZE, 0, 0, 0, 0) == 0);
            KASSERT(!pmm_page_refcount(memfd_frame));
        } else {
            int flags = i == FIXED_ANON ? 0x32 : 0x11;
            KASSERT(syscall_dispatcher(SYS_mmap, TEST_VA, PAGE_SIZE, 3, flags, target, 0) == TEST_VA);
            KASSERT(vmm_is_user_page_borrowed(test_map, TEST_VA) == (i == FIXED_MEMFD));
            if (target >= 0)
                KASSERT(syscall_dispatcher(SYS_close, target, 0, 0, 0, 0, 0) == 0);
        }
        publish(base + 2);
        await(base + 3, true);
        KASSERT(syscall_dispatcher(SYS_munmap, TEST_VA, PAGE_SIZE, 0, 0, 0, 0) == 0);
        KASSERT(!proc->memfd_mappings && !pmm_page_refcount(memfd_frame));
    }
}

void vmm_smp_test_bsp(void) {
    KASSERT(smp_get_cpu_count() >= 2);
    for (unsigned i = 0; i < smp_get_cpu_count(); i++)
        KASSERT(__atomic_load_n(&smp_get_cpu(i)->online, __ATOMIC_ACQUIRE));
    test_map = vmm_create_address_space();
    KASSERT(test_map && vmm_alloc_user_page(test_map, TEST_VA, 0));
    uintptr_t old = vmm_virt_to_phys(test_map, TEST_VA);
    uint8_t *code = PHYS_TO_VIRT(old);
    code[0] = 0x41; code[1] = 0xff; code[2] = 0xe3;
    publish(1);
    await(2, true);
    KASSERT(vmm_set_range_flags(test_map, TEST_VA, PAGE_SIZE,
                               VMM_FLAG_USER | VMM_FLAG_NO_EXECUTE));
    publish(3);
    await(4, true);
    pagemap_t *child = vmm_clone_address_space(test_map);
    KASSERT(child && pmm_page_refcount(old) == 2);
    KASSERT(vmm_set_range_flags(test_map, TEST_VA, PAGE_SIZE,
                               VMM_FLAG_USER | VMM_FLAG_WRITABLE | VMM_FLAG_NO_EXECUTE));
    uintptr_t replacement = vmm_virt_to_phys(test_map, TEST_VA);
    KASSERT(replacement != old && pmm_page_refcount(old) == 1);
    *((uint8_t *)PHYS_TO_VIRT(replacement) + 128) = 73;
    publish(5);
    await(6, true);
    /* Supply the pre-scheduler BSP with a process for the real syscall paths. */
    static process_t process;
    static thread_t thread;
    process.pagemap = test_map;
    thread.process = &process;
    thread_t *saved = smp_current_cpu()->current_thread;
    smp_current_cpu()->current_thread = &thread;
    KASSERT(syscall_dispatcher(SYS_munmap, TEST_VA, PAGE_SIZE, 0, 0, 0, 0) == 0);
    KASSERT(!vmm_virt_to_phys(test_map, TEST_VA) && !pmm_page_refcount(replacement));
    publish(7);
    await(8, true);
    KASSERT(vmm_release_user_page(test_map, TEST_VA));
    KASSERT(vmm_alloc_user_page(test_map, NEIGHBOR, VMM_FLAG_NO_EXECUTE));
    *(uint8_t *)PHYS_TO_VIRT(vmm_virt_to_phys(test_map, NEIGHBOR)) = 37;
    /* First-fit with an existing PT makes exact reuse deterministic. */
    replacement = pmm_alloc_page_below(pmm_get_total_memory());
    KASSERT(replacement && vmm_map_page(test_map, TEST_VA, replacement,
                                        VMM_FLAG_USER | VMM_FLAG_WRITABLE));
    *(uint8_t *)PHYS_TO_VIRT(replacement) = 91;
    publish(9);
    await(10, true);
    KASSERT(vmm_release_user_page(test_map, TEST_VA));
    KASSERT(pmm_alloc_page_below(replacement + PAGE_SIZE) == replacement);
    KASSERT(!vmm_virt_to_phys(&g_kernel_pagemap, MODULE_VA));
    KASSERT(vmm_map_page(&g_kernel_pagemap, MODULE_VA, replacement, VMM_FLAG_WRITABLE));
    *(volatile uint8_t *)MODULE_VA = 65;
    publish(11);
    await(12, true);
    KASSERT(*(volatile uint8_t *)MODULE_VA == 65);
    KASSERT(vmm_map_page(test_map, TEST_VA, replacement, VMM_FLAG_USER | VMM_FLAG_BORROWED));
    publish(13);
    await(14, true);
    /* PROT_READ|WRITE, MAP_PRIVATE|FIXED|ANONYMOUS over the borrowed leaf. */
    KASSERT(syscall_dispatcher(SYS_mmap, TEST_VA, PAGE_SIZE, 3, 0x32, -1, 0) == TEST_VA);
    KASSERT(pmm_page_refcount(replacement) == 1);
    publish(15);
    await(16, true);
    KASSERT(*(uint8_t *)PHYS_TO_VIRT(vmm_virt_to_phys(test_map, TEST_VA)) == 99);
    KASSERT(*(volatile uint8_t *)MODULE_VA == 65);
    KASSERT(syscall_dispatcher(SYS_munmap, TEST_VA, PAGE_SIZE, 0, 0, 0, 0) == 0);
    publish(17);
    await(18, true);
    KASSERT(vmm_unmap_page(&g_kernel_pagemap, MODULE_VA));
    KASSERT(pmm_page_refcount(replacement) == 1);
    pmm_free_page(replacement);
    publish(19);
    await(20, true);
    test_memfd_unmap(&process);
    smp_current_cpu()->current_thread = saved;
    test_cow();
    KASSERT(*((uint8_t *)PHYS_TO_VIRT(old) + 128) == 42);
    vmm_destroy_address_space(child);
    vmm_destroy_address_space(test_map);
    klog_info("VMM SMP HARDWARE PASS: %u CPUs, COW fault/user_access, write/NX/unmap faults, frame reuse, BORROWED, memfd close/split/fixed, module, IF=0", smp_get_cpu_count());
    outl(0xf4, 0x10);
    for (;;) hlt();
}
