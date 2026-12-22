/*
 * SzpontOS - PCI Bus Enumerator & Device Manager
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/pci.h>
#include <drivers/ioapic.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/io.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/string.h>
#include <kernel/spinlock.h>

static pci_device_t *g_pci_devices = NULL;
/* CF8 selects a register globally, not per CPU. Serialize the complete
 * address/data transaction, including interrupt-context accesses. */
static spinlock_t g_pci_config_lock = SPINLOCK_INIT;

static uint32_t pci_config_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    return (uint32_t)((1U << 31) | ((uint32_t)bus << 16) | ((uint32_t)(slot & 0x1F) << 11) |
                      ((uint32_t)(func & 0x07) << 8) | (offset & 0xFC));
}

static uint32_t pci_read32_unlocked(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    return inl(PCI_CONFIG_DATA);
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_pci_config_lock, &flags);
    uint32_t value = pci_read32_unlocked(bus, slot, func, offset);
    spinlock_release_irqrestore(&g_pci_config_lock, flags);
    return value;
}

uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    return (uint16_t)(pci_read32(bus, slot, func, offset) >> ((offset & 2) * 8));
}

uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    return (uint8_t)(pci_read32(bus, slot, func, offset) >> ((offset & 3) * 8));
}

static void pci_write32_unlocked(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outl(PCI_CONFIG_DATA, val);
}

static void pci_write16_unlocked(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outw((uint16_t)(PCI_CONFIG_DATA + (offset & 2)), val);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_pci_config_lock, &flags);
    pci_write32_unlocked(bus, slot, func, offset, val);
    spinlock_release_irqrestore(&g_pci_config_lock, flags);
}

void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_pci_config_lock, &flags);
    pci_write16_unlocked(bus, slot, func, offset, val);
    spinlock_release_irqrestore(&g_pci_config_lock, flags);
}

void pci_write8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint8_t val) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_pci_config_lock, &flags);
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outb((uint16_t)(PCI_CONFIG_DATA + (offset & 3)), val);
    spinlock_release_irqrestore(&g_pci_config_lock, flags);
}

uint64_t pci_memory_bar_size(pci_device_t *dev, unsigned bar_idx) {
    if (!dev || bar_idx >= 6 || !dev->bar[bar_idx] || dev->bar_is_io[bar_idx]) return 0;
    uint64_t flags, size = 0;
    spinlock_acquire_irqsave(&g_pci_config_lock, &flags);
    uint8_t bus = dev->bus, slot = dev->slot, func = dev->func;
    unsigned layout = (pci_read32_unlocked(bus, slot, func, PCI_HEADER_TYPE) >> 16) & 0x7f;
    unsigned bars = layout == 0 ? 6 : layout == 1 ? 2 : 0;
    if (bar_idx >= bars) goto out;
    /* Reject the high dword of a 64-bit BAR, even with stale caller metadata. */
    for (unsigned i = 0; i < bar_idx; ++i) {
        uint32_t bar = pci_read32_unlocked(bus, slot, func, PCI_BAR0 + i * 4);
        if (!(bar & 1) && (bar & 6) == 4 && ++i == bar_idx) goto out;
    }
    uint8_t reg = PCI_BAR0 + bar_idx * 4;
    uint32_t low = pci_read32_unlocked(bus, slot, func, reg);
    bool wide = (low & 6) == 4;
    if ((low & 1) || ((low & 6) != 0 && !wide) || (wide && bar_idx + 1 >= bars)) goto out;
    uint32_t high = wide ? pci_read32_unlocked(bus, slot, func, reg + 4) : 0;
    uint64_t base = ((uint64_t)high << 32) | (low & ~15U);
    if (base != dev->bar[bar_idx]) goto out;
    size = dev->bar_size[bar_idx];
    if (!size) {
        uint16_t command = pci_read32_unlocked(bus, slot, func, PCI_COMMAND);
        pci_write16_unlocked(bus, slot, func, PCI_COMMAND, command & ~(PCI_COMMAND_IO | PCI_COMMAND_MMIO));
        (void)pci_read32_unlocked(bus, slot, func, PCI_COMMAND);
        pci_write32_unlocked(bus, slot, func, reg, UINT32_MAX);
        if (wide) pci_write32_unlocked(bus, slot, func, reg + 4, UINT32_MAX);
        uint64_t mask = pci_read32_unlocked(bus, slot, func, reg) & ~15U;
        mask |= (uint64_t)(wide ? pci_read32_unlocked(bus, slot, func, reg + 4) : UINT32_MAX) << 32;
        if (wide) pci_write32_unlocked(bus, slot, func, reg + 4, high);
        pci_write32_unlocked(bus, slot, func, reg, low);
        pci_write16_unlocked(bus, slot, func, PCI_COMMAND, command);
        size = ~mask + 1;
    }
    if (!size || (size & (size - 1)) || (base & (size - 1)) || (!wide && size > (1ULL << 32))) {
        size = 0;
        goto out;
    }
    dev->bar_size[bar_idx] = size;
out:
    spinlock_release_irqrestore(&g_pci_config_lock, flags);
    return size;
}

uintptr_t pci_map_bar_range_uc(pci_device_t *dev, unsigned bar_idx, uint64_t offset, size_t length) {
    if (!length || length > 16 * 1024 * 1024) return 0;
    uint64_t size = pci_memory_bar_size(dev, bar_idx);
    if (!size || offset > size || length > size - offset) return 0;
    uintptr_t base = dev->bar[bar_idx];
    uint64_t max_phys = PHYS_ADDR_MASK | (PAGE_SIZE - 1);
    if (base > max_phys || offset > max_phys - base || length - 1 > max_phys - base - offset) return 0;
    uintptr_t start = base + offset;
    uintptr_t first = ALIGN_DOWN(start, PAGE_SIZE);
    uintptr_t end = ALIGN_UP(start + length, PAGE_SIZE);
    if (end - 1 > UINT64_MAX - g_hhdm_base) return 0;
    uintptr_t virt = (uintptr_t)PHYS_TO_VIRT(first);
    uintptr_t last_virt = (uintptr_t)PHYS_TO_VIRT(end - 1);
    if (((virt >> 47) != 0 && (virt >> 47) != 0x1ffff) ||
        ((last_virt >> 47) != 0 && (last_virt >> 47) != 0x1ffff)) return 0;
    for (uintptr_t phys = first; phys < end; phys += PAGE_SIZE) {
        if (!vmm_map_page(&g_kernel_pagemap, (uintptr_t)PHYS_TO_VIRT(phys), phys,
                          VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_CACHE_DISABLE | VMM_FLAG_NO_EXECUTE))
            return 0;
    }
    return (uintptr_t)PHYS_TO_VIRT(start);
}

void pci_enable_bus_mastering(pci_device_t *dev) {
    if (!dev)
        return;
    uint16_t cmd = pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    cmd |= (PCI_COMMAND_MASTER | PCI_COMMAND_MMIO | PCI_COMMAND_IO);
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, cmd);
}

static void pci_scan_function(uint8_t bus, uint8_t slot, uint8_t func) {
    uint16_t vendor_id = pci_read16(bus, slot, func, PCI_VENDOR_ID);
    if (vendor_id == 0xFFFF || vendor_id == 0x0000)
        return;

    uint16_t device_id = pci_read16(bus, slot, func, PCI_DEVICE_ID);
    uint8_t class_code = pci_read8(bus, slot, func, PCI_CLASS);
    uint8_t subclass = pci_read8(bus, slot, func, PCI_SUBCLASS);
    uint8_t prog_if = pci_read8(bus, slot, func, PCI_PROG_IF);
    uint8_t irq = pci_read8(bus, slot, func, PCI_INTERRUPT_LINE);

    pci_device_t *dev = (pci_device_t *)kmalloc(sizeof(pci_device_t));
    if (!dev)
        return;
    memset(dev, 0, sizeof(pci_device_t));

    dev->bus = bus;
    dev->slot = slot;
    dev->func = func;
    dev->vendor_id = vendor_id;
    dev->device_id = device_id;
    dev->class_code = class_code;
    dev->subclass = subclass;
    dev->prog_if = prog_if;
    dev->irq = irq;

    /* Probe BARs & sizes (handling 64-bit Memory BARs; skip command toggle on live display/bridge devices) */
    uint8_t header_layout = pci_read8(bus, slot, func, PCI_HEADER_TYPE) & 0x7F;
    int max_bars = (header_layout == 0) ? 6 : ((header_layout == 1) ? 2 : 0);
    bool probe_size = (class_code != 0x03 && class_code != 0x06);
    uint16_t orig_cmd = 0;
    if (probe_size) {
        orig_cmd = pci_read16(bus, slot, func, PCI_COMMAND);
        pci_write16(bus, slot, func, PCI_COMMAND, orig_cmd & ~(PCI_COMMAND_IO | PCI_COMMAND_MMIO));
    }

    for (int b = 0; b < max_bars; b++) {
        uint8_t bar_offset = (uint8_t)(PCI_BAR0 + b * 4);
        uint32_t bar_val = pci_read32(bus, slot, func, bar_offset);
        if (!bar_val) {
            dev->bar[b] = 0;
            dev->bar_size[b] = 0;
            dev->bar_is_io[b] = false;
            continue;
        }

        if (bar_val & 1) {
            /* I/O Space BAR (32-bit) */
            dev->bar[b] = bar_val & ~0x3ULL;
            dev->bar_is_io[b] = true;
            if (probe_size) {
                pci_write32(bus, slot, func, bar_offset, 0xFFFFFFFFU);
                uint32_t mask = pci_read32(bus, slot, func, bar_offset) & ~0x3U;
                pci_write32(bus, slot, func, bar_offset, bar_val);
                dev->bar_size[b] = mask ? (uint64_t)((~mask + 1U) & 0xFFFFU) : 0;
            }
        } else {
            /* Memory Space BAR */
            uintptr_t bar_addr = bar_val & ~0xFULL;
            bool is_64 = ((bar_val & 0x06) == 0x04 && b < max_bars - 1);
            uint32_t bar_high = 0;
            if (is_64) {
                bar_high = pci_read32(bus, slot, func, (uint8_t)(PCI_BAR0 + (b + 1) * 4));
                bar_addr |= ((uint64_t)bar_high << 32);
            }
            dev->bar[b] = bar_addr;
            dev->bar_is_io[b] = false;
            if (probe_size) {
                pci_write32(bus, slot, func, bar_offset, 0xFFFFFFFFU);
                uint32_t lo_mask = pci_read32(bus, slot, func, bar_offset) & ~0xFU;
                uint32_t hi_mask = 0xFFFFFFFFU;
                if (is_64) {
                    pci_write32(bus, slot, func, (uint8_t)(bar_offset + 4), 0xFFFFFFFFU);
                    hi_mask = pci_read32(bus, slot, func, (uint8_t)(bar_offset + 4));
                    pci_write32(bus, slot, func, (uint8_t)(bar_offset + 4), bar_high);
                }
                pci_write32(bus, slot, func, bar_offset, bar_val);
                uint64_t full_mask = ((uint64_t)hi_mask << 32) | lo_mask;
                dev->bar_size[b] = full_mask ? (~full_mask + 1ULL) : 0;
            }
            if (is_64) {
                b++;
                dev->bar[b] = 0;
                dev->bar_is_io[b] = false;
                dev->bar_size[b] = 0;
            }
        }
    }

    if (probe_size) {
        pci_write16(bus, slot, func, PCI_COMMAND, orig_cmd);
    }

    dev->next = g_pci_devices;
    g_pci_devices = dev;

    klog_info("PCI: %02x:%02x.%d [0x%04x:0x%04x] class 0x%02x:0x%02x (IRQ %d, BAR0: 0x%lx)", bus, slot, func, vendor_id,
              device_id, class_code, subclass, irq, dev->bar[0]);
}

static void pci_scan_bus(uint8_t bus) {
    for (uint8_t slot = 0; slot < 32; slot++) {
        uint16_t vendor_id = pci_read16(bus, slot, 0, PCI_VENDOR_ID);
        if (vendor_id == 0xFFFF || vendor_id == 0x0000)
            continue;

        uint8_t header_type = pci_read8(bus, slot, 0, PCI_HEADER_TYPE);
        pci_scan_function(bus, slot, 0);

        if (header_type & 0x80) {
            /* Multi-function device */
            for (uint8_t func = 1; func < 8; func++) {
                if (pci_read16(bus, slot, func, PCI_VENDOR_ID) != 0xFFFF) {
                    pci_scan_function(bus, slot, func);
                }
            }
        }
    }
}

void pci_init(void) {
    g_pci_devices = NULL;
    klog_info("PCI: Enumerating PCI bus devices...");

    for (uint16_t bus = 0; bus < 256; bus++) {
        pci_scan_bus((uint8_t)bus);
    }
}

pci_device_t *pci_find_device(uint16_t vendor_id, uint16_t device_id) {
    for (pci_device_t *cur = g_pci_devices; cur != NULL; cur = cur->next) {
        if (cur->vendor_id == vendor_id && (device_id == 0xFFFF || cur->device_id == device_id)) {
            return cur;
        }
    }
    return NULL;
}

pci_device_t *pci_find_class(uint8_t class_code, uint8_t subclass) {
    for (pci_device_t *cur = g_pci_devices; cur != NULL; cur = cur->next) {
        if (cur->class_code == class_code && (subclass == 0xFF || cur->subclass == subclass)) {
            return cur;
        }
    }
    return NULL;
}

pci_device_t *pci_get_device_list(void) {
    return g_pci_devices;
}

void pci_set_intx(pci_device_t *dev, bool enable) {
    if (!dev)
        return;
    uint16_t cmd = pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    if (enable)
        cmd &= (uint16_t)~PCI_COMMAND_INTX_DISABLE;
    else
        cmd |= PCI_COMMAND_INTX_DISABLE;
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, cmd);
}

uint8_t pci_find_capability(pci_device_t *dev, uint8_t cap_id) {
    if (!dev)
        return 0;
    uint16_t status = pci_read16(dev->bus, dev->slot, dev->func, PCI_STATUS);
    if (!(status & PCI_STATUS_CAP_LIST))
        return 0;
    uint8_t ptr = pci_read8(dev->bus, dev->slot, dev->func, PCI_CAPABILITY_LIST) & 0xFC;
    for (int step = 0; step < 48 && ptr >= 0x40; step++) {
        uint8_t id = pci_read8(dev->bus, dev->slot, dev->func, ptr);
        if (id == cap_id)
            return ptr;
        ptr = pci_read8(dev->bus, dev->slot, dev->func, (uint8_t)(ptr + 1)) & 0xFC;
    }
    return 0;
}

bool pci_enable_msi(pci_device_t *dev, uint8_t vector) {
    if (!dev)
        return false;
    uint8_t cap = pci_find_capability(dev, PCI_CAP_ID_MSI);
    if (!cap)
        return false;

    uint16_t ctrl = pci_read16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 2));
    bool is_64bit = (ctrl & (1U << 7)) != 0;
    bool has_pvm = (ctrl & (1U << 8)) != 0;
    uint32_t msg_addr = 0xFEE00000U | ((uint32_t)lapic_get_id() << 12);

    pci_write32(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 4), msg_addr);
    if (is_64bit) {
        pci_write32(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 8), 0);
        pci_write16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 12), vector);
        if (has_pvm)
            pci_write32(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 16), 0);
    } else {
        pci_write16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 8), vector);
        if (has_pvm)
            pci_write32(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 12), 0);
    }

    /* Program single-message mode (MME bits [6:4] = 0) and enable MSI (bit 0). */
    ctrl &= ~(0x7U << 4);
    ctrl |= 0x0001U;
    pci_write16(dev->bus, dev->slot, dev->func, (uint8_t)(cap + 2), ctrl);
    pci_set_intx(dev, false);
    return true;
}

/* Reserve 0x60..0x7f for MSI-X, separate from the PIC, xHCI and AHCI.
 * Keep vector ownership even after disable: a posted message can remain in
 * the LAPIC after the device is masked. PCI objects currently live forever. */
#define MSIX_BASE 0x60
#define MSIX_ROUTES 32
#define MSIX_ENABLE (1U << 15)
#define MSIX_MASK_ALL (1U << 14)
#define MSIX_COMMAND_BITS (PCI_COMMAND_MMIO | PCI_COMMAND_INTX_DISABLE)
typedef struct {
    spinlock_t lock;
    pci_device_t *dev;
    void (*handler)(void *);
    void *arg;
    volatile uint32_t *table;
    uint16_t original_control, original_command;
    uint8_t cap;
    bool enabled;
} msix_route_t;
static msix_route_t msix_routes[MSIX_ROUTES];
static spinlock_t g_msix_lock = SPINLOCK_INIT;

static void msix_interrupt(interrupt_frame_t *frame) {
    if (frame->int_no < MSIX_BASE || frame->int_no >= MSIX_BASE + MSIX_ROUTES) return;
    msix_route_t *route = &msix_routes[frame->int_no - MSIX_BASE];
    uint64_t flags;
    /* Teardown cannot return while a remote CPU still uses handler/arg.
     * Callbacks must be short and must not call back into the route allocator. */
    spinlock_acquire_irqsave(&route->lock, &flags);
    if (route->handler) route->handler(route->arg);
    spinlock_release_irqrestore(&route->lock, flags);
}

static bool same_pci_function(const pci_device_t *a, const pci_device_t *b) {
    return a && b && a->bus == b->bus && a->slot == b->slot && a->func == b->func;
}

/* Validate the complete capability chain before trusting a table BAR. Unlike
 * pci_find_capability, do not mask malformed pointers into valid addresses. */
static int pci_msix_capability(pci_device_t *dev) {
    uint8_t bus = dev->bus, slot = dev->slot, func = dev->func;
    if (!(pci_read16(bus, slot, func, PCI_STATUS) & PCI_STATUS_CAP_LIST)) return -19;
    bool occupied[256] = {0};
    uint8_t pos = pci_read8(bus, slot, func, PCI_CAPABILITY_LIST);
    int found = -19;
    bool msi_enabled = false;
    for (unsigned step = 0; pos; ++step) {
        if (step >= 48 || pos < 0x40 || (pos & 3) || occupied[pos]) return -22;
        uint8_t id = pci_read8(bus, slot, func, pos);
        uint8_t next = pci_read8(bus, slot, func, pos + 1);
        unsigned bytes = 2;
        if (id == PCI_CAP_ID_MSIX) {
            if (found >= 0) return -22;
            found = pos;
            bytes = 12;
        } else if (id == PCI_CAP_ID_MSI) {
            if (pos > 0xfc) return -22;
            uint16_t ctrl = pci_read16(bus, slot, func, pos + 2);
            bytes = (ctrl & (1U << 7)) ? 14 : 10;
            if (ctrl & (1U << 8)) bytes += 8;
            msi_enabled |= (ctrl & 1) != 0;
        } else if (id == 9) {
            if (pos > 0xfc) return -22;
            bytes = pci_read8(bus, slot, func, pos + 2);
            if (bytes < 3) return -22;
        }
        if (bytes > 256U - pos) return -22;
        for (unsigned i = pos; i < pos + bytes; ++i) {
            if (occupied[i]) return -22;
            occupied[i] = true;
        }
        pos = next;
    }
    return msi_enabled ? -16 : found;
}

static void msix_restore_command(msix_route_t *route) {
    pci_device_t *dev = route->dev;
    uint16_t command = pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    command = (command & ~MSIX_COMMAND_BITS) | (route->original_command & MSIX_COMMAND_BITS);
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, command);
}

/* VirtIO publishes register windows in vendor capabilities. Never overwrite
 * those registers through an aliasing MSI-X table or PBA. The chain was
 * validated by pci_msix_capability before this bounded second pass. */
static bool msix_overlaps_virtio(pci_device_t *dev, unsigned bar, uint64_t offset, size_t bytes) {
    if (dev->vendor_id != 0x1af4) return false;
    uint8_t pos = pci_read8(dev->bus, dev->slot, dev->func, PCI_CAPABILITY_LIST);
    for (unsigned step = 0; pos && step < 48; ++step) {
        if (pci_read8(dev->bus, dev->slot, dev->func, pos) == 9 &&
            pci_read8(dev->bus, dev->slot, dev->func, pos + 2) >= 16) {
            uint8_t type = pci_read8(dev->bus, dev->slot, dev->func, pos + 3);
            unsigned region_bar = pci_read8(dev->bus, dev->slot, dev->func, pos + 4);
            uint64_t start = pci_read32(dev->bus, dev->slot, dev->func, pos + 8);
            uint64_t length = pci_read32(dev->bus, dev->slot, dev->func, pos + 12);
            if (type >= 1 && type <= 4 && bar == region_bar &&
                offset < start + length && start < offset + bytes) return true;
        }
        pos = pci_read8(dev->bus, dev->slot, dev->func, pos + 1);
    }
    return false;
}

/* g_msix_lock held. Detach under the same lock as the interrupt callback, even
 * if hardware refuses to disable; the permanent dispatcher then ignores it. */
static bool msix_disable_route(msix_route_t *route) {
    pci_device_t *dev = route->dev;
    uint16_t ctrl = pci_read16(dev->bus, dev->slot, dev->func, route->cap + 2);
    pci_write16(dev->bus, dev->slot, dev->func, route->cap + 2, ctrl | MSIX_MASK_ALL);
    mmio_write32(route->table + 3, mmio_read32(route->table + 3) | 1U);
    bool masked = (mmio_read32(route->table + 3) & 1U) != 0;
    pci_write16(dev->bus, dev->slot, dev->func, route->cap + 2, route->original_control);
    bool disabled = !(pci_read16(dev->bus, dev->slot, dev->func, route->cap + 2) & MSIX_ENABLE);
    uint64_t flags;
    spinlock_acquire_irqsave(&route->lock, &flags);
    route->handler = NULL;
    route->arg = NULL;
    spinlock_release_irqrestore(&route->lock, flags);
    if (masked && disabled) {
        route->enabled = false;
        msix_restore_command(route);
    }
    return masked && disabled;
}

int pci_enable_msix(pci_device_t *dev, void (*handler)(void *), void *arg) {
    if (!dev || !handler) return -22;
    if (!ioapic_is_active()) return -19;
    /* Do not probe BARs belonging to an already active route. */
    uint64_t flags;
    spinlock_acquire_irqsave(&g_msix_lock, &flags);
    for (unsigned i = 0; i < MSIX_ROUTES; ++i) {
        if (same_pci_function(msix_routes[i].dev, dev) && msix_routes[i].enabled) {
            spinlock_release_irqrestore(&g_msix_lock, flags);
            return -16;
        }
    }
    spinlock_release_irqrestore(&g_msix_lock, flags);
    int found = pci_msix_capability(dev);
    if (found < 0) return found;
    uint8_t cap = found;
    uint16_t ctrl = pci_read16(dev->bus, dev->slot, dev->func, cap + 2);
    if (ctrl & MSIX_ENABLE) return -16;
    uint32_t table = pci_read32(dev->bus, dev->slot, dev->func, cap + 4);
    uint32_t pba = pci_read32(dev->bus, dev->slot, dev->func, cap + 8);
    unsigned bar = table & 7, pba_bar = pba & 7, entries = (ctrl & 0x7ff) + 1;
    uint64_t offset = table & ~7U, pba_offset = pba & ~7U;
    size_t table_bytes = entries * 16, pba_bytes = DIV_ROUND_UP(entries, 64U) * 8;
    uint64_t table_size = pci_memory_bar_size(dev, bar), pba_size = pci_memory_bar_size(dev, pba_bar);
    if (!table_size || !pba_size || offset > table_size || table_bytes > table_size - offset ||
        pba_offset > pba_size || pba_bytes > pba_size - pba_offset ||
        (bar == pba_bar && offset < pba_offset + pba_bytes && pba_offset < offset + table_bytes) ||
        msix_overlaps_virtio(dev, bar, offset, table_bytes) ||
        msix_overlaps_virtio(dev, pba_bar, pba_offset, pba_bytes)) return -22;
    volatile uint32_t *vectors = (volatile uint32_t *)pci_map_bar_range_uc(dev, bar, offset, table_bytes);
    if (!vectors || !pci_map_bar_range_uc(dev, pba_bar, pba_offset, pba_bytes)) return -12;

    spinlock_acquire_irqsave(&g_msix_lock, &flags);
    msix_route_t *route = NULL;
    unsigned index = MSIX_ROUTES;
    for (unsigned i = 0; i < MSIX_ROUTES; ++i) {
        if (same_pci_function(msix_routes[i].dev, dev)) { index = i; break; }
        if (!msix_routes[i].dev && index == MSIX_ROUTES) index = i;
    }
    int result = -28;
    if (index == MSIX_ROUTES) goto out;
    route = &msix_routes[index];
    if (route->enabled) { result = -16; goto out; }
    bool new_route = !route->dev;
    uint8_t vector = MSIX_BASE + index;
    route->dev = dev;
    if (new_route) isr_register_handler(vector, msix_interrupt);
    route->table = vectors;
    route->cap = cap;
    route->original_control = ctrl;
    route->original_command = pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND);
    /* Decode MMIO before accessing the table. Enable under function mask, mask
     * every unused entry and drain posted writes before exposing entry zero. */
    pci_write16(dev->bus, dev->slot, dev->func, PCI_COMMAND, route->original_command | PCI_COMMAND_MMIO);
    if (!(pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND) & PCI_COMMAND_MMIO)) {
        msix_restore_command(route);
        result = -5;
        goto out;
    }
    route->enabled = true;
    pci_write16(dev->bus, dev->slot, dev->func, cap + 2, ctrl | MSIX_ENABLE | MSIX_MASK_ALL);
    if ((pci_read16(dev->bus, dev->slot, dev->func, cap + 2) & (MSIX_ENABLE | MSIX_MASK_ALL)) !=
        (MSIX_ENABLE | MSIX_MASK_ALL)) {
        msix_disable_route(route);
        result = -5;
        goto out;
    }
    for (unsigned j = 0; j < entries; ++j) {
        mmio_write32(vectors + 4 * j + 3, mmio_read32(vectors + 4 * j + 3) | 1U);
        if (!(mmio_read32(vectors + 4 * j + 3) & 1U)) {
            msix_disable_route(route);
            result = -5;
            goto out;
        }
    }
    uint32_t message_address = 0xfee00000U | ((uint32_t)lapic_get_id() << 12);
    mmio_write32(vectors, message_address);
    mmio_write32(vectors + 1, 0);
    mmio_write32(vectors + 2, vector);
    if (mmio_read32(vectors) != message_address || mmio_read32(vectors + 1) || mmio_read32(vectors + 2) != vector) {
        msix_disable_route(route);
        result = -5;
        goto out;
    }
    uint64_t route_flags;
    spinlock_acquire_irqsave(&route->lock, &route_flags);
    route->handler = handler;
    route->arg = arg;
    spinlock_release_irqrestore(&route->lock, route_flags);
    pci_set_intx(dev, false);
    mmio_write32(vectors + 3, mmio_read32(vectors + 3) & ~1U);
    if ((mmio_read32(vectors + 3) & 1U) ||
        !(pci_read16(dev->bus, dev->slot, dev->func, PCI_COMMAND) & PCI_COMMAND_INTX_DISABLE)) {
        msix_disable_route(route);
        result = -5;
        goto out;
    }
    pci_write16(dev->bus, dev->slot, dev->func, cap + 2, (ctrl | MSIX_ENABLE) & ~MSIX_MASK_ALL);
    if ((pci_read16(dev->bus, dev->slot, dev->func, cap + 2) & (MSIX_ENABLE | MSIX_MASK_ALL)) != MSIX_ENABLE) {
        msix_disable_route(route);
        result = -5;
        goto out;
    }
    result = vector;
out:
    spinlock_release_irqrestore(&g_msix_lock, flags);
    return result;
}

bool pci_disable_msix(pci_device_t *dev) {
    if (!dev) return false;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_msix_lock, &flags);
    bool stopped = true;
    for (unsigned i = 0; i < MSIX_ROUTES; ++i) {
        if (same_pci_function(msix_routes[i].dev, dev) && msix_routes[i].enabled) {
            stopped = msix_disable_route(&msix_routes[i]);
            break;
        }
    }
    spinlock_release_irqrestore(&g_msix_lock, flags);
    return stopped;
}

uintptr_t pci_map_bar_uc(pci_device_t *dev, int bar_idx, size_t min_size) {
    if (!dev || bar_idx < 0 || bar_idx >= 6 || dev->bar_is_io[bar_idx] || dev->bar[bar_idx] == 0)
        return 0;
    uintptr_t base_phys = ALIGN_DOWN(dev->bar[bar_idx], PAGE_SIZE);
    size_t offset = (size_t)(dev->bar[bar_idx] - base_phys);
    size_t size = (dev->bar_size[bar_idx] > min_size) ? (size_t)dev->bar_size[bar_idx] : min_size;
    if (size > 16 * 1024 * 1024)
        size = 16 * 1024 * 1024;
    size_t map_end = ALIGN_UP(offset + size, PAGE_SIZE);
    for (size_t off = 0; off < map_end; off += PAGE_SIZE) {
        uintptr_t p = base_phys + off;
        vmm_map_page(&g_kernel_pagemap, (uintptr_t)PHYS_TO_VIRT(p), p,
                     VMM_FLAG_PRESENT | VMM_FLAG_WRITABLE | VMM_FLAG_CACHE_DISABLE);
    }
    return (uintptr_t)PHYS_TO_VIRT(dev->bar[bar_idx]);
}
