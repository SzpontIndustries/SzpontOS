/*
 * SzpontOS - PCI Bus Enumerator & Device Manager
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/pci.h>
#include <drivers/ioapic.h>
#include <arch/x86_64/io.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

static pci_device_t *g_pci_devices = NULL;

static uint32_t pci_config_addr(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    return (uint32_t)((1U << 31) | ((uint32_t)bus << 16) | ((uint32_t)(slot & 0x1F) << 11) |
                      ((uint32_t)(func & 0x07) << 8) | (offset & 0xFC));
}

uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    return inl(PCI_CONFIG_DATA);
}

uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    return (uint16_t)((inl(PCI_CONFIG_DATA) >> ((offset & 2) * 8)) & 0xFFFF);
}

uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    return (uint8_t)((inl(PCI_CONFIG_DATA) >> ((offset & 3) * 8)) & 0xFF);
}

void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outl(PCI_CONFIG_DATA, val);
}

void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outw((uint16_t)(PCI_CONFIG_DATA + (offset & 2)), val);
}

void pci_write8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint8_t val) {
    outl(PCI_CONFIG_ADDRESS, pci_config_addr(bus, slot, func, offset));
    outb((uint16_t)(PCI_CONFIG_DATA + (offset & 3)), val);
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
