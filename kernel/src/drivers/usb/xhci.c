/*
 * SzpontOS - xHCI (Extensible Host Controller Interface) USB 3.0 / 3.1 Driver
 * Unified HCD backend with Intel Panther Point handover, DMA32 safety, MSI IRQs,
 * non-dropping demuxed Event Ring, SuperSpeed/USB2 Hubs, and Stall Recovery.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/xhci.h>
#include <arch/x86_64/idt.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pit.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

#define XHCI_MSI_VEC_BASE 0x40
#define XHCI_INTR_BATCH_MAX 16

typedef struct {
    usb_intr_pipe_t *pipe;
    size_t len;
    uint8_t data[64];
} xhci_intr_event_item_t;

static xhci_controller_t g_xhci_controllers[XHCI_MAX_CONTROLLERS];
static size_t g_xhci_count = 0;

static inline uint32_t xhci_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void xhci_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

static inline void xhci_write64(uintptr_t addr, uint64_t val) {
    *(volatile uint32_t *)addr = (uint32_t)(val & 0xFFFFFFFFULL);
    *(volatile uint32_t *)(addr + 4) = (uint32_t)(val >> 32);
}

static inline xhci_slot_ctx_t *xhci_in_slot_ctx(xhci_controller_t *hc, xhci_device_t *xdev) {
    return (xhci_slot_ctx_t *)((uint8_t *)xdev->input_ctx + hc->ctx_size);
}

static inline xhci_slot_ctx_t *xhci_out_slot_ctx(xhci_device_t *xdev) {
    return (xhci_slot_ctx_t *)xdev->device_ctx;
}

static inline xhci_ep_ctx_t *xhci_in_ep_ctx(xhci_controller_t *hc, xhci_device_t *xdev, uint8_t dci) {
    return (xhci_ep_ctx_t *)((uint8_t *)xdev->input_ctx + ((size_t)dci + 1U) * hc->ctx_size);
}

static inline xhci_ep_ctx_t *xhci_out_ep_ctx(xhci_controller_t *hc, xhci_device_t *xdev, uint8_t dci) {
    return (xhci_ep_ctx_t *)((uint8_t *)xdev->device_ctx + (size_t)dci * hc->ctx_size);
}

/* ==============================================================================
 * Ring Management (DMA < 4 GiB, Single 4K Page = 256 TRBs)
 * ============================================================================== */
static bool xhci_alloc_ring(xhci_ring_t *ring, size_t size) {
    if (!ring || size < 16 || size > (PAGE_SIZE / sizeof(xhci_trb_t)))
        return false;

    uintptr_t phys = pmm_alloc_page_below(0x100000000ULL);
    if (!phys)
        return false;

    memset((void *)PHYS_TO_VIRT(phys), 0, PAGE_SIZE);
    ring->trbs = (xhci_trb_t *)PHYS_TO_VIRT(phys);
    ring->trbs_phys = phys;
    ring->size = size;
    ring->enqueue_ptr = 0;
    ring->dequeue_ptr = 0;
    ring->cycle_state = 1;

    size_t last = size - 1;
    ring->trbs[last].parameter = phys;
    ring->trbs[last].status = 0;
    ring->trbs[last].control = (XHCI_TRB_LINK << 10) | (1U << 1) | 1U;
    return true;
}

static void xhci_reset_ring(xhci_ring_t *ring) {
    if (!ring || !ring->trbs)
        return;
    memset(ring->trbs, 0, PAGE_SIZE);
    ring->enqueue_ptr = 0;
    ring->dequeue_ptr = 0;
    ring->cycle_state = 1;
    size_t last = ring->size - 1;
    ring->trbs[last].parameter = ring->trbs_phys;
    ring->trbs[last].status = 0;
    ring->trbs[last].control = (XHCI_TRB_LINK << 10) | (1U << 1) | 1U;
}

static void xhci_free_ring(xhci_ring_t *ring) {
    if (ring && ring->trbs_phys) {
        pmm_free_page(ring->trbs_phys);
        ring->trbs = NULL;
        ring->trbs_phys = 0;
    }
}

static void xhci_enqueue_trb(xhci_ring_t *ring, uint64_t param, uint32_t status, uint32_t control) {
    size_t cur = ring->enqueue_ptr;
    ring->trbs[cur].parameter = param;
    ring->trbs[cur].status = status;
    __asm__ volatile("" ::: "memory");
    ring->trbs[cur].control = (control & ~1U) | ring->cycle_state;

    ring->enqueue_ptr++;
    if (ring->enqueue_ptr >= ring->size - 1) {
        size_t last = ring->size - 1;
        ring->trbs[last].control = (XHCI_TRB_LINK << 10) | (1U << 1) | ring->cycle_state;
        ring->cycle_state ^= 1;
        ring->enqueue_ptr = 0;
    }
}

/* ==============================================================================
 * Non-Dropping Demuxed Event Ring Engine (Safe from IRQ & Polling)
 * ============================================================================== */
static void xhci_update_erdp(xhci_controller_t *hc) {
    uintptr_t erdp_phys = hc->event_ring_phys + hc->event_ring_dequeue * sizeof(xhci_trb_t);
    xhci_write64(hc->rt_base + 0x20 + 0x18, erdp_phys | (1ULL << 3) /* EHB */);
}

static size_t xhci_drain_events_locked(xhci_controller_t *hc, xhci_intr_event_item_t *out_items, size_t max_items,
                                       bool *out_wake_worker) {
    size_t item_count = 0;
    bool wake_worker = false;
    bool processed_any = false;

    for (size_t budget = 0; budget < XHCI_RING_SIZE; budget++) {
        xhci_trb_t *trb = &hc->event_ring[hc->event_ring_dequeue];
        uint32_t ctrl = trb->control;
        if ((ctrl & 1U) != hc->event_ring_cycle)
            break;

        __asm__ volatile("" ::: "memory");
        uint64_t param = trb->parameter;
        uint32_t status = trb->status;
        uint8_t trb_type = (uint8_t)((ctrl >> 10) & 0x3FU);
        uint8_t comp_code = (uint8_t)((status >> 24) & 0xFFU);
        uint8_t slot_id = (uint8_t)((ctrl >> 24) & 0xFFU);
        uint8_t dci = (uint8_t)((ctrl >> 16) & 0x1FU);

        hc->event_ring_dequeue++;
        if (hc->event_ring_dequeue >= XHCI_RING_SIZE) {
            hc->event_ring_dequeue = 0;
            hc->event_ring_cycle ^= 1;
        }
        processed_any = true;

        if (trb_type == XHCI_TRB_CMD_COMPLETION) {
            hc->cmd_comp = comp_code;
            hc->cmd_slot = slot_id;
            hc->cmd_param = param;
            hc->cmd_done = true;
        } else if (trb_type == XHCI_TRB_PORT_STATUS_CHANGE) {
            hc->hcd.port_change_pending = true;
            wake_worker = true;
        } else if (trb_type == XHCI_TRB_TRANSFER_EVENT) {
            if (slot_id > 0 && slot_id < XHCI_MAX_SLOTS) {
                xhci_device_t *xdev = hc->slots[slot_id];
                if (xdev) {
                    if (dci == 1) {
                        xdev->ep0_comp = comp_code;
                        xdev->ep0_done = true;
                    } else if (dci >= 2 && dci < 32 && xdev->intr_pipes[dci] && xdev->intr_rings[dci]) {
                        usb_intr_pipe_t *pipe = xdev->intr_pipes[dci];
                        if (pipe->active) {
                            if (comp_code == XHCI_COMP_SUCCESS || comp_code == XHCI_COMP_SHORT_PACKET) {
                                uint32_t residual = status & 0xFFFFFFU;
                                size_t actual_len =
                                    (comp_code == XHCI_COMP_SUCCESS) ? pipe->buf_size
                                    : (residual <= pipe->buf_size ? pipe->buf_size - residual : 0);
                                if (actual_len > 0 && item_count < max_items) {
                                    xhci_intr_event_item_t *it = &out_items[item_count++];
                                    it->pipe = pipe;
                                    it->len = (actual_len > sizeof(it->data)) ? sizeof(it->data) : actual_len;
                                    memcpy(it->data, pipe->buf_virt, it->len);
                                }
                                xhci_enqueue_trb(xdev->intr_rings[dci], pipe->buf_phys, (uint32_t)pipe->buf_size,
                                                 (XHCI_TRB_NORMAL << 10) | (1U << 5) | (1U << 2));
                                xhci_write32(hc->db_base + (uintptr_t)slot_id * 4U, dci);
                            } else if (comp_code == XHCI_COMP_STALL_ERROR ||
                                       comp_code == XHCI_COMP_USB_XACT_ERROR) {
                                pipe->pending_halt_clear = true;
                                wake_worker = true;
                            } else {
                                xhci_enqueue_trb(xdev->intr_rings[dci], pipe->buf_phys, (uint32_t)pipe->buf_size,
                                                 (XHCI_TRB_NORMAL << 10) | (1U << 5) | (1U << 2));
                                xhci_write32(hc->db_base + (uintptr_t)slot_id * 4U, dci);
                            }
                        }
                    }
                }
            }
        }
    }

    if (processed_any) {
        xhci_update_erdp(hc);
    }

    uint32_t usbsts = xhci_read32(hc->op_base + XHCI_OP_USBSTS);
    if (usbsts & (XHCI_STS_EINT | XHCI_STS_PCD)) {
        if (usbsts & XHCI_STS_PCD) {
            hc->hcd.port_change_pending = true;
            wake_worker = true;
        }
        xhci_write32(hc->op_base + XHCI_OP_USBSTS, usbsts & (XHCI_STS_EINT | XHCI_STS_PCD));
    }

    uint32_t iman = xhci_read32(hc->rt_base + 0x20);
    if (iman & 1U) {
        xhci_write32(hc->rt_base + 0x20, iman | 1U);
    }

    if (out_wake_worker)
        *out_wake_worker = wake_worker;
    return item_count;
}

static void xhci_dispatch_drained(xhci_controller_t *hc) {
    xhci_intr_event_item_t items[XHCI_INTR_BATCH_MAX];
    bool wake = false;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    size_t count = xhci_drain_events_locked(hc, items, XHCI_INTR_BATCH_MAX, &wake);
    spinlock_release_irqrestore(&hc->lock, flags);

    for (size_t i = 0; i < count; i++) {
        usb_intr_pipe_t *pipe = items[i].pipe;
        if (pipe && pipe->active && pipe->on_data) {
            pipe->on_data(pipe, items[i].data, items[i].len);
        }
    }
    if (wake)
        usb_wake_worker();
}

static void xhci_msi_handler(interrupt_frame_t *frame) {
    uint64_t vec = frame ? frame->int_no : 0;
    if (vec >= XHCI_MSI_VEC_BASE && vec < XHCI_MSI_VEC_BASE + XHCI_MAX_CONTROLLERS) {
        xhci_controller_t *hc = &g_xhci_controllers[vec - XHCI_MSI_VEC_BASE];
        if (hc->initialized) {
            xhci_dispatch_drained(hc);
        }
    }
}

/* ==============================================================================
 * Command Submission Engine
 * ============================================================================== */
static int xhci_send_cmd(xhci_controller_t *hc, uint64_t param, uint32_t status, uint32_t control, uint8_t *out_slot) {
    uint64_t cflags;
    spinlock_acquire_irqsave(&hc->cmd_lock, &cflags);

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    hc->cmd_done = false;
    hc->cmd_comp = 0;
    hc->cmd_slot = 0;
    xhci_enqueue_trb(&hc->cmd_ring, param, status, control);
    xhci_write32(hc->db_base, 0);
    spinlock_release_irqrestore(&hc->lock, flags);

    int ret = -1;
    for (uint32_t i = 0; i < 100000; i++) {
        xhci_dispatch_drained(hc);
        if (hc->cmd_done) {
            if (out_slot)
                *out_slot = hc->cmd_slot;
            ret = (hc->cmd_comp == XHCI_COMP_SUCCESS) ? 0 : -1;
            break;
        }
        udelay(10);
    }

    spinlock_release_irqrestore(&hc->cmd_lock, cflags);
    return ret;
}

/* ==============================================================================
 * xHCI Extended Capabilities (BIOS Handover + SMI Clear + USB 2/3 Port Protocol)
 * ============================================================================== */
static void xhci_parse_ext_caps_and_handover(xhci_controller_t *hc) {
    uint32_t hccparams1 = xhci_read32(hc->cap_base + XHCI_CAP_HCCPARAMS1);
    uint32_t xecp = (hccparams1 >> 16) & 0xFFFFU;
    if (!xecp)
        return;

    uintptr_t ext_offset = (uintptr_t)xecp << 2;
    for (int hops = 0; hops < 64 && ext_offset != 0; hops++) {
        uint32_t cap = xhci_read32(hc->cap_base + ext_offset);
        uint8_t cap_id = (uint8_t)(cap & 0xFFU);
        uint8_t next = (uint8_t)((cap >> 8) & 0xFFU);

        if (cap_id == XHCI_EXT_CAP_LEGSUP) {
            if (cap & XHCI_LEGSUP_BIOS_OWNED) {
                klog_info("xHCI: Requesting BIOS->OS handover...");
                xhci_write32(hc->cap_base + ext_offset, cap | XHCI_LEGSUP_OS_OWNED);
                for (int i = 0; i < 100; i++) {
                    if (!(xhci_read32(hc->cap_base + ext_offset) & XHCI_LEGSUP_BIOS_OWNED))
                        break;
                    mdelay(10);
                }
                uint32_t after = xhci_read32(hc->cap_base + ext_offset);
                if (after & XHCI_LEGSUP_BIOS_OWNED) {
                    klog_warn("xHCI: BIOS handover timed out; forcing OS ownership");
                    xhci_write32(hc->cap_base + ext_offset,
                                 (after | XHCI_LEGSUP_OS_OWNED) & ~XHCI_LEGSUP_BIOS_OWNED);
                }
            }
            /* Disable all SMIs & clear RW1C SMI event flags (xHCI 7.1.2 / Linux pci-quirks) */
            uint32_t legctl = xhci_read32(hc->cap_base + ext_offset + XHCI_LEGACY_CTL_OFFSET);
            legctl &= XHCI_LEGACY_DISABLE_SMI;
            legctl |= XHCI_LEGACY_SMI_EVENTS;
            xhci_write32(hc->cap_base + ext_offset + XHCI_LEGACY_CTL_OFFSET, legctl);
        } else if (cap_id == XHCI_EXT_CAP_PROTOCOL) {
            uint8_t major = (uint8_t)((cap >> 24) & 0xFFU);
            uint32_t name = xhci_read32(hc->cap_base + ext_offset + 4);
            uint32_t pinfo = xhci_read32(hc->cap_base + ext_offset + 8);
            uint8_t port_off = (uint8_t)(pinfo & 0xFFU);
            uint8_t port_cnt = (uint8_t)((pinfo >> 8) & 0xFFU);
            if (name == 0x20425355U /* "USB " */ && port_off >= 1 && port_cnt > 0) {
                for (uint8_t k = 0; k < port_cnt; k++) {
                    uint8_t p = (uint8_t)(port_off + k);
                    if (p >= 1 && p <= XHCI_MAX_PORTS)
                        hc->port_proto[p - 1] = major;
                }
                klog_info("xHCI: Supported Protocol USB %u.x ports %u..%u", major, port_off, port_off + port_cnt - 1);
            }
        }

        if (!next)
            break;
        ext_offset += ((uintptr_t)next << 2);
    }
}

static void xhci_intel_switch_ports(pci_device_t *xhci_pdev) {
    if (!xhci_pdev || xhci_pdev->vendor_id != 0x8086)
        return;

    /* Sony VAIO T-series is incapable of port switching from EHCI */
    uint16_t subsys_vid = pci_read16(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, 0x2C);
    uint16_t subsys_dev = pci_read16(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, 0x2E);
    if (subsys_vid == 0x104D && subsys_dev == 0x90A8)
        return;

    /* Only switch ports if an Intel EHCI companion also exists on the PCI bus */
    bool intel_ehci_present = false;
    for (pci_device_t *d = pci_get_device_list(); d != NULL; d = d->next) {
        if (d->class_code == 0x0C && d->subclass == 0x03 && d->prog_if == 0x20 && d->vendor_id == 0x8086) {
            intel_ehci_present = true;
            break;
        }
    }
    if (!intel_ehci_present)
        return;

    /* Enable SuperSpeed terminations FIRST, then route USB 2.0 data pins to xHCI */
    uint32_t ss_avail = pci_read32(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, XHCI_INTEL_USB3PRM);
    pci_write32(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, XHCI_INTEL_USB3_PSSEN, ss_avail);
    uint32_t u2_avail = pci_read32(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, XHCI_INTEL_XUSB2PRM);
    pci_write32(xhci_pdev->bus, xhci_pdev->slot, xhci_pdev->func, XHCI_INTEL_XUSB2PR, u2_avail);
    klog_info("xHCI: Switched Intel EHCI->xHCI ports (SS=0x%x, USB2=0x%x)", ss_avail, u2_avail);
}

/* ==============================================================================
 * USB HCD Ops Implementation (xHCI)
 * ============================================================================== */
static int xhci_hcd_control_transfer(usb_hcd_t *hcd, usb_device_t *dev, const usb_setup_pkt_t *setup,
                                     void *data, uint16_t len) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    xhci_device_t *xdev = (xhci_device_t *)dev->hcd_priv;
    if (!hc || !xdev || !setup || len > PAGE_SIZE)
        return -1;

    uintptr_t data_phys = 0;
    bool dir_in = (setup->bmRequestType & USB_DIR_IN) != 0;
    if (len > 0) {
        if (!data)
            return -1;
        data_phys = hc->ctrl_bounce_phys;
        if (!dir_in) {
            memcpy(hc->ctrl_bounce_virt, data, len);
        } else {
            memset(hc->ctrl_bounce_virt, 0, len);
        }
    }

    uint64_t setup_param = (uint64_t)setup->bmRequestType | ((uint64_t)setup->bRequest << 8) |
                           ((uint64_t)setup->wValue << 16) | ((uint64_t)setup->wIndex << 32) |
                           ((uint64_t)len << 48);
    uint8_t trt = (len == 0) ? 0U : (dir_in ? 3U : 2U);

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    xdev->ep0_done = false;
    xdev->ep0_comp = 0;

    xhci_enqueue_trb(&xdev->ep0_ring, setup_param, 8,
                     (XHCI_TRB_SETUP_STAGE << 10) | (1U << 6) | ((uint32_t)trt << 16));
    if (len > 0) {
        xhci_enqueue_trb(&xdev->ep0_ring, data_phys, len,
                         (XHCI_TRB_DATA_STAGE << 10) | ((dir_in ? 1U : 0U) << 16));
    }
    uint32_t status_dir = (len == 0 || !dir_in) ? 1U : 0U;
    xhci_enqueue_trb(&xdev->ep0_ring, 0, 0,
                     (XHCI_TRB_STATUS_STAGE << 10) | (status_dir << 16) | (1U << 5));
    xhci_write32(hc->db_base + (uintptr_t)xdev->slot_id * 4U, 1);
    spinlock_release_irqrestore(&hc->lock, flags);

    int ret = -1;
    for (uint32_t i = 0; i < 100000; i++) {
        xhci_dispatch_drained(hc);
        if (xdev->ep0_done) {
            if (xdev->ep0_comp == XHCI_COMP_SUCCESS || xdev->ep0_comp == XHCI_COMP_SHORT_PACKET) {
                if (len > 0 && dir_in)
                    memcpy(data, hc->ctrl_bounce_virt, len);
                ret = 0;
            }
            break;
        }
        udelay(10);
    }
    return ret;
}

static int xhci_hcd_alloc_address(usb_hcd_t *hcd, usb_device_t *dev) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    if (!hc || !dev)
        return -1;

    uint8_t slot_id = 0;
    if (xhci_send_cmd(hc, 0, 0, (XHCI_TRB_ENABLE_SLOT_CMD << 10), &slot_id) != 0 ||
        slot_id == 0 || slot_id >= XHCI_MAX_SLOTS) {
        return -1;
    }

    xhci_device_t *xdev = (xhci_device_t *)kzalloc(sizeof(xhci_device_t));
    if (!xdev)
        goto fail_disable;

    uintptr_t in_phys = pmm_alloc_page_below(0x100000000ULL);
    uintptr_t dev_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!in_phys || !dev_phys) {
        if (in_phys)
            pmm_free_page(in_phys);
        if (dev_phys)
            pmm_free_page(dev_phys);
        kfree(xdev);
        goto fail_disable;
    }

    memset((void *)PHYS_TO_VIRT(in_phys), 0, PAGE_SIZE);
    memset((void *)PHYS_TO_VIRT(dev_phys), 0, PAGE_SIZE);

    xdev->slot_id = slot_id;
    xdev->udev = dev;
    xdev->input_ctx = (void *)PHYS_TO_VIRT(in_phys);
    xdev->input_ctx_phys = in_phys;
    xdev->device_ctx = (void *)PHYS_TO_VIRT(dev_phys);
    xdev->device_ctx_phys = dev_phys;
    xdev->max_dci = 1;

    if (!xhci_alloc_ring(&xdev->ep0_ring, XHCI_RING_SIZE)) {
        pmm_free_page(in_phys);
        pmm_free_page(dev_phys);
        kfree(xdev);
        goto fail_disable;
    }

    hc->dcbaa[slot_id] = dev_phys;
    __asm__ volatile("" ::: "memory");

    xhci_input_ctrl_ctx_t *ctrl = (xhci_input_ctrl_ctx_t *)xdev->input_ctx;
    ctrl->add_flags = (1U << 0) | (1U << 1);

    xhci_slot_ctx_t *slot = xhci_in_slot_ctx(hc, xdev);
    uint32_t info1 = (dev->route_string & 0xFFFFFU) | (((uint32_t)dev->speed & 0xFU) << 20) | (1U << 27);
    uint32_t tt = 0;
    if ((dev->speed == USB_SPEED_LOW || dev->speed == USB_SPEED_FULL) && dev->tt_addr != 0) {
        if (dev->tt_multi)
            info1 |= (1U << 25); /* MTT */
        tt = ((uint32_t)dev->tt_addr & 0xFFU) | (((uint32_t)dev->tt_port & 0xFFU) << 8);
    }
    slot->info1 = info1;
    slot->info2 = ((uint32_t)dev->root_port << 16);
    slot->tt = tt;

    xhci_ep_ctx_t *ep0 = xhci_in_ep_ctx(hc, xdev, 1);
    ep0->info2 = (3U << 1) | (4U << 3) | ((uint32_t)dev->ep0_max_packet << 16);
    ep0->tr_dequeue_ptr = xdev->ep0_ring.trbs_phys | 1ULL;
    ep0->avg_trb_len = 8;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    hc->slots[slot_id] = xdev;
    spinlock_release_irqrestore(&hc->lock, flags);

    if (xhci_send_cmd(hc, in_phys, 0, (XHCI_TRB_ADDRESS_DEV_CMD << 10) | ((uint32_t)slot_id << 24), NULL) != 0) {
        klog_warn("xHCI: Address Device failed (slot=%u, root_port=%u, route=0x%x, speed=%u, tt=%u:%u, comp=%u)",
                  slot_id, dev->root_port, dev->route_string, dev->speed, dev->tt_addr, dev->tt_port, hc->cmd_comp);
        spinlock_acquire_irqsave(&hc->lock, &flags);
        hc->slots[slot_id] = NULL;
        spinlock_release_irqrestore(&hc->lock, flags);
        hc->dcbaa[slot_id] = 0;
        xhci_free_ring(&xdev->ep0_ring);
        pmm_free_page(in_phys);
        pmm_free_page(dev_phys);
        kfree(xdev);
        goto fail_disable;
    }

    dev->address = slot_id;
    dev->hcd_priv = xdev;
    return 0;

fail_disable:
    xhci_send_cmd(hc, 0, 0, (XHCI_TRB_DISABLE_SLOT_CMD << 10) | ((uint32_t)slot_id << 24), NULL);
    return -1;
}

static int xhci_hcd_update_ep0_mps(usb_hcd_t *hcd, usb_device_t *dev, uint16_t new_mps) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    xhci_device_t *xdev = (xhci_device_t *)dev->hcd_priv;
    if (!hc || !xdev)
        return -1;

    memset(xdev->input_ctx, 0, PAGE_SIZE);
    xhci_input_ctrl_ctx_t *ctrl = (xhci_input_ctrl_ctx_t *)xdev->input_ctx;
    ctrl->add_flags = (1U << 1);

    xhci_ep_ctx_t *out_ep0 = xhci_out_ep_ctx(hc, xdev, 1);
    xhci_ep_ctx_t *in_ep0 = xhci_in_ep_ctx(hc, xdev, 1);
    memcpy(in_ep0, out_ep0, sizeof(xhci_ep_ctx_t));
    in_ep0->info1 &= ~0x7U;
    in_ep0->info2 = (in_ep0->info2 & 0x0000FFFFU) | ((uint32_t)new_mps << 16);
    in_ep0->avg_trb_len = 8;

    return xhci_send_cmd(hc, xdev->input_ctx_phys, 0,
                         (XHCI_TRB_EVAL_CTX_CMD << 10) | ((uint32_t)xdev->slot_id << 24), NULL);
}

static int xhci_hcd_update_hub(usb_hcd_t *hcd, usb_device_t *dev, uint8_t num_ports, bool mtt, uint8_t ttt) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    xhci_device_t *xdev = (xhci_device_t *)dev->hcd_priv;
    if (!hc || !xdev)
        return -1;

    memset(xdev->input_ctx, 0, PAGE_SIZE);
    xhci_input_ctrl_ctx_t *ctrl = (xhci_input_ctrl_ctx_t *)xdev->input_ctx;
    ctrl->add_flags = (1U << 0);

    xhci_slot_ctx_t *out_slot = xhci_out_slot_ctx(xdev);
    xhci_slot_ctx_t *in_slot = xhci_in_slot_ctx(hc, xdev);
    memcpy(in_slot, out_slot, sizeof(xhci_slot_ctx_t));

    in_slot->info1 |= (1U << 26); /* DEV_HUB */
    if (dev->speed == USB_SPEED_HIGH && mtt) {
        in_slot->info1 |= (1U << 25); /* DEV_MTT */
    } else if (dev->speed == USB_SPEED_FULL) {
        in_slot->info1 &= ~(1U << 25);
    }

    if (hc->hci_version > 0x0095) {
        in_slot->info2 = (in_slot->info2 & 0x00FFFFFFU) | ((uint32_t)num_ports << 24);
        if (dev->speed == USB_SPEED_HIGH) {
            in_slot->tt = (in_slot->tt & ~(3U << 16)) | ((uint32_t)(ttt & 3U) << 16);
        }
    }
    in_slot->state = 0;

    uint32_t cmd = (hc->hci_version > 0x0095) ? XHCI_TRB_CONFIG_EP_CMD : XHCI_TRB_EVAL_CTX_CMD;
    return xhci_send_cmd(hc, xdev->input_ctx_phys, 0, (cmd << 10) | ((uint32_t)xdev->slot_id << 24), NULL);
}

static uint32_t xhci_encode_intr_interval(uint8_t speed, uint8_t bInterval) {
    if (speed >= USB_SPEED_HIGH) {
        if (bInterval < 1)
            bInterval = 1;
        uint32_t val = bInterval - 1U;
        return (val > 15U) ? 15U : val;
    }

    /* LS/FS bInterval is in ms (convert ms * 8 uframes -> floor(log2(uframes))) */
    uint32_t uframes = (uint32_t)(bInterval ? bInterval : 10) * 8U;
    uint32_t exp = 0;
    while ((1U << (exp + 1U)) <= uframes && exp < 15U)
        exp++;
    if (exp < 3U)
        exp = 3U;
    if (exp > 10U)
        exp = 10U;
    return exp;
}

static int xhci_hcd_config_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    usb_device_t *dev = pipe ? pipe->dev : NULL;
    xhci_device_t *xdev = dev ? (xhci_device_t *)dev->hcd_priv : NULL;
    if (!hc || !xdev)
        return -1;

    uint8_t dci = (pipe->ep_addr & USB_DIR_IN) ? (uint8_t)(pipe->ep_num * 2U + 1U) : (uint8_t)(pipe->ep_num * 2U);
    if (dci < 2 || dci >= 32)
        return -1;

    xhci_ring_t *ep_ring = (xhci_ring_t *)kzalloc(sizeof(xhci_ring_t));
    if (!ep_ring || !xhci_alloc_ring(ep_ring, XHCI_RING_SIZE)) {
        if (ep_ring)
            kfree(ep_ring);
        return -1;
    }

    memset(xdev->input_ctx, 0, PAGE_SIZE);
    xhci_input_ctrl_ctx_t *ctrl = (xhci_input_ctrl_ctx_t *)xdev->input_ctx;
    ctrl->add_flags = (1U << 0) | (1U << dci);

    xhci_slot_ctx_t *out_slot = xhci_out_slot_ctx(xdev);
    xhci_slot_ctx_t *in_slot = xhci_in_slot_ctx(hc, xdev);
    memcpy(in_slot, out_slot, sizeof(xhci_slot_ctx_t));
    uint32_t entries = (dci > xdev->max_dci) ? dci : xdev->max_dci;
    in_slot->info1 = (in_slot->info1 & 0x07FFFFFFU) | (entries << 27);
    in_slot->state = 0;

    uint32_t interval_code = xhci_encode_intr_interval(dev->speed, pipe->interval);
    uint32_t max_esit = (uint32_t)pipe->max_packet * ((uint32_t)pipe->max_burst + 1U);
    if (max_esit > 0xFFFFU)
        max_esit = 0xFFFFU;

    xhci_ep_ctx_t *ep_ctx = xhci_in_ep_ctx(hc, xdev, dci);
    ep_ctx->info1 = (interval_code << 16);
    ep_ctx->info2 = (3U << 1) | (7U << 3) | ((uint32_t)pipe->max_burst << 8) | ((uint32_t)pipe->max_packet << 16);
    ep_ctx->tr_dequeue_ptr = ep_ring->trbs_phys | 1ULL;
    ep_ctx->avg_trb_len = ((uint32_t)pipe->max_packet & 0xFFFFU) | (max_esit << 16);

    if (xhci_send_cmd(hc, xdev->input_ctx_phys, 0,
                      (XHCI_TRB_CONFIG_EP_CMD << 10) | ((uint32_t)xdev->slot_id << 24), NULL) != 0) {
        xhci_free_ring(ep_ring);
        kfree(ep_ring);
        return -1;
    }

    if (dci > xdev->max_dci)
        xdev->max_dci = dci;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->hcd_ep_priv = (void *)(uintptr_t)dci;
    xdev->intr_rings[dci] = ep_ring;
    xdev->intr_pipes[dci] = pipe;
    xhci_enqueue_trb(ep_ring, pipe->buf_phys, (uint32_t)pipe->buf_size,
                     (XHCI_TRB_NORMAL << 10) | (1U << 5) | (1U << 2));
    xhci_write32(hc->db_base + (uintptr_t)xdev->slot_id * 4U, dci);
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void xhci_hcd_close_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    usb_device_t *dev = pipe ? pipe->dev : NULL;
    xhci_device_t *xdev = dev ? (xhci_device_t *)dev->hcd_priv : NULL;
    if (!hc || !xdev)
        return;

    uint8_t dci = (uint8_t)(uintptr_t)pipe->hcd_ep_priv;
    if (dci < 2 || dci >= 32)
        return;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    xhci_ring_t *ep_ring = xdev->intr_rings[dci];
    xdev->intr_pipes[dci] = NULL;
    xdev->intr_rings[dci] = NULL;
    spinlock_release_irqrestore(&hc->lock, flags);

    xhci_send_cmd(hc, 0, 0,
                  (XHCI_TRB_STOP_EP_CMD << 10) | ((uint32_t)xdev->slot_id << 24) | ((uint32_t)dci << 16), NULL);

    if (ep_ring) {
        xhci_free_ring(ep_ring);
        kfree(ep_ring);
    }
}

static int xhci_hcd_reset_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    usb_device_t *dev = pipe ? pipe->dev : NULL;
    xhci_device_t *xdev = dev ? (xhci_device_t *)dev->hcd_priv : NULL;
    if (!hc || !xdev)
        return -1;

    uint8_t dci = (uint8_t)(uintptr_t)pipe->hcd_ep_priv;
    if (dci < 2 || dci >= 32)
        return -1;
    xhci_ring_t *ep_ring = xdev->intr_rings[dci];
    if (!ep_ring)
        return -1;

    xhci_send_cmd(hc, 0, 0,
                  (XHCI_TRB_RESET_EP_CMD << 10) | ((uint32_t)xdev->slot_id << 24) | ((uint32_t)dci << 16), NULL);

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    xhci_reset_ring(ep_ring);
    spinlock_release_irqrestore(&hc->lock, flags);

    if (xhci_send_cmd(hc, ep_ring->trbs_phys | 1ULL, 0,
                      (XHCI_TRB_SET_TR_DEQUEUE_CMD << 10) | ((uint32_t)xdev->slot_id << 24) | ((uint32_t)dci << 16),
                      NULL) != 0) {
        return -1;
    }

    spinlock_acquire_irqsave(&hc->lock, &flags);
    if (pipe->active) {
        xhci_enqueue_trb(ep_ring, pipe->buf_phys, (uint32_t)pipe->buf_size,
                         (XHCI_TRB_NORMAL << 10) | (1U << 5) | (1U << 2));
        xhci_write32(hc->db_base + (uintptr_t)xdev->slot_id * 4U, dci);
    }
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void xhci_hcd_free_dev(usb_hcd_t *hcd, usb_device_t *dev) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    xhci_device_t *xdev = dev ? (xhci_device_t *)dev->hcd_priv : NULL;
    if (!hc || !xdev)
        return;

    uint8_t slot_id = xdev->slot_id;
    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    if (slot_id < XHCI_MAX_SLOTS && hc->slots[slot_id] == xdev)
        hc->slots[slot_id] = NULL;
    for (int d = 0; d < 32; d++) {
        xdev->intr_pipes[d] = NULL;
    }
    spinlock_release_irqrestore(&hc->lock, flags);

    if (slot_id > 0 && slot_id < XHCI_MAX_SLOTS) {
        xhci_send_cmd(hc, 0, 0, (XHCI_TRB_DISABLE_SLOT_CMD << 10) | ((uint32_t)slot_id << 24), NULL);
        hc->dcbaa[slot_id] = 0;
    }

    for (int d = 0; d < 32; d++) {
        if (xdev->intr_rings[d]) {
            xhci_free_ring(xdev->intr_rings[d]);
            kfree(xdev->intr_rings[d]);
            xdev->intr_rings[d] = NULL;
        }
    }
    xhci_free_ring(&xdev->ep0_ring);
    if (xdev->input_ctx_phys)
        pmm_free_page(xdev->input_ctx_phys);
    if (xdev->device_ctx_phys)
        pmm_free_page(xdev->device_ctx_phys);
    dev->hcd_priv = NULL;
    kfree(xdev);
}

static void xhci_hcd_poll(usb_hcd_t *hcd) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    if (hc && hc->initialized)
        xhci_dispatch_drained(hc);
}

static void xhci_probe_or_detach_port(xhci_controller_t *hc, uint8_t port) {
    uintptr_t portsc_addr = hc->op_base + XHCI_OP_PORTSC_BASE + (uintptr_t)(port - 1U) * 0x10U;
    uint32_t portsc = xhci_read32(portsc_addr);

    if (portsc & XHCI_PORT_W1C_ALL) {
        xhci_write32(portsc_addr, XHCI_PORT_NEUTRAL(portsc) | (portsc & XHCI_PORT_W1C_ALL));
        portsc = xhci_read32(portsc_addr);
    }

    bool connected = (portsc & XHCI_PORT_CCS) != 0;
    usb_device_t *existing = hc->root_devices[port - 1];

    if (!connected && existing) {
        hc->root_devices[port - 1] = NULL;
        usb_detach_device(existing);
        return;
    }

    if (!connected || existing)
        return;

    if (!(portsc & XHCI_PORT_PED)) {
        uint8_t speed_hint = (uint8_t)((portsc >> 10) & 0xFU);
        bool is_ss = (hc->port_proto[port - 1] >= 3) || (speed_hint >= USB_SPEED_SUPER) ||
                     ((portsc & XHCI_PORT_PLS_MASK) == XHCI_PORT_PLS_INACTIVE) || ((portsc & XHCI_PORT_CAS) != 0);
        uint32_t reset_bit = XHCI_PORT_PR;
        if (is_ss && ((portsc & XHCI_PORT_CAS) || (portsc & XHCI_PORT_PLS_MASK) == XHCI_PORT_PLS_INACTIVE))
            reset_bit = XHCI_PORT_WPR;

        xhci_write32(portsc_addr, XHCI_PORT_NEUTRAL(portsc) | XHCI_PORT_PP | reset_bit);
        for (int t = 0; t < 250; t++) {
            usb_msleep(2);
            portsc = xhci_read32(portsc_addr);
            if (!(portsc & (XHCI_PORT_PR | XHCI_PORT_WPR)) &&
                (portsc & (XHCI_PORT_PED | XHCI_PORT_PRC | XHCI_PORT_WRC)))
                break;
        }
        /* Clear Reset / Link / Connect W1C bits preserving neutral state */
        xhci_write32(portsc_addr, XHCI_PORT_NEUTRAL(portsc) | (portsc & XHCI_PORT_W1C_ALL));
        portsc = xhci_read32(portsc_addr);
    }

    if (!(portsc & XHCI_PORT_CCS) || !(portsc & XHCI_PORT_PED))
        return;

    uint8_t speed = (uint8_t)((portsc >> 10) & 0xFU);
    if (speed == 0)
        speed = USB_SPEED_FULL;

    klog_info("xHCI: Root Port %u connected (%s, PORTSC=0x%08x)", port, usb_speed_name(speed), portsc);
    usb_device_t *ndev = usb_attach_device(&hc->hcd, NULL, port, speed);
    if (ndev)
        hc->root_devices[port - 1] = ndev;
}

static void xhci_hcd_check_ports(usb_hcd_t *hcd) {
    xhci_controller_t *hc = (xhci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    xhci_dispatch_drained(hc);
    for (uint8_t port = 1; port <= hc->max_ports; port++) {
        xhci_probe_or_detach_port(hc, port);
    }
}

static const usb_hcd_ops_t g_xhci_ops = {
    .control_transfer = xhci_hcd_control_transfer,
    .alloc_address = xhci_hcd_alloc_address,
    .update_ep0_mps = xhci_hcd_update_ep0_mps,
    .update_hub = xhci_hcd_update_hub,
    .config_intr_ep = xhci_hcd_config_intr_ep,
    .close_intr_ep = xhci_hcd_close_intr_ep,
    .reset_intr_ep = xhci_hcd_reset_intr_ep,
    .free_dev = xhci_hcd_free_dev,
    .poll = xhci_hcd_poll,
    .check_ports = xhci_hcd_check_ports,
};

/* ==============================================================================
 * Controller Initialization
 * ============================================================================== */
static bool xhci_init_controller(pci_device_t *pci_dev, size_t idx) {
    /* Force D0 active power state and clear sticky PME status (Intel Sunrise Point-LP 0x9d2f quirk) */
    uint8_t pm_cap = pci_find_capability(pci_dev, 0x01);
    if (pm_cap) {
        uint16_t pmcsr = pci_read16(pci_dev->bus, pci_dev->slot, pci_dev->func, (uint8_t)(pm_cap + 4));
        if ((pmcsr & 0x0003U) != 0 || (pmcsr & 0x8000U) != 0) {
            pmcsr = (uint16_t)((pmcsr & ~0x0003U) | 0x8000U); /* Set D0 and W1C PME_Status */
            pci_write16(pci_dev->bus, pci_dev->slot, pci_dev->func, (uint8_t)(pm_cap + 4), pmcsr);
            mdelay(10);
        }
    }

    pci_enable_bus_mastering(pci_dev);

    uintptr_t mmio_virt = pci_map_bar_uc(pci_dev, 0, 262144);
    if (!mmio_virt)
        return false;

    xhci_controller_t *hc = &g_xhci_controllers[idx];
    memset(hc, 0, sizeof(*hc));
    spinlock_init(&hc->lock);
    spinlock_init(&hc->cmd_lock);

    hc->pci_dev = pci_dev;
    hc->mmio_base = mmio_virt;
    hc->cap_base = mmio_virt;

    uint32_t cap0 = xhci_read32(hc->cap_base + XHCI_CAP_CAPLENGTH);
    uint8_t caplength = (uint8_t)(cap0 & 0xFFU);
    hc->hci_version = (uint16_t)(cap0 >> 16);
    uint32_t hcsparams1 = xhci_read32(hc->cap_base + XHCI_CAP_HCSPARAMS1);
    uint32_t hcsparams2 = xhci_read32(hc->cap_base + XHCI_CAP_HCSPARAMS2);
    uint32_t hccparams1 = xhci_read32(hc->cap_base + XHCI_CAP_HCCPARAMS1);
    uint32_t dboff = xhci_read32(hc->cap_base + XHCI_CAP_DBOFF);
    uint32_t rtsoff = xhci_read32(hc->cap_base + XHCI_CAP_RTSOFF);

    hc->op_base = hc->cap_base + caplength;
    hc->db_base = hc->cap_base + (dboff & ~0x3U);
    hc->rt_base = hc->cap_base + (rtsoff & ~0x1FU);

    hc->max_slots = (uint8_t)(hcsparams1 & 0xFFU);
    hc->max_ports = (uint8_t)((hcsparams1 >> 24) & 0xFFU);
    if (hc->max_ports > XHCI_MAX_PORTS)
        hc->max_ports = XHCI_MAX_PORTS;
    hc->ctx_size = (hccparams1 & 4U) ? 64 : 32;

    klog_info("xHCI: USB %x.%02x (PCI %02x:%02x.%u VID=%04x:%04x, Slots=%u, Ports=%u, Ctx=%uB)",
              hc->hci_version >> 8, hc->hci_version & 0xFFU, pci_dev->bus, pci_dev->slot, pci_dev->func,
              pci_dev->vendor_id, pci_dev->device_id, hc->max_slots, hc->max_ports, hc->ctx_size);

    /* 1. BIOS Handover, SMI Clear & Protocol Caps */
    xhci_parse_ext_caps_and_handover(hc);
    xhci_intel_switch_ports(pci_dev);

    /* 2. Wait up to 5 seconds for CNR == 0 before accessing op/rt regs */
    for (int t = 0; t < 5000; t++) {
        if (!(xhci_read32(hc->op_base + XHCI_OP_USBSTS) & XHCI_STS_CNR))
            break;
        mdelay(1);
    }
    if (xhci_read32(hc->op_base + XHCI_OP_USBSTS) & XHCI_STS_CNR) {
        klog_warn("xHCI: Controller Not Ready timed out");
        return false;
    }

    /* 3. Halt Controller & Reset (Wait CNR == 0 again) */
    uint32_t usbcmd = xhci_read32(hc->op_base + XHCI_OP_USBCMD);
    usbcmd &= ~(XHCI_CMD_RS | XHCI_CMD_INTE);
    xhci_write32(hc->op_base + XHCI_OP_USBCMD, usbcmd);
    for (int t = 0; t < 500; t++) {
        if (xhci_read32(hc->op_base + XHCI_OP_USBSTS) & XHCI_STS_HCH)
            break;
        mdelay(1);
    }

    xhci_write32(hc->op_base + XHCI_OP_USBCMD, XHCI_CMD_HCRST);
    for (int t = 0; t < 1000; t++) {
        uint32_t c = xhci_read32(hc->op_base + XHCI_OP_USBCMD);
        uint32_t s = xhci_read32(hc->op_base + XHCI_OP_USBSTS);
        if (!(c & XHCI_CMD_HCRST) && !(s & XHCI_STS_CNR))
            break;
        mdelay(1);
    }

    uint32_t pg_reg = xhci_read32(hc->op_base + XHCI_OP_PAGESIZE) & 0xFFFFU;
    hc->pagesize = pg_reg ? (1U << 12) : PAGE_SIZE;
    for (uint32_t b = 0; b < 16; b++) {
        if (pg_reg & (1U << b)) {
            hc->pagesize = 1U << (12U + b);
            break;
        }
    }

    uint8_t max_slots_en = (hc->max_slots >= XHCI_MAX_SLOTS) ? (XHCI_MAX_SLOTS - 1) : hc->max_slots;
    xhci_write32(hc->op_base + XHCI_OP_CONFIG, max_slots_en);

    /* 4. Allocate DCBAA & Scratchpads strictly below 4 GiB */
    uintptr_t dcbaa_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!dcbaa_phys)
        return false;
    memset((void *)PHYS_TO_VIRT(dcbaa_phys), 0, PAGE_SIZE);
    hc->dcbaa = (uint64_t *)PHYS_TO_VIRT(dcbaa_phys);
    hc->dcbaa_phys = dcbaa_phys;

    uint32_t max_sp = (((hcsparams2 >> 21) & 0x1FU) << 5) | ((hcsparams2 >> 27) & 0x1FU);
    if (max_sp > 0) {
        if (max_sp > 512)
            max_sp = 512;
        uintptr_t sp_arr_phys = pmm_alloc_page_below(0x100000000ULL);
        if (sp_arr_phys) {
            uint64_t *sp_arr = (uint64_t *)PHYS_TO_VIRT(sp_arr_phys);
            memset(sp_arr, 0, PAGE_SIZE);
            for (uint32_t i = 0; i < max_sp; i++) {
                uintptr_t sp_buf = pmm_alloc_page_below(0x100000000ULL);
                if (sp_buf) {
                    memset((void *)PHYS_TO_VIRT(sp_buf), 0, PAGE_SIZE);
                    sp_arr[i] = (uint64_t)sp_buf;
                }
            }
            hc->scratchpad_array = sp_arr;
            hc->scratchpad_array_phys = sp_arr_phys;
            hc->dcbaa[0] = (uint64_t)sp_arr_phys;
        }
    }
    xhci_write64(hc->op_base + XHCI_OP_DCBAAP, dcbaa_phys);

    /* 5. Control Bounce Page, Command Ring & Event Ring */
    uintptr_t bounce_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!bounce_phys)
        return false;
    memset((void *)PHYS_TO_VIRT(bounce_phys), 0, PAGE_SIZE);
    hc->ctrl_bounce_phys = bounce_phys;
    hc->ctrl_bounce_virt = (void *)PHYS_TO_VIRT(bounce_phys);

    if (!xhci_alloc_ring(&hc->cmd_ring, XHCI_RING_SIZE))
        return false;
    xhci_write64(hc->op_base + XHCI_OP_CRCR, hc->cmd_ring.trbs_phys | 1ULL);

    uintptr_t erst_phys = pmm_alloc_page_below(0x100000000ULL);
    uintptr_t ev_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!erst_phys || !ev_phys)
        return false;
    memset((void *)PHYS_TO_VIRT(erst_phys), 0, PAGE_SIZE);
    memset((void *)PHYS_TO_VIRT(ev_phys), 0, PAGE_SIZE);

    hc->erst = (xhci_erst_entry_t *)PHYS_TO_VIRT(erst_phys);
    hc->erst_phys = erst_phys;
    hc->event_ring = (xhci_trb_t *)PHYS_TO_VIRT(ev_phys);
    hc->event_ring_phys = ev_phys;
    hc->event_ring_dequeue = 0;
    hc->event_ring_cycle = 1;

    hc->erst[0].ring_segment_base_address = ev_phys;
    hc->erst[0].ring_segment_size = XHCI_RING_SIZE;

    /* 6. Program Primary Interrupter & Enable MSI */
    xhci_write32(hc->rt_base + 0x20 + 0x08, 1);
    xhci_write64(hc->rt_base + 0x20 + 0x10, erst_phys);
    xhci_write64(hc->rt_base + 0x20 + 0x18, ev_phys | (1ULL << 3));
    xhci_write32(hc->rt_base + 0x20 + 0x04, 160); /* Moderate IRQ rate ~40us */
    xhci_write32(hc->rt_base + 0x20 + 0x00, 3U);  /* Clear IP + Set IE */

    hc->irq_vector = (uint8_t)(XHCI_MSI_VEC_BASE + idx);
    isr_register_handler(hc->irq_vector, xhci_msi_handler);
    hc->msi_enabled = pci_enable_msi(pci_dev, hc->irq_vector);

    /* Clear pending statuses & start controller */
    xhci_write32(hc->op_base + XHCI_OP_USBSTS, 0x1CU);
    xhci_write32(hc->op_base + XHCI_OP_USBCMD, XHCI_CMD_RS | XHCI_CMD_INTE | XHCI_CMD_HSEE);
    for (int t = 0; t < 200; t++) {
        if (!(xhci_read32(hc->op_base + XHCI_OP_USBSTS) & XHCI_STS_HCH))
            break;
        mdelay(1);
    }

    /* 7. Power all root ports */
    for (uint8_t port = 1; port <= hc->max_ports; port++) {
        uintptr_t paddr = hc->op_base + XHCI_OP_PORTSC_BASE + (uintptr_t)(port - 1U) * 0x10U;
        uint32_t portsc = xhci_read32(paddr);
        if (!(portsc & XHCI_PORT_PP)) {
            xhci_write32(paddr, XHCI_PORT_NEUTRAL(portsc) | XHCI_PORT_PP);
        }
    }
    mdelay(100);

    hc->hcd.type = USB_HCD_XHCI;
    hc->hcd.name = "xHCI";
    hc->hcd.address_before_desc = true;
    hc->hcd.priv = hc;
    hc->hcd.ops = &g_xhci_ops;
    hc->initialized = true;

    usb_register_hcd(&hc->hcd);
    klog_info("xHCI: Controller ready (bus %u, msi=%d, vec=0x%x)", hc->hcd.bus_id, hc->msi_enabled, hc->irq_vector);

    /* 8. Probe connected root ports (USB 3.0 & USB 2.0) */
    for (uint8_t port = 1; port <= hc->max_ports; port++) {
        uintptr_t paddr = hc->op_base + XHCI_OP_PORTSC_BASE + (uintptr_t)(port - 1U) * 0x10U;
        uint32_t portsc = xhci_read32(paddr);
        if (portsc & XHCI_PORT_CCS)
            xhci_probe_or_detach_port(hc, port);
    }
    return true;
}

void xhci_poll(void) {
    for (size_t c = 0; c < g_xhci_count; c++) {
        if (g_xhci_controllers[c].initialized)
            xhci_dispatch_drained(&g_xhci_controllers[c]);
    }
}

bool xhci_is_active(void) {
    return g_xhci_count > 0;
}

size_t xhci_get_device_list_info(char *buf, size_t max_len) {
    return usb_get_device_list_info(buf, max_len);
}

void xhci_init(void) {
    g_xhci_count = 0;
    for (pci_device_t *dev = pci_get_device_list(); dev != NULL; dev = dev->next) {
        if (dev->class_code == 0x0C && dev->subclass == 0x03 && dev->prog_if == 0x30) {
            if (g_xhci_count < XHCI_MAX_CONTROLLERS) {
                if (xhci_init_controller(dev, g_xhci_count))
                    g_xhci_count++;
            }
        }
    }
    if (g_xhci_count == 0) {
        klog_info("xHCI: No xHCI USB 3.0 controllers found on PCI bus");
    }
}
