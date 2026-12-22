/*
 * SzpontOS - Modern VirtIO PCI transport (split queues)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#ifndef SZPONTOS_DRIVERS_VIRTIO_PCI_H
#define SZPONTOS_DRIVERS_VIRTIO_PCI_H

#include <drivers/pci.h>
#include <drivers/virtqueue.h>

#define VIRTIO_PCI_CAP_COMMON_CFG 1
#define VIRTIO_PCI_CAP_NOTIFY_CFG 2
#define VIRTIO_PCI_CAP_ISR_CFG 3
#define VIRTIO_PCI_CAP_DEVICE_CFG 4
#define VIRTIO_PCI_CAP_PCI_CFG 5

#define VIRTIO_STATUS_ACKNOWLEDGE 1
#define VIRTIO_STATUS_DRIVER 2
#define VIRTIO_STATUS_DRIVER_OK 4
#define VIRTIO_STATUS_FEATURES_OK 8
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 64
#define VIRTIO_STATUS_FAILED 128
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_PCI_NO_VECTOR 0xffff

/* Fixed 56-byte common configuration, without optional feature extensions. */
typedef struct {
    uint32_t device_feature_select, device_feature;
    uint32_t guest_feature_select, guest_feature;
    uint16_t msix_config, num_queues;
    uint8_t device_status, config_generation;
    uint16_t queue_select, queue_size, queue_msix_vector, queue_enable, queue_notify_off;
    uint32_t queue_desc_lo, queue_desc_hi;
    uint32_t queue_avail_lo, queue_avail_hi;
    uint32_t queue_used_lo, queue_used_hi;
} virtio_pci_common_cfg_t;

typedef struct {
    pci_device_t *pci;
    volatile virtio_pci_common_cfg_t *common;
    volatile uint8_t *notify, *isr, *device;
    uint32_t notify_length, notify_multiplier, device_length;
    uint64_t offered_features, accepted_features;
    uint16_t original_command;
    bool negotiated, started;
    bool msix_enabled;
} virtio_pci_t;

/* Boot-time/serialized device-owner operations. Open discovers and validates
 * MMIO capabilities before touching device status; it does not start DMA.
 * It may size unprobed BARs, so the caller must own a quiescent device. */
int virtio_pci_open(virtio_pci_t *transport, pci_device_t *pci);
/* Success is the ONLY permission to release/reinitialize device-visible DMA. */
bool virtio_pci_reset(virtio_pci_t *transport);
/* Only VERSION_1, explicitly supported INDIRECT_DESC and device-specific bits
 * [23:0] can be selected. PACKED, EVENT_IDX, notification data, etc. are never
 * negotiated, even if passed by the caller. */
int virtio_pci_negotiate(virtio_pci_t *transport, uint64_t supported, uint64_t required);
int virtio_pci_queue_size(virtio_pci_t *transport, uint16_t index);
int virtio_pci_setup_queue(virtio_pci_t *transport, uint16_t index, virtqueue_t *queue,
                           volatile uint16_t **notify);
/* Bind one configured queue and configuration changes to MSI-X table entry 0,
 * before DRIVER_OK. Returns the CPU interrupt vector, or a negative errno.
 * The device owner acknowledges the interrupt in its nonblocking callback.
 * Queue interrupts stay suppressed until the owner clears avail->flags.
 * Reset/close mask MSI-X and synchronize the callback before returning. */
int virtio_pci_enable_msix(virtio_pci_t *transport, uint16_t index, void (*handler)(void *), void *arg);
int virtio_pci_start(virtio_pci_t *transport);
void virtio_pci_notify(volatile uint16_t *notify, uint16_t index);
/* Read a naturally aligned 1/2/4/8-byte configuration field, using exact-width
 * accesses (two 32-bit reads for 64 bits) and config_generation retries. */
int virtio_pci_read_device(virtio_pci_t *transport, uint32_t offset, void *buffer, size_t length);
/* Reset and restore PCI command. On reset failure bus mastering is disabled,
 * but DMA allocations must remain pinned. MMIO mappings are kernel-global. */
bool virtio_pci_close(virtio_pci_t *transport);

#endif
