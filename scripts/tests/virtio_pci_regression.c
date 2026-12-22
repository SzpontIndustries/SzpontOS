/* Production PCI + VirtIO transport code, with a byte-accurate PCI config
 * space and MMIO register model instead of privileged port instructions. */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sched.h>
#include <kernel/spinlock.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #x); exit(1); } } while (0)
#define spinlock_acquire_irqsave(lock, flags) do { *(flags) = 0; spinlock_acquire(lock); } while (0)
#define spinlock_release_irqrestore(lock, flags) do { (void)(flags); spinlock_release(lock); } while (0)
#define SZPONTOS_ARCH_X86_64_IO_H
#include <drivers/virtio_pci.h>
#include <arch/x86_64/idt.h>
#include <mm/vmm.h>

static uint8_t config[256];
static _Alignas(4096) uint8_t mmio[32768];
static uint32_t selected, bar_mask[6];
static bool probing[6];
static unsigned config_reads, config_writes, maps, fail_map;
static unsigned reset_polls, feature_reads, notify_writes;
static uint64_t elapsed_us, offered, accepted;
static bool reject_features, stuck_reset, reject_enable, changing_generation;
static bool force_interleave;
static bool apic_active, reject_msix_enable, reject_msix_unmask, reject_msix_disable;
static bool reject_config_vector, reject_queue_vector;
static bool pci_only_mmio;
static unsigned reject_table_write;
static uint16_t reject_command_bits;
static isr_handler_t handlers[256];
static uint16_t queue_vector[2];
static uint16_t queue_max[2], queue_notify[2], queue_enabled[2];
static uint16_t queue_sizes[2];
static uint64_t queue_desc[2], queue_avail[2], queue_used[2];
static virtio_pci_common_cfg_t *common;
static pci_device_t dev;
uint64_t g_hhdm_base;
pagemap_t g_kernel_pagemap;

static uint32_t cfg32(unsigned offset) {
    uint32_t value;
    CHECK(offset <= 252);
    memcpy(&value, config + offset, sizeof(value));
    return value;
}
static void set32(unsigned offset, uint32_t value) {
    CHECK(offset <= 252);
    memcpy(config + offset, &value, sizeof(value));
}
static void set16(unsigned offset, uint16_t value) {
    CHECK(offset <= 254);
    memcpy(config + offset, &value, sizeof(value));
}
static void outl(uint16_t port, uint32_t value) {
    if (port == PCI_CONFIG_ADDRESS) {
        selected = value;
        if (force_interleave) sched_yield();
        return;
    }
    CHECK(port == PCI_CONFIG_DATA && (selected & 0x80000000U));
    unsigned offset = selected & 0xfc;
    ++config_writes;
    if (offset == PCI_COMMAND) value &= ~reject_command_bits;
    if (offset >= PCI_BAR0 && offset <= PCI_BAR5) {
        unsigned i = (offset - PCI_BAR0) / 4;
        if (value == UINT32_MAX) {
            CHECK(!(cfg32(PCI_COMMAND) & (PCI_COMMAND_MMIO | PCI_COMMAND_IO)));
            probing[i] = true;
            return;
        }
        probing[i] = false;
    }
    set32(offset, value);
}
static uint32_t inl(uint16_t port) {
    CHECK(port == PCI_CONFIG_DATA && (selected & 0x80000000U));
    unsigned offset = selected & 0xfc;
    ++config_reads;
    if (offset >= PCI_BAR0 && offset <= PCI_BAR5 && probing[(offset - PCI_BAR0) / 4])
        return bar_mask[(offset - PCI_BAR0) / 4];
    return cfg32(offset);
}
static void outw(uint16_t port, uint16_t value) {
    CHECK(port == PCI_CONFIG_DATA || port == PCI_CONFIG_DATA + 2);
    unsigned offset = (selected & 0xfc) + port - PCI_CONFIG_DATA;
    ++config_writes;
    if (offset == PCI_COMMAND) value &= ~reject_command_bits;
    if (offset == 0x92 && config[0x90] == PCI_CAP_ID_MSIX) {
        if (reject_msix_enable) value &= ~(1U << 15);
        if (reject_msix_unmask) value |= 1U << 14;
        if (reject_msix_disable && (cfg32(0x90) & 0x80000000U)) value |= 1U << 15;
    }
    set16(offset, value);
}
static void outb(uint16_t port, uint8_t value) {
    CHECK(port >= PCI_CONFIG_DATA && port <= PCI_CONFIG_DATA + 3);
    ++config_writes;
    config[(selected & 0xfc) + port - PCI_CONFIG_DATA] = value;
}

static unsigned selected_queue(void) { CHECK(common->queue_select < 2); return common->queue_select; }
static uint8_t mmio_read8(const volatile void *ptr) {
    if (ptr == &common->device_status && stuck_reset && common->device_status == 0) {
        ++reset_polls;
        return VIRTIO_STATUS_ACKNOWLEDGE;
    }
    if (ptr == &common->config_generation && changing_generation) return ++common->config_generation;
    return *(const volatile uint8_t *)ptr;
}
static uint16_t mmio_read16(const volatile void *ptr) {
    if (ptr == &common->queue_size) return queue_sizes[selected_queue()];
    if (ptr == &common->queue_notify_off) return queue_notify[selected_queue()];
    if (ptr == &common->queue_enable) return queue_enabled[selected_queue()];
    if (ptr == &common->queue_msix_vector) return queue_vector[selected_queue()];
    return *(const volatile uint16_t *)ptr;
}
static uint32_t mmio_read32(const volatile void *ptr) {
    if (pci_only_mmio) return *(const volatile uint32_t *)ptr;
    if (ptr == &common->device_feature) {
        ++feature_reads;
        CHECK(common->device_feature_select < 2);
        return offered >> (common->device_feature_select * 32);
    }
    return *(const volatile uint32_t *)ptr;
}
static void mmio_write8(volatile void *ptr, uint8_t value) {
    if (ptr == &common->device_status) {
        if (reject_features) value &= ~VIRTIO_STATUS_FEATURES_OK;
        if (!value && !stuck_reset) {
            for (unsigned i = 0; i < 2; ++i) {
                queue_enabled[i] = 0;
                queue_sizes[i] = queue_max[i];
                queue_vector[i] = VIRTIO_PCI_NO_VECTOR;
            }
            common->msix_config = VIRTIO_PCI_NO_VECTOR;
        }
    }
    *(volatile uint8_t *)ptr = value;
}
static void mmio_write16(volatile void *ptr, uint16_t value) {
    if (ptr == &common->msix_config && value != VIRTIO_PCI_NO_VECTOR && reject_config_vector)
        value = VIRTIO_PCI_NO_VECTOR;
    if (ptr == &common->queue_msix_vector) {
        if (value != VIRTIO_PCI_NO_VECTOR && reject_queue_vector) value = VIRTIO_PCI_NO_VECTOR;
        queue_vector[selected_queue()] = value;
    }
    if (ptr == &common->queue_size) queue_sizes[selected_queue()] = value;
    if (ptr == &common->queue_enable && !reject_enable) queue_enabled[selected_queue()] = value;
    if ((volatile uint8_t *)ptr >= mmio + 0x1000 && (volatile uint8_t *)ptr < mmio + 0x1100) ++notify_writes;
    *(volatile uint16_t *)ptr = value;
}
static void mmio_write32(volatile void *ptr, uint32_t value) {
    if ((reject_table_write == 1 && ptr == (volatile void *)(mmio + 0x4000)) ||
        (reject_table_write == 2 && ptr == (volatile void *)(mmio + 0x4008)) ||
        (reject_table_write == 3 && ptr == (volatile void *)(mmio + 0x401c)) ||
        (reject_table_write == 4 && ptr == (volatile void *)(mmio + 0x400c) && !(value & 1))) return;
    if (pci_only_mmio) { *(volatile uint32_t *)ptr = value; return; }
    if (ptr == &common->guest_feature) {
        CHECK(common->guest_feature_select < 2);
        unsigned shift = common->guest_feature_select * 32;
        accepted = (accepted & ~((uint64_t)UINT32_MAX << shift)) | ((uint64_t)value << shift);
    }
    uint32_t offset = (uintptr_t)ptr - (uintptr_t)common;
    if (offset >= 32 && offset <= 52) {
        unsigned q = selected_queue();
        uint64_t *target = offset < 40 ? &queue_desc[q] : offset < 48 ? &queue_avail[q] : &queue_used[q];
        unsigned shift = (offset & 4) ? 32 : 0;
        *target = (*target & ~((uint64_t)UINT32_MAX << shift)) | ((uint64_t)value << shift);
    }
    *(volatile uint32_t *)ptr = value;
}
static void udelay(uint64_t us) { elapsed_us += us; }

#include "kernel/src/drivers/pci.c"
#include "kernel/src/drivers/virtqueue.c"
#include "kernel/src/drivers/virtio_pci.c"

bool ioapic_is_active(void) { return apic_active; }
uint8_t lapic_get_id(void) { return 7; }
void isr_register_handler(uint8_t vector, isr_handler_t handler) { handlers[vector] = handler; }

bool vmm_map_page(pagemap_t *map, uintptr_t virt, uintptr_t phys, uint64_t flags) {
    CHECK(map == &g_kernel_pagemap && !(phys & (PAGE_SIZE - 1)));
    CHECK(virt == (uintptr_t)PHYS_TO_VIRT(phys));
    CHECK(flags == (VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_CACHE_DISABLE | VMM_FLAG_NO_EXECUTE));
    ++maps;
    return !fail_map || maps != fail_map;
}

static void cap(unsigned pos, unsigned next, unsigned type, unsigned bar, uint32_t offset, uint32_t length) {
    config[pos] = 9;
    config[pos + 1] = next;
    config[pos + 2] = type == 2 ? 20 : 16;
    config[pos + 3] = type;
    config[pos + 4] = bar;
    set32(pos + 8, offset);
    set32(pos + 12, length);
}

static void fixture(void) {
    memset(config, 0, sizeof(config));
    memset(mmio, 0, sizeof(mmio));
    memset(&dev, 0, sizeof(dev));
    memset(probing, 0, sizeof(probing));
    memset(bar_mask, 0, sizeof(bar_mask));
    memset(queue_enabled, 0, sizeof(queue_enabled));
    memset(queue_desc, 0, sizeof(queue_desc));
    memset(queue_avail, 0, sizeof(queue_avail));
    memset(queue_used, 0, sizeof(queue_used));
    memset(msix_routes, 0, sizeof(msix_routes)); /* Simulated reboot, no callbacks in flight. */
    memset(handlers, 0, sizeof(handlers));
    apic_active = true;
    reject_msix_enable = reject_msix_unmask = reject_msix_disable = false;
    reject_config_vector = reject_queue_vector = false;
    pci_only_mmio = false;
    reject_table_write = reject_command_bits = 0;
    config_reads = config_writes = maps = fail_map = 0;
    reset_polls = feature_reads = notify_writes = 0;
    elapsed_us = accepted = 0;
    reject_features = stuck_reset = reject_enable = changing_generation = false;
    force_interleave = false;
    dev.vendor_id = 0x1af4;
    dev.device_id = 0x1050;
    dev.class_code = 3;
    dev.bar[4] = 0x100000000ULL;
    g_hhdm_base = (uintptr_t)mmio - dev.bar[4];
    set32(PCI_BAR4, 4);
    set32(PCI_BAR5, 1);
    bar_mask[4] = 0xffff8004U;
    bar_mask[5] = UINT32_MAX;
    set16(PCI_COMMAND, PCI_COMMAND_IO);
    set16(PCI_STATUS, PCI_STATUS_CAP_LIST | 0xa000);
    config[PCI_CAPABILITY_LIST] = 0x40;
    cap(0x40, 0x50, 1, 4, 0, 56);
    cap(0x50, 0x68, 2, 4, 0x1000, 0x100);
    set32(0x60, 4);
    cap(0x68, 0x78, 3, 4, 0x2000, 1);
    cap(0x78, 0, 4, 4, 0x3000, 64);
    common = (virtio_pci_common_cfg_t *)mmio;
    common->num_queues = 2;
    common->msix_config = VIRTIO_PCI_NO_VECTOR;
    queue_vector[0] = queue_vector[1] = VIRTIO_PCI_NO_VECTOR;
    queue_sizes[0] = queue_max[0] = 256;
    queue_sizes[1] = queue_max[1] = 16;
    queue_notify[0] = 0;
    queue_notify[1] = 3;
    offered = VIRTIO_F_VERSION_1 | (1ULL << 34) | (1ULL << 29) | (1ULL << 28) | 0x21;
}

static void bar_ranges(void) {
    fixture();
    uint32_t saved[64];
    memcpy(saved, config, sizeof(saved));
    CHECK(pci_memory_bar_size(&dev, 4) == sizeof(mmio));
    CHECK(!memcmp(saved, config, sizeof(saved)) && !probing[4] && !probing[5]);
    CHECK(dev.bar_size[4] == sizeof(mmio));
    CHECK(pci_map_bar_range_uc(&dev, 4, 0x1000, 1) == (uintptr_t)mmio + 0x1000 && maps == 1);
    CHECK(pci_map_bar_range_uc(&dev, 4, 0xfff, 2) == (uintptr_t)mmio + 0xfff && maps == 3);
    CHECK(!pci_map_bar_range_uc(&dev, 4, sizeof(mmio), 1));
    CHECK(!pci_map_bar_range_uc(&dev, 4, UINT64_MAX, 4));
    CHECK(!pci_map_bar_range_uc(&dev, 4, 0, 0));
    CHECK(!pci_map_bar_range_uc(&dev, 6, 0, 1));
    CHECK(!pci_memory_bar_size(&dev, 6));
    dev.bar[5] = 1;
    CHECK(!pci_memory_bar_size(&dev, 5));
    fail_map = maps + 1;
    CHECK(!pci_map_bar_range_uc(&dev, 4, 0, 1));
    CHECK(!memcmp(saved, config, sizeof(saved)));
    fixture();
    dev.bar[0] = 0x80000000ULL;
    set32(PCI_BAR0, dev.bar[0]);
    bar_mask[0] = 0xffffc000;
    CHECK(pci_memory_bar_size(&dev, 0) == 16384);
    CHECK(cfg32(PCI_BAR0) == dev.bar[0] && (cfg32(PCI_COMMAND) & 0xffff) == PCI_COMMAND_IO);
    fixture();
    bar_mask[4] = 0xffffa004; /* Not a power-of-two aperture. */
    CHECK(!pci_memory_bar_size(&dev, 4));
    CHECK(cfg32(PCI_BAR4) == 4 && cfg32(PCI_BAR5) == 1);
    fixture();
    dev.bar_size[4] = 32768;
    g_hhdm_base = UINT64_MAX - dev.bar[4] + 1; /* HHDM addition would wrap. */
    CHECK(!pci_map_bar_range_uc(&dev, 4, 0, 1) && !maps);
    g_hhdm_base = 0x0000800000000000ULL - dev.bar[4]; /* Noncanonical VA. */
    CHECK(!pci_map_bar_range_uc(&dev, 4, 0, 1) && !maps);
}

static void discovery_and_lifecycle(void) {
    fixture();
    virtio_pci_t t;
    CHECK(!virtio_pci_open(&t, &dev));
    CHECK(t.common == common && t.notify == mmio + 0x1000 && t.device == mmio + 0x3000);
    CHECK(t.notify_length == 0x100 && t.notify_multiplier == 4 && t.device_length == 64);
    CHECK(maps == 4 && !(cfg32(PCI_COMMAND) & PCI_COMMAND_MASTER));
    CHECK((cfg32(PCI_COMMAND) & 0xffff0000U) == 0xa0100000U);
    CHECK(!virtio_pci_reset(NULL));
    CHECK(!virtio_pci_negotiate(&t, UINT64_MAX, 0));
    CHECK(t.offered_features == offered && t.accepted_features == (VIRTIO_F_VERSION_1 | VIRTIO_F_INDIRECT_DESC | 0x21));
    CHECK(accepted == t.accepted_features && feature_reads == 2);
    CHECK(virtio_pci_negotiate(&t, 0, 0) == -22);
    CHECK(virtio_pci_queue_size(&t, 0) == 256 && virtio_pci_queue_size(&t, 1) == 16);
    CHECK(virtio_pci_queue_size(&t, 2) == -22);
    void *ring = aligned_alloc(16, ALIGN_UP(virtqueue_bytes(8), 16UL));
    virtqueue_slot_t slots[8];
    virtqueue_t q;
    CHECK(ring && !virtqueue_init(&q, 8, ring, 0x12345678000ULL, virtqueue_bytes(8), slots));
    volatile uint16_t *notify = NULL;
    CHECK(!virtio_pci_setup_queue(&t, 1, &q, &notify));
    CHECK(q.indirect);
    CHECK(queue_sizes[1] == 8 && queue_enabled[1] == 1 && notify == (volatile uint16_t *)(mmio + 0x100c));
    CHECK(queue_desc[1] == q.desc_phys && queue_avail[1] == q.avail_phys && queue_used[1] == q.used_phys);
    CHECK(virtio_pci_setup_queue(&t, 1, &q, &notify) == -22);
    CHECK(!virtio_pci_start(&t) && t.started && (cfg32(PCI_COMMAND) & PCI_COMMAND_MASTER));
    CHECK(virtio_pci_queue_size(&t, 0) == -22 && virtio_pci_start(&t) == -22);
    virtio_pci_notify((volatile uint16_t *)(mmio + 0x100c), 1);
    CHECK(notify_writes == 1 && *(uint16_t *)(mmio + 0x100c) == 1);
    for (unsigned i = 0; i < 64; ++i) mmio[0x3000 + i] = i;
    uint8_t bytes[64];
    for (unsigned i = 0; i < 64; i += 8)
        CHECK(!virtio_pci_read_device(&t, i, bytes + i, 8));
    CHECK(!memcmp(bytes, mmio + 0x3000, sizeof(bytes)));
    for (size_t size = 1; size <= 8; size *= 2) {
        CHECK(!virtio_pci_read_device(&t, 4, bytes + 1, size)); /* Unaligned CPU buffer is OK. */
        CHECK(!memcmp(bytes + 1, mmio + 0x3004, size));
    }
    CHECK(virtio_pci_read_device(&t, 1, bytes, 4) == -22);
    CHECK(virtio_pci_read_device(&t, 0, bytes, 0) == -22);
    CHECK(virtio_pci_read_device(&t, 0, bytes, 3) == -22);
    CHECK(virtio_pci_read_device(&t, 64, bytes, 1) == -22);
    CHECK(virtio_pci_read_device(&t, UINT32_MAX, bytes, 1) == -22);
    changing_generation = true;
    CHECK(virtio_pci_read_device(&t, 0, bytes, 1) == -11);
    changing_generation = false;
    CHECK(virtio_pci_close(&t) && !t.pci && !t.common && !queue_enabled[1]);
    CHECK((cfg32(PCI_COMMAND) & 0xffff) == PCI_COMMAND_IO && !common->device_status);
    free(ring);
}

static void malformed_capabilities(void) {
    for (unsigned test = 0; test < 19; ++test) {
        fixture();
        switch (test) {
        case 0: config[0x79] = 0x40; break; /* Cycle. */
        case 1: config[0x41] = 0x20; break;
        case 2: config[0x41] = 0x51; break;
        case 3: config[0x42] = 15; break;
        case 4: config[0x52] = 19; break;
        case 5: config[0x42] = 255; break;
        case 6: config[0x44] = 6; break;
        case 7: dev.bar_is_io[4] = true; break;
        case 8: set32(0x48, 1); break;
        case 9: set32(0x4c, 55); break;
        case 10: set32(0x58, sizeof(mmio) - 2); break;
        case 11: set32(0x58, UINT32_MAX - 1); break;
        case 12: config[0x7b] = 0; break; /* Optional unknown type, then no ISR. */
        case 13: config[0x6b] = 0; break;
        case 14: set32(0x58, 32); break; /* Common/notify overlap. */
        case 15: config[0x41] = 0x44; break; /* Next header inside the first capability. */
        case 16: set32(0x60, 3); break; /* Unaligned notification stride. */
        case 17: config[0x79] = 0xfc; config[0xfc] = 9; config[0xfe] = 16; break;
        case 18: set32(0x74, 0); break; /* Missing ISR bytes. */
        }
        virtio_pci_t t;
        int rc = virtio_pci_open(&t, &dev);
        if (test == 12) { /* Device configuration is optional. */
            CHECK(!rc && !t.device && !t.device_length);
            CHECK(virtio_pci_close(&t));
        } else {
            CHECK(rc < 0 && !t.pci && !maps && config_reads < 300);
            CHECK((cfg32(PCI_COMMAND) & 0xffff) == PCI_COMMAND_IO);
        }
    }
    fixture();
    fail_map = 2;
    virtio_pci_t t;
    CHECK(virtio_pci_open(&t, &dev) == -12 && !t.pci);
    CHECK((cfg32(PCI_COMMAND) & 0xffff) == PCI_COMMAND_IO);
    fixture();
    config[PCI_CAPABILITY_LIST] = 0;
    CHECK(virtio_pci_open(&t, &dev) == -19 && !t.pci);
    /* Alternative capabilities are legal. Preserve the first valid region. */
    fixture();
    config[0x79] = 0x90;
    cap(0x90, 0, VIRTIO_PCI_CAP_COMMON_CFG, 4, 0x4000, 56);
    CHECK(!virtio_pci_open(&t, &dev) && t.common == common);
    CHECK(virtio_pci_close(&t));
}

static void rejected_operations(void) {
    for (unsigned test = 0; test < 8; ++test) {
        fixture();
        virtio_pci_t t;
        CHECK(!virtio_pci_open(&t, &dev));
        if (test == 0) offered &= ~VIRTIO_F_VERSION_1;
        if (test == 1) reject_features = true;
        if (test < 3) {
            uint64_t required = test == 2 ? 1ULL << 29 : 0;
            CHECK(virtio_pci_negotiate(&t, UINT64_MAX, required) == -19 && !t.negotiated);
            CHECK(common->device_status & VIRTIO_STATUS_FAILED);
            CHECK(virtio_pci_queue_size(&t, 0) == -22);
        } else {
            CHECK(!virtio_pci_negotiate(&t, 0, 0));
            void *ring = aligned_alloc(16, ALIGN_UP(virtqueue_bytes(8), 16UL));
            virtqueue_slot_t slots[8];
            virtqueue_t q;
            CHECK(ring && !virtqueue_init(&q, 8, ring, 0, virtqueue_bytes(8), slots));
            if (test == 3) queue_notify[1] = 64; /* Exactly beyond notify range. */
            if (test == 4) { queue_notify[1] = 65535; t.notify_multiplier = UINT32_MAX - 1; }
            if (test == 5) queue_sizes[1] = 4;
            if (test == 6) reject_enable = true;
            if (test == 7) queue_sizes[1] = 3;
            volatile uint16_t *notify = (volatile uint16_t *)1;
            CHECK(virtio_pci_setup_queue(&t, 1, &q, &notify) < 0 && !notify);
            CHECK(!queue_enabled[1]);
            free(ring);
        }
        CHECK(virtio_pci_close(&t));
    }
    fixture();
    virtio_pci_t t;
    set16(PCI_COMMAND, PCI_COMMAND_IO | PCI_COMMAND_MASTER);
    CHECK(!virtio_pci_open(&t, &dev));
    stuck_reset = true;
    CHECK(!virtio_pci_close(&t) && !t.common);
    CHECK(elapsed_us == 100000 && reset_polls == 10000);
    CHECK(!(cfg32(PCI_COMMAND) & PCI_COMMAND_MASTER));
}

static void *config_worker(void *arg) {
    uint8_t offset = 0xc0 + (uintptr_t)arg * 4;
    for (unsigned i = 0; i < 10000; ++i) {
        uint32_t value = ((uint32_t)offset << 24) | (i << 8) | 0xa5;
        pci_write32(0, 0, 0, offset, value);
        CHECK(pci_read32(0, 0, 0, offset) == value);
        CHECK(pci_read16(0, 0, 0, offset + 2) == (value >> 16));
        CHECK(pci_read8(0, 0, 0, offset) == 0xa5);
        pci_write16(0, 0, 0, offset + 2, 0x1234);
        pci_write8(0, 0, 0, offset + 1, 0x56);
        CHECK(pci_read32(0, 0, 0, offset) == 0x123456a5);
    }
    return NULL;
}

static void concurrent_config(void) {
    fixture();
    force_interleave = true;
    pthread_t threads[4];
    for (uintptr_t i = 0; i < 4; ++i) CHECK(!pthread_create(&threads[i], NULL, config_worker, (void *)i));
    for (unsigned i = 0; i < 4; ++i) CHECK(!pthread_join(threads[i], NULL));
    force_interleave = false;
}

static void msix_fixture(unsigned entries) {
    fixture();
    config[0x79] = 0x90;
    config[0x90] = PCI_CAP_ID_MSIX;
    set16(0x92, entries - 1);
    set32(0x94, 0x4000 | 4);
    set32(0x98, 0x7000 | 4);
}

static void count_interrupt(void *arg) { ++*(unsigned *)arg; }

static void deliver(unsigned vector) {
    CHECK(vector < 256 && handlers[vector]);
    interrupt_frame_t frame = { .int_no = vector };
    handlers[vector](&frame);
}

static void msix_lifecycle(void) {
    msix_fixture(4);
    unsigned calls = 0;
    CHECK(pci_enable_msix(NULL, count_interrupt, &calls) == -22);
    CHECK(pci_enable_msix(&dev, NULL, &calls) == -22);
    CHECK(!pci_disable_msix(NULL));
    apic_active = false;
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == -19);
    apic_active = true;
    int vector = pci_enable_msix(&dev, count_interrupt, &calls);
    CHECK(vector == MSIX_BASE && (cfg32(0x90) >> 16) == (MSIX_ENABLE | 3));
    CHECK((cfg32(PCI_COMMAND) & 0xffff) == (PCI_COMMAND_IO | PCI_COMMAND_MMIO | PCI_COMMAND_INTX_DISABLE));
    CHECK((cfg32(PCI_COMMAND) >> 16) == (PCI_STATUS_CAP_LIST | 0xa000));
    uint32_t *table = (uint32_t *)(mmio + 0x4000);
    CHECK(table[0] == (0xfee00000U | (7U << 12)) && !table[1] && table[2] == (unsigned)vector && !table[3]);
    for (unsigned i = 1; i < 4; ++i) CHECK(table[4 * i + 3] & 1);
    deliver(vector);
    CHECK(calls == 1);
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == -16);
    /* Restore only the command bits MSI-X owns, not a later bus-master change. */
    set16(PCI_COMMAND, (cfg32(PCI_COMMAND) & 0xffff) | PCI_COMMAND_MASTER);
    CHECK(pci_disable_msix(&dev));
    CHECK((cfg32(0x90) >> 16) == 3 && (table[3] & 1));
    CHECK((cfg32(PCI_COMMAND) & 0xffff) == (PCI_COMMAND_IO | PCI_COMMAND_MASTER));
    deliver(vector); /* Late message must not use the detached callback/arg. */
    CHECK(calls == 1 && pci_disable_msix(&dev));
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == vector);
    deliver(vector);
    CHECK(calls == 2 && pci_disable_msix(&dev));

    msix_fixture(2048);
    set32(0x94, 4); /* Whole 32-KiB BAR; relocate VirtIO windows for this PCI-only test. */
    config[PCI_CAPABILITY_LIST] = 0x90;
    set32(0x98, 4 | 0x7000); /* PBA would overlap table: reject before mapping/writing. */
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == -22 && !maps);
    /* Maximum table size, separate PBA BAR, no VirtIO register windows. */
    config[PCI_CAPABILITY_LIST] = 0x90;
    dev.bar[0] = dev.bar[4] + sizeof(mmio);
    dev.bar_size[0] = PAGE_SIZE;
    set32(PCI_BAR0, (uint32_t)dev.bar[0] | 4);
    set32(PCI_BAR1, dev.bar[0] >> 32);
    set32(0x98, 0);
    pci_only_mmio = true;
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == MSIX_BASE);
    table = (uint32_t *)mmio;
    CHECK(!table[3]);
    for (unsigned i = 1; i < 2048; ++i) CHECK(table[4 * i + 3] & 1);
    CHECK(pci_disable_msix(&dev));
    msix_fixture(4);
    set16(PCI_COMMAND, PCI_COMMAND_INTX_DISABLE | PCI_COMMAND_MMIO);
    set16(0x92, 3 | MSIX_MASK_ALL);
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == MSIX_BASE);
    CHECK(pci_disable_msix(&dev));
    CHECK((cfg32(PCI_COMMAND) & 0xffff) == (PCI_COMMAND_INTX_DISABLE | PCI_COMMAND_MMIO));
    CHECK((cfg32(0x90) >> 16) == (3 | MSIX_MASK_ALL));
}

static void msix_invalid_and_rollback(void) {
    for (unsigned test = 0; test < 27; ++test) {
        msix_fixture(4);
        switch (test) {
        case 0: config[0x91] = 0x40; break; /* Cycle after the matching capability. */
        case 1: config[0x79] = 0x91; break;
        case 2: config[0x79] = 0xf8; config[0xf8] = PCI_CAP_ID_MSIX; break;
        case 3: set32(0x94, 0x4000 | 6); break;
        case 4: set32(0x98, 0x7000 | 6); break;
        case 5: set32(0x94, 0x7ff8 | 4); break;
        case 6: set32(0x98, 0x8000 | 4); break;
        case 7: set32(0x98, 0x4000 | 4); break;
        case 8: dev.bar_is_io[4] = true; break;
        case 9: set32(0x94, 5); dev.bar[5] = 1; break; /* High half of 64-bit BAR. */
        case 10: set16(0x92, MSIX_ENABLE | 3); break;
        case 11: config[0x91] = 0xa0; config[0xa0] = PCI_CAP_ID_MSI; set16(0xa2, 1); break;
        case 12: config[0x91] = 0x94; config[0x94] = PCI_CAP_ID_MSI; break; /* Overlapping headers. */
        case 13: config[0x91] = 0xa0; config[0xa0] = PCI_CAP_ID_MSIX; break;
        case 14: set32(0x94, 4); break; /* Table aliases common configuration. */
        case 15: set32(0x98, 0x1000 | 4); break; /* PBA aliases notification region. */
        case 16: fail_map = 1; break;
        case 17: fail_map = 2; break;
        case 18: reject_msix_enable = true; break;
        case 19: reject_msix_unmask = true; break;
        case 20: config[0x79] = 0; break;
        case 21: reject_table_write = 1; break;
        case 22: reject_table_write = 2; break;
        case 23: reject_table_write = 3; break;
        case 24: reject_table_write = 4; break;
        case 25: reject_command_bits = PCI_COMMAND_MMIO; break;
        case 26: reject_command_bits = PCI_COMMAND_INTX_DISABLE; break;
        }
        unsigned calls = 0;
        int rc = pci_enable_msix(&dev, count_interrupt, &calls);
        CHECK(rc < 0 && !calls);
        if (handlers[MSIX_BASE]) { deliver(MSIX_BASE); CHECK(!calls); }
        CHECK((cfg32(PCI_COMMAND) & 0xffff) == PCI_COMMAND_IO);
        if (test != 10) CHECK(!(cfg32(0x90) & ((uint32_t)MSIX_ENABLE << 16)));
        if (test < 16 || test == 20) CHECK(!maps);
        if (test >= 18 && test != 20) {
            reject_msix_enable = reject_msix_unmask = false;
            reject_table_write = reject_command_bits = 0;
            CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == MSIX_BASE);
            deliver(MSIX_BASE); /* A failed first enable must still install the dispatcher. */
            CHECK(calls == 1 && pci_disable_msix(&dev));
        }
    }
    msix_fixture(4);
    unsigned calls = 0;
    CHECK(pci_enable_msix(&dev, count_interrupt, &calls) == MSIX_BASE);
    reject_msix_disable = true;
    CHECK(!pci_disable_msix(&dev));
    deliver(MSIX_BASE);
    CHECK(!calls && (cfg32(PCI_COMMAND) & PCI_COMMAND_INTX_DISABLE));
    reject_msix_disable = false;
    CHECK(pci_disable_msix(&dev));
}

static bool irq_entered, irq_release, disable_finished;
static void delayed_interrupt(void *arg) {
    __atomic_store_n(&irq_entered, true, __ATOMIC_RELEASE);
    /* Controlled model delay: ensure disable waits for an in-flight callback. */
    while (!__atomic_load_n(&irq_release, __ATOMIC_ACQUIRE)) sched_yield();
    count_interrupt(arg);
}
static void *interrupt_worker(void *arg) { deliver((uintptr_t)arg); return NULL; }
static void *disable_worker(void *arg) {
    CHECK(pci_disable_msix(arg));
    __atomic_store_n(&disable_finished, true, __ATOMIC_RELEASE);
    return NULL;
}

static void msix_callback_lifetime(void) {
    msix_fixture(4);
    unsigned calls = 0;
    irq_entered = irq_release = disable_finished = false;
    int vector = pci_enable_msix(&dev, delayed_interrupt, &calls);
    CHECK(vector == MSIX_BASE);
    pthread_t irq_thread, disable_thread;
    CHECK(!pthread_create(&irq_thread, NULL, interrupt_worker, (void *)(uintptr_t)vector));
    while (!__atomic_load_n(&irq_entered, __ATOMIC_ACQUIRE)) sched_yield();
    CHECK(!pthread_create(&disable_thread, NULL, disable_worker, &dev));
    /* Disable owns the lifecycle lock when it reaches callback synchronization. */
    while (spinlock_try_acquire(&g_msix_lock)) { spinlock_release(&g_msix_lock); sched_yield(); }
    CHECK(!__atomic_load_n(&disable_finished, __ATOMIC_ACQUIRE));
    __atomic_store_n(&irq_release, true, __ATOMIC_RELEASE);
    CHECK(!pthread_join(irq_thread, NULL) && !pthread_join(disable_thread, NULL));
    CHECK(calls == 1 && __atomic_load_n(&disable_finished, __ATOMIC_ACQUIRE));
    deliver(vector);
    CHECK(calls == 1);
}

static void msix_vector_ownership(void) {
    msix_fixture(4);
    pci_device_t devices[MSIX_ROUTES + 1];
    unsigned calls = 0;
    for (unsigned i = 0; i <= MSIX_ROUTES; ++i) {
        devices[i] = dev;
        devices[i].bus = i / 32;
        devices[i].slot = i % 32;
        int vector = pci_enable_msix(&devices[i], count_interrupt, &calls);
        if (i == MSIX_ROUTES) CHECK(vector == -28);
        else {
            CHECK(vector == (int)(MSIX_BASE + i));
            CHECK(pci_disable_msix(&devices[i]));
            deliver(vector);
            CHECK(!calls);
        }
    }
    CHECK(pci_enable_msix(&devices[0], count_interrupt, &calls) == MSIX_BASE);
    deliver(MSIX_BASE);
    CHECK(calls == 1 && pci_disable_msix(&devices[0]));
}

static void transport_msix(void) {
    for (unsigned test = 0; test < 8; ++test) {
        msix_fixture(4);
        virtio_pci_t t;
        CHECK(!virtio_pci_open(&t, &dev) && virtio_pci_reset(&t));
        CHECK(!virtio_pci_negotiate(&t, 0, 0));
        unsigned calls = 0;
        CHECK(virtio_pci_enable_msix(&t, 0, count_interrupt, &calls) == -22); /* No queue yet. */
        void *ring = aligned_alloc(16, ALIGN_UP(virtqueue_bytes(8), 16UL));
        virtqueue_slot_t slots[8];
        virtqueue_t q;
        CHECK(ring && !virtqueue_init(&q, 8, ring, 0x10000, virtqueue_bytes(8), slots));
        volatile uint16_t *notify;
        CHECK(!virtio_pci_setup_queue(&t, 0, &q, &notify));
        if (test == 1) reject_config_vector = true;
        if (test == 2) reject_queue_vector = true;
        if (test == 3) apic_active = false;
        if (test == 5) reject_config_vector = reject_msix_disable = true;
        if (test == 7) set16(0x92, 3 | MSIX_ENABLE); /* A different IRQ owner. */
        int vector = virtio_pci_enable_msix(&t, 0, count_interrupt, &calls);
        if (test == 5 || test == 7) {
            CHECK(vector < 0 && !t.negotiated && virtio_pci_start(&t) == -22);
            CHECK(t.msix_enabled == (test == 5));
            if (test == 5) {
                deliver(MSIX_BASE);
                CHECK(!calls); /* Refusing hardware disable must not retain callback/arg. */
                reject_msix_disable = reject_config_vector = false;
            } else {
                CHECK((cfg32(0x90) >> 16) == (3 | MSIX_ENABLE)); /* Do not take over another owner. */
                set16(0x92, 3);
            }
            CHECK(virtio_pci_close(&t));
            free(ring);
            continue;
        } else if (test > 0 && test < 4) {
            CHECK(vector < 0 && !t.msix_enabled && t.negotiated);
            CHECK(common->msix_config == VIRTIO_PCI_NO_VECTOR && queue_vector[0] == VIRTIO_PCI_NO_VECTOR);
            CHECK(!(cfg32(0x90) & ((uint32_t)MSIX_ENABLE << 16)));
        } else {
            CHECK(vector == MSIX_BASE && t.msix_enabled && !common->msix_config && !queue_vector[0]);
            CHECK(queue_vector[1] == VIRTIO_PCI_NO_VECTOR);
            deliver(vector);
            CHECK(calls == 1);
        }
        CHECK(q.avail->flags == VRING_AVAIL_F_NO_INTERRUPT); /* Caller controls suppression. */
        CHECK(!virtio_pci_start(&t));
        CHECK(virtio_pci_enable_msix(&t, 0, count_interrupt, &calls) == -22);
        if (test == 6) {
            reject_msix_disable = true;
            CHECK(!virtio_pci_reset(&t) && t.msix_enabled && !t.negotiated);
            deliver(vector);
            CHECK(calls == 1);
            reject_msix_disable = false;
            CHECK(virtio_pci_reset(&t) && !t.msix_enabled);
        }
        if (test == 4) stuck_reset = true;
        CHECK(virtio_pci_close(&t) == (test != 4));
        if (vector >= 0) { deliver(vector); CHECK(calls == 1); }
        CHECK(!(cfg32(0x90) & ((uint32_t)MSIX_ENABLE << 16)) && !t.common);
        free(ring);
    }
}

int main(void) {
    bar_ranges();
    discovery_and_lifecycle();
    malformed_capabilities();
    rejected_operations();
    concurrent_config();
    msix_lifecycle();
    msix_invalid_and_rollback();
    msix_callback_lifetime();
    msix_vector_ownership();
    transport_msix();
    puts("PASS: VirtIO PCI BARs/capabilities, features, queues, notify, config, reset, MSI-X validation/routing/rollback, callback lifetime, 4-CPU PCI access");
    return 0;
}
