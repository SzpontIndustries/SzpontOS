/*
 * SzpontOS - Intel i915 PCI Hardware Detection & MMIO Mapping
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/i915/i915_drv.h>
#include <drivers/i915/i915_pciids.h>
#include <drivers/i915/i915_reg.h>
#include <drivers/rtc.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/string.h>



static i915_device_t g_i915_dev;

bool i915_is_active(void) {
    return __atomic_load_n(&g_i915_dev.active, __ATOMIC_ACQUIRE);
}

i915_device_t *i915_get_device(void) {
    if (!g_i915_dev.mmio_base)
        return NULL;
    return &g_i915_dev;
}

uint32_t i915_read32(uint32_t reg) {
    if (!g_i915_dev.mmio_base)
        return 0;
    return *(volatile uint32_t *)(g_i915_dev.mmio_base + reg);
}

void i915_write32(uint32_t reg, uint32_t val) {
    if (!g_i915_dev.mmio_base)
        return;
    *(volatile uint32_t *)(g_i915_dev.mmio_base + reg) = val;
}

void i915_posting_read(uint32_t reg) {
    (void)i915_read32(reg);
}

bool i915_wait_bits(uint32_t reg, uint32_t mask, uint32_t value) {
    uint64_t start = rtc_get_monotonic_ns();
    do {
        uint32_t v = i915_read32(reg);
        if (v != UINT32_MAX && (v & mask) == value) return true;
        __asm__ volatile("pause");
    } while (rtc_get_monotonic_ns() - start < 50000000);
    return false;
}

void i915_pci_release(i915_device_t *dev) {
    pci_device_t *p = dev->pci_dev;
    if (dev->wake_reg) {
        i915_write32(dev->wake_reg, dev->wake_reg == FORCEWAKE_MT ? 0x10000 : 0);
        i915_posting_read(dev->wake_reg);
    }
    pci_write16(p->bus, p->slot, p->func, PCI_COMMAND, dev->saved_command);
    dev->mmio_base = NULL;
}

bool i915_pci_probe(pci_device_t *p) {
    if (!p || p->vendor_id != INTEL_VENDOR_ID || p->class_code != 3 ||
        !i915_is_ivybridge(p->device_id) || i915_get_device()) return false;
    i915_device_t *dev = &g_i915_dev;
    memset(dev, 0, sizeof(*dev));
    spinlock_init(&dev->lock);
    dev->pci_dev = p;
    dev->device_id = p->device_id;
    dev->gen = INTEL_GEN7;
    dev->name = i915_get_device_name(p->device_id);
    dev->aperture_size = pci_memory_bar_size(p, 2);
    if (dev->aperture_size < (64UL << 20) || dev->aperture_size > (512UL << 20)) return false;
    dev->mmio_base = (volatile uint8_t *)pci_map_bar_range_uc(p, 0, 0, 4UL << 20);
    if (!dev->mmio_base) return false;
    dev->saved_command = pci_read16(p->bus, p->slot, p->func, PCI_COMMAND);
    pci_write16(p->bus, p->slot, p->func, PCI_COMMAND,
                dev->saved_command | PCI_COMMAND_MMIO | PCI_COMMAND_MASTER);

    /* ECOBUS may read as zero in RC6. Try the MT handshake first, as
     * in intel_uncore, then use legacy forcewake on single-thread BIOSes. */
    if (!i915_wait_bits(0x130040, 1, 0)) goto fail;
    dev->wake_reg = FORCEWAKE_MT;
    i915_write32(FORCEWAKE_MT, 0x10001);
    if (!i915_wait_bits(0x130040, 1, 1) || !(i915_read32(0xa180) & (1u << 5))) {
        i915_write32(FORCEWAKE_MT, 0x10000);
        if (!i915_wait_bits(FORCEWAKE_ACK_GEN6, 1, 0)) goto fail;
        dev->wake_reg = FORCEWAKE_GEN6;
        i915_write32(FORCEWAKE_GEN6, 1);
        if (!i915_wait_bits(FORCEWAKE_ACK_GEN6, 1, 1)) goto fail;
    }
    if (i915_wait_bits(0x13805c, 7, 0)) return true;
fail:
    i915_pci_release(dev);
    return false;
}
