/*
 * SzpontOS - Shared modern VirtIO PCI discovery, negotiation and queue setup
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <drivers/virtio_pci.h>
#include <arch/x86_64/io.h>
#include <kernel/string.h>

_Static_assert(sizeof(virtio_pci_common_cfg_t) == 56, "VirtIO common config ABI");
_Static_assert(offsetof(virtio_pci_common_cfg_t, device_status) == 20, "VirtIO status ABI");
_Static_assert(offsetof(virtio_pci_common_cfg_t, queue_desc_lo) == 32, "VirtIO queue ABI");

typedef struct {
    uint32_t offset, length;
    uint8_t bar;
    bool present;
} virtio_region_t;

int virtio_pci_open(virtio_pci_t *t, pci_device_t *pci) {
    if (!t || !pci || pci->vendor_id != 0x1af4) return -22;
    /* The transport is published only after complete validation. */
    memset(t, 0, sizeof(*t));
    if (!(pci_read16(pci->bus, pci->slot, pci->func, PCI_STATUS) & PCI_STATUS_CAP_LIST)) return -19;
    virtio_region_t regions[5] = {0};
    bool occupied[256] = {0};
    uint32_t multiplier = 0;
    uint8_t cap = pci_read8(pci->bus, pci->slot, pci->func, PCI_CAPABILITY_LIST);
    for (unsigned step = 0; cap; ++step) {
        if (step >= 48 || cap < 0x40 || (cap & 3) || occupied[cap]) return -22;
        uint8_t id = pci_read8(pci->bus, pci->slot, pci->func, cap);
        uint8_t next = pci_read8(pci->bus, pci->slot, pci->func, cap + 1);
        unsigned bytes = 2;
        if (id == 0x09) {
            if (cap > 0xfc) return -22;
            bytes = pci_read8(pci->bus, pci->slot, pci->func, cap + 2);
            if (bytes < 4 || bytes > 256U - cap) return -22;
            uint8_t type = pci_read8(pci->bus, pci->slot, pci->func, cap + 3);
            if (type >= VIRTIO_PCI_CAP_COMMON_CFG && type <= VIRTIO_PCI_CAP_DEVICE_CFG) {
                if (bytes < (type == VIRTIO_PCI_CAP_NOTIFY_CFG ? 20U : 16U)) return -22;
                unsigned bar = pci_read8(pci->bus, pci->slot, pci->func, cap + 4);
                uint32_t offset = pci_read32(pci->bus, pci->slot, pci->func, cap + 8);
                uint32_t length = pci_read32(pci->bus, pci->slot, pci->func, cap + 12);
                unsigned minimum = type == VIRTIO_PCI_CAP_COMMON_CFG ? 56 :
                                   type == VIRTIO_PCI_CAP_NOTIFY_CFG ? 2 : 1;
                unsigned alignment = type == VIRTIO_PCI_CAP_COMMON_CFG ? 4 :
                                     type == VIRTIO_PCI_CAP_NOTIFY_CFG ? 2 : 1;
                if (bar >= 6 || !pci->bar[bar] || pci->bar_is_io[bar] || length < minimum ||
                    length > 16 * 1024 * 1024 || (offset & (alignment - 1))) return -22;
                uint64_t size = pci_memory_bar_size(pci, bar);
                if (!size || offset > size || length > size - offset) return -22;
                uint32_t mult = type == VIRTIO_PCI_CAP_NOTIFY_CFG ?
                    pci_read32(pci->bus, pci->slot, pci->func, cap + 16) : 0;
                if (mult & 1) return -22;
                /* The specification allows alternatives of the same type.
                 * Prefer the first valid capability, never the last one. */
                if (!regions[type].present) {
                    regions[type] = (virtio_region_t){ offset, length, bar, true };
                    if (type == VIRTIO_PCI_CAP_NOTIFY_CFG) multiplier = mult;
                }
            }
        }
        for (unsigned i = cap; i < cap + bytes; ++i) {
            if (occupied[i]) return -22;
            occupied[i] = true;
        }
        cap = next;
    }
    if (!regions[1].present || !regions[2].present || !regions[3].present) return -19;
    for (unsigned i = 1; i <= 4; ++i) {
        for (unsigned j = i + 1; j <= 4; ++j) {
            virtio_region_t a = regions[i], b = regions[j];
            if (a.present && b.present && a.bar == b.bar &&
                (uint64_t)a.offset < (uint64_t)b.offset + b.length &&
                (uint64_t)b.offset < (uint64_t)a.offset + a.length) return -22;
        }
    }
    uintptr_t mapped[5] = {0};
    for (unsigned i = 1; i <= 4; ++i) {
        if (!regions[i].present) continue;
        mapped[i] = pci_map_bar_range_uc(pci, regions[i].bar, regions[i].offset, regions[i].length);
        if (!mapped[i]) return -12;
    }
    t->pci = pci;
    t->common = (volatile virtio_pci_common_cfg_t *)mapped[1];
    t->notify = (volatile uint8_t *)mapped[2];
    t->isr = (volatile uint8_t *)mapped[3];
    t->device = (volatile uint8_t *)mapped[4];
    t->notify_length = regions[2].length;
    t->notify_multiplier = multiplier;
    t->device_length = regions[4].length;
    t->original_command = pci_read16(pci->bus, pci->slot, pci->func, PCI_COMMAND);
    pci_write16(pci->bus, pci->slot, pci->func, PCI_COMMAND, t->original_command | PCI_COMMAND_MMIO);
    return 0;
}

bool virtio_pci_reset(virtio_pci_t *t) {
    if (!t || !t->common) return false;
    bool irq_stopped = true;
    if (t->msix_enabled) {
        irq_stopped = pci_disable_msix(t->pci);
        t->msix_enabled = !irq_stopped;
    }
    t->negotiated = t->started = false;
    t->offered_features = t->accepted_features = 0;
    mmio_write8(&t->common->device_status, 0);
    for (unsigned i = 0; i < 10000; ++i) {
        if (!mmio_read8(&t->common->device_status)) return irq_stopped;
        udelay(10);
    }
    return false;
}

int virtio_pci_negotiate(virtio_pci_t *t, uint64_t supported, uint64_t required) {
    if (!t || !t->common || mmio_read8(&t->common->device_status)) return -22;
    mmio_write8(&t->common->device_status, VIRTIO_STATUS_ACKNOWLEDGE);
    mmio_write8(&t->common->device_status, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER);
    mmio_write32(&t->common->device_feature_select, 0);
    uint64_t offered = mmio_read32(&t->common->device_feature);
    mmio_write32(&t->common->device_feature_select, 1);
    offered |= (uint64_t)mmio_read32(&t->common->device_feature) << 32;
    /* No unimplemented transport extension may leak through a device mask. */
    supported = (supported & (0xffffffULL | VIRTIO_F_INDIRECT_DESC)) | VIRTIO_F_VERSION_1;
    required |= VIRTIO_F_VERSION_1;
    t->offered_features = offered;
    t->accepted_features = offered & supported;
    if ((t->accepted_features & required) != required) goto rejected;
    mmio_write32(&t->common->guest_feature_select, 0);
    mmio_write32(&t->common->guest_feature, (uint32_t)t->accepted_features);
    mmio_write32(&t->common->guest_feature_select, 1);
    mmio_write32(&t->common->guest_feature, t->accepted_features >> 32);
    mmio_write8(&t->common->device_status, VIRTIO_STATUS_ACKNOWLEDGE | VIRTIO_STATUS_DRIVER | VIRTIO_STATUS_FEATURES_OK);
    uint8_t status = mmio_read8(&t->common->device_status);
    if (!(status & VIRTIO_STATUS_FEATURES_OK) || (status & (VIRTIO_STATUS_FAILED | VIRTIO_STATUS_DEVICE_NEEDS_RESET)))
        goto rejected;
    t->negotiated = true;
    return 0;
rejected:
    mmio_write8(&t->common->device_status, mmio_read8(&t->common->device_status) | VIRTIO_STATUS_FAILED);
    return -19;
}

int virtio_pci_queue_size(virtio_pci_t *t, uint16_t index) {
    if (!t || !t->common || !t->negotiated || t->started ||
        index >= mmio_read16(&t->common->num_queues)) return -22;
    mmio_write16(&t->common->queue_select, index);
    uint16_t size = mmio_read16(&t->common->queue_size);
    if (mmio_read16(&t->common->queue_enable) || !virtqueue_bytes(size)) return -22;
    return size;
}

int virtio_pci_setup_queue(virtio_pci_t *t, uint16_t index, virtqueue_t *q, volatile uint16_t **notify) {
    if (!q || !notify || !q->size || q->broken || q->num_pending || q->avail_idx || q->last_used_idx ||
        (q->desc_phys & 15) || (q->avail_phys & 1) || (q->used_phys & 3)) return -22;
    *notify = NULL;
    int maximum = virtio_pci_queue_size(t, index);
    if (maximum < 0 || q->size > maximum) return -22;
    uint64_t offset = (uint64_t)mmio_read16(&t->common->queue_notify_off) * t->notify_multiplier;
    if (offset > t->notify_length || sizeof(uint16_t) > t->notify_length - offset) return -22;
    mmio_write16(&t->common->queue_size, q->size);
    mmio_write16(&t->common->queue_msix_vector, VIRTIO_PCI_NO_VECTOR);
    mmio_write32(&t->common->queue_desc_lo, (uint32_t)q->desc_phys);
    mmio_write32(&t->common->queue_desc_hi, q->desc_phys >> 32);
    mmio_write32(&t->common->queue_avail_lo, (uint32_t)q->avail_phys);
    mmio_write32(&t->common->queue_avail_hi, q->avail_phys >> 32);
    mmio_write32(&t->common->queue_used_lo, (uint32_t)q->used_phys);
    mmio_write32(&t->common->queue_used_hi, q->used_phys >> 32);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    mmio_write16(&t->common->queue_enable, 1);
    if (mmio_read16(&t->common->queue_enable) != 1) return -5;
    q->indirect = (t->accepted_features & VIRTIO_F_INDIRECT_DESC) != 0;
    *notify = (volatile uint16_t *)(t->notify + offset);
    return 0;
}

int virtio_pci_enable_msix(virtio_pci_t *t, uint16_t index, void (*handler)(void *), void *arg) {
    if (!t || !t->pci || !t->common || !t->negotiated || t->started || !handler || t->msix_enabled ||
        index >= mmio_read16(&t->common->num_queues)) return -22;
    mmio_write16(&t->common->queue_select, index);
    if (mmio_read16(&t->common->queue_enable) != 1) return -22;
    int vector = pci_enable_msix(t->pci, handler, arg);
    if (vector < 0) {
        /* A rejected enable may have partially changed hardware state. Do not
         * permit polling fallback unless MSI-X is confirmed inactive. */
        if (vector == -16) t->negotiated = false; /* An existing IRQ owner is not polling fallback. */
        else if (!pci_disable_msix(t->pci)) {
            t->msix_enabled = true; /* Retry masking during reset/close. */
            t->negotiated = false;
        }
        return vector;
    }
    t->msix_enabled = true;
    mmio_write16(&t->common->msix_config, 0);
    mmio_write16(&t->common->queue_msix_vector, 0);
    if (mmio_read16(&t->common->msix_config) != 0 || mmio_read16(&t->common->queue_msix_vector) != 0) {
        mmio_write16(&t->common->msix_config, VIRTIO_PCI_NO_VECTOR);
        mmio_write16(&t->common->queue_msix_vector, VIRTIO_PCI_NO_VECTOR);
        bool detached = pci_disable_msix(t->pci);
        if (mmio_read16(&t->common->msix_config) != VIRTIO_PCI_NO_VECTOR ||
            mmio_read16(&t->common->queue_msix_vector) != VIRTIO_PCI_NO_VECTOR || !detached)
            t->negotiated = false;
        t->msix_enabled = !detached;
        return -5;
    }
    return vector;
}

int virtio_pci_start(virtio_pci_t *t) {
    if (!t || !t->pci || !t->common || !t->negotiated || t->started) return -22;
    uint8_t status = mmio_read8(&t->common->device_status);
    if (!(status & VIRTIO_STATUS_FEATURES_OK) || (status & (VIRTIO_STATUS_FAILED | VIRTIO_STATUS_DEVICE_NEEDS_RESET))) return -5;
    uint16_t command = pci_read16(t->pci->bus, t->pci->slot, t->pci->func, PCI_COMMAND);
    pci_write16(t->pci->bus, t->pci->slot, t->pci->func, PCI_COMMAND, command | PCI_COMMAND_MASTER);
    mmio_write8(&t->common->device_status, status | VIRTIO_STATUS_DRIVER_OK);
    if (mmio_read8(&t->common->device_status) != (status | VIRTIO_STATUS_DRIVER_OK)) return -5;
    t->started = true;
    return 0;
}

void virtio_pci_notify(volatile uint16_t *notify, uint16_t index) {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    mmio_write16(notify, index);
}

int virtio_pci_read_device(virtio_pci_t *t, uint32_t offset, void *buffer, size_t length) {
    if (!t || !t->device || !t->common || !buffer || offset > t->device_length || length > t->device_length - offset)
        return -22;
    if ((length != 1 && length != 2 && length != 4 && length != 8) || (offset & (MIN(length, 4UL) - 1)))
        return -22;
    for (unsigned retry = 0; retry < 16; ++retry) {
        uint8_t before = mmio_read8(&t->common->config_generation);
        uint64_t value;
        if (length == 1) value = mmio_read8(t->device + offset);
        else if (length == 2) value = mmio_read16(t->device + offset);
        else {
            value = mmio_read32(t->device + offset);
            if (length == 8) value |= (uint64_t)mmio_read32(t->device + offset + 4) << 32;
        }
        memcpy(buffer, &value, length);
        if (mmio_read8(&t->common->config_generation) == before) return 0;
    }
    return -11;
}

bool virtio_pci_close(virtio_pci_t *t) {
    if (!t || !t->pci || !t->common) return false;
    pci_device_t *pci = t->pci;
    bool stopped = virtio_pci_reset(t);
    uint16_t command = t->original_command;
    if (!stopped) command &= ~PCI_COMMAND_MASTER;
    pci_write16(pci->bus, pci->slot, pci->func, PCI_COMMAND, command);
    memset(t, 0, sizeof(*t));
    return stopped;
}
