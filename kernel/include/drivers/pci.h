#ifndef SZPONTOS_DRIVERS_PCI_H
#define SZPONTOS_DRIVERS_PCI_H

#include <kernel/types.h>

#define PCI_CONFIG_ADDRESS 0xCF8
#define PCI_CONFIG_DATA 0xCFC

/* PCI Configuration Offsets */
#define PCI_VENDOR_ID 0x00
#define PCI_DEVICE_ID 0x02
#define PCI_COMMAND 0x04
#define PCI_STATUS 0x06
#define PCI_REVISION_ID 0x08
#define PCI_PROG_IF 0x09
#define PCI_SUBCLASS 0x0A
#define PCI_CLASS 0x0B
#define PCI_CACHE_LINE_SIZE 0x0C
#define PCI_LATENCY_TIMER 0x0D
#define PCI_HEADER_TYPE 0x0E
#define PCI_BIST 0x0F
#define PCI_BAR0 0x10
#define PCI_BAR1 0x14
#define PCI_BAR2 0x18
#define PCI_BAR3 0x1C
#define PCI_BAR4 0x20
#define PCI_BAR5 0x24
#define PCI_INTERRUPT_LINE 0x3C
#define PCI_INTERRUPT_PIN 0x3D

/* PCI Capability & Status Offsets */
#define PCI_CAPABILITY_LIST 0x34
#define PCI_STATUS_CAP_LIST 0x0010
#define PCI_CAP_ID_MSI 0x05
#define PCI_CAP_ID_MSIX 0x11

/* Command Register Bits */
#define PCI_COMMAND_IO 0x01
#define PCI_COMMAND_MMIO 0x02
#define PCI_COMMAND_MASTER 0x04
#define PCI_COMMAND_INTX_DISABLE 0x0400

typedef struct pci_device {
    uint8_t bus;
    uint8_t slot;
    uint8_t func;
    uint16_t vendor_id;
    uint16_t device_id;
    uint8_t class_code;
    uint8_t subclass;
    uint8_t prog_if;
    uint8_t irq;
    uintptr_t bar[6];
    uint64_t bar_size[6];
    bool bar_is_io[6];
    struct pci_device *next;
} pci_device_t;

void pci_init(void);
uint32_t pci_read32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
uint16_t pci_read16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
uint8_t pci_read8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset);
void pci_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint32_t val);
void pci_write16(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint16_t val);
void pci_write8(uint8_t bus, uint8_t slot, uint8_t func, uint8_t offset, uint8_t val);

void pci_enable_bus_mastering(pci_device_t *dev);
void pci_set_intx(pci_device_t *dev, bool enable);
uint8_t pci_find_capability(pci_device_t *dev, uint8_t cap_id);
bool pci_enable_msi(pci_device_t *dev, uint8_t vector);
/* One MSI-X message (table entry 0), routed to the calling CPU. Setup/teardown
 * are serialized device-owner operations on a quiescent device. The callback
 * runs in hard IRQ context: acknowledge the device before returning, never
 * sleep or call MSI-X lifecycle operations. Disable synchronizes callbacks.
 * PCI device objects and their vector reservations live for the kernel's
 * lifetime, so a late message cannot be dispatched to a different device. */
int pci_enable_msix(pci_device_t *dev, void (*handler)(void *), void *arg);
/* False means hardware did not confirm masking/disabling. The callback is
 * still detached, but the owner must not restart/release device DMA on that
 * basis alone. This operation does not stop DMA. */
bool pci_disable_msix(pci_device_t *dev);
uintptr_t pci_map_bar_uc(pci_device_t *dev, int bar_idx, size_t min_size);
/* May size an unprobed BAR by temporarily disabling address decoding. Call
 * only while owning a quiescent device, before its queues are started. */
uint64_t pci_memory_bar_size(pci_device_t *dev, unsigned bar_idx);
/* Strict, bounded mapping of a subrange, unlike the legacy min_size helper. */
uintptr_t pci_map_bar_range_uc(pci_device_t *dev, unsigned bar_idx, uint64_t offset, size_t length);
pci_device_t *pci_find_device(uint16_t vendor_id, uint16_t device_id);
pci_device_t *pci_find_class(uint8_t class_code, uint8_t subclass);
pci_device_t *pci_get_device_list(void);

#endif /* SZPONTOS_DRIVERS_PCI_H */
