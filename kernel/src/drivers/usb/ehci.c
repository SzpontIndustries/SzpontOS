/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Copyright (c) 2001 The NetBSD Foundation, Inc.
 * All rights reserved.
 * (C) Copyright by Szpont Industries. All rights reserved.
 *
 * SzpontOS - Complete EHCI (USB 2.0) Driver wired to Unified USB Core & Hubs
 */

#include <drivers/ehci.h>
#include <drivers/usb_hub.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pit.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

#define MAX_EHCI_CONTROLLERS 4
#define EHCI_CTRL_TIMEOUT_US 500000

static ehci_controller_t g_ehci_controllers[MAX_EHCI_CONTROLLERS];
static size_t g_ehci_count = 0;

static inline uint32_t ehci_read32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void ehci_write32(uintptr_t addr, uint32_t val) {
    *(volatile uint32_t *)addr = val;
}

/* Walk EHCI Extended Capabilities cleanly for USBLEGSUP (cap ID 0x01) */
static void ehci_bios_handover(ehci_controller_t *hc) {
    if (!hc->pci_dev)
        return;

    uint32_t hccparams = ehci_read32(hc->cap_base + EHCI_HCCPARAMS);
    uint8_t eecp = EHCI_HCC_EECP(hccparams);

    for (int hop = 0; hop < 16 && eecp >= 0x40; hop++) {
        uint32_t legsup = pci_read32(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, eecp);
        uint8_t cap_id = (uint8_t)(legsup & 0xFFU);
        uint8_t next_ptr = (uint8_t)((legsup >> 8) & 0xFFU);

        if (cap_id == 0x01) {
            if (legsup & EHCI_USBLEGSUP_BIOS_OWNED) {
                klog_info("EHCI: Requesting BIOS->OS handover (PCI %02x:%02x.%u, EECP 0x%02x)",
                          hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, eecp);
                pci_write8(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, (uint8_t)(eecp + 3), 1);

                for (int t = 0; t < 1000; t++) {
                    if (!(pci_read32(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, eecp) &
                          EHCI_USBLEGSUP_BIOS_OWNED))
                        break;
                    mdelay(1);
                }
                if (pci_read32(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, eecp) &
                    EHCI_USBLEGSUP_BIOS_OWNED) {
                    klog_warn("EHCI: BIOS handover timed out; clearing BIOS semaphore");
                    pci_write8(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, (uint8_t)(eecp + 2), 0);
                }
            }
            /* Disable all legacy SMIs & clear W1C SMI status bits */
            pci_write32(hc->pci_dev->bus, hc->pci_dev->slot, hc->pci_dev->func, (uint8_t)(eecp + 4), 0xE0000000U);
            break;
        }
        eecp = next_ptr;
    }
}

static void ehci_fill_qtd(ehci_qtd_t *qtd, uint32_t qtd_phys, uint32_t next_phys, uint32_t alt_phys,
                          uint32_t pid, uint32_t toggle, size_t len, uintptr_t buf_phys, bool ioc) {
    memset(qtd, 0, sizeof(*qtd));
    qtd->qtd_self_phys = qtd_phys;
    qtd->qtd_next = next_phys;
    qtd->qtd_altnext = alt_phys;

    uint32_t token = EHCI_QTD_ACTIVE | EHCI_QTD_CERR_MAX | pid | EHCI_QTD_BYTES(len);
    if (toggle)
        token |= EHCI_QTD_TOGGLE;
    if (ioc)
        token |= EHCI_QTD_IOC;
    qtd->qtd_status = token;

    if (len > 0 && buf_phys != 0) {
        qtd->qtd_buffer[0] = (uint32_t)(buf_phys & 0xFFFFFFFFULL);
        qtd->qtd_buffer_hi[0] = (uint32_t)(buf_phys >> 32);
        uintptr_t p1 = ALIGN_DOWN(buf_phys, PAGE_SIZE) + PAGE_SIZE;
        for (int p = 1; p < 5 && (uintptr_t)(p1 - buf_phys) < len; p++, p1 += PAGE_SIZE) {
            qtd->qtd_buffer[p] = (uint32_t)(p1 & 0xFFFFFFFFULL);
            qtd->qtd_buffer_hi[p] = (uint32_t)(p1 >> 32);
        }
    }
}

static void ehci_ring_async_doorbell(ehci_controller_t *hc) {
    uint32_t sts = ehci_read32(hc->op_base + EHCI_USBSTS);
    if (sts & EHCI_STS_IAA)
        ehci_write32(hc->op_base + EHCI_USBSTS, EHCI_STS_IAA);

    uint32_t cmd = ehci_read32(hc->op_base + EHCI_USBCMD);
    if (!(cmd & EHCI_CMD_ASE))
        return;

    ehci_write32(hc->op_base + EHCI_USBCMD, cmd | EHCI_CMD_IAAD);
    for (int t = 0; t < 200; t++) {
        if (ehci_read32(hc->op_base + EHCI_USBSTS) & EHCI_STS_IAA) {
            ehci_write32(hc->op_base + EHCI_USBSTS, EHCI_STS_IAA);
            return;
        }
        udelay(100);
    }
}

static void ehci_init_qh(ehci_qh_t *qh, uint32_t qh_phys, uint8_t addr, uint8_t ep, uint8_t speed,
                         uint16_t mps, bool is_ctrl, bool is_periodic, uint8_t tt_addr, uint8_t tt_port) {
    memset(qh, 0, sizeof(*qh));
    qh->qh_self_phys = qh_phys;

    uint32_t spd = (speed == USB_SPEED_HIGH) ? EHCI_QH_SPEED_HIGH :
                   ((speed == USB_SPEED_LOW) ? EHCI_QH_SPEED_LOW : EHCI_QH_SPEED_FULL);
    uint32_t ep_char = EHCI_QH_DEV_ADDR(addr) | EHCI_QH_EP_NUM(ep) | spd |
                       EHCI_QH_DTC | EHCI_QH_MAX_PACKET(mps);
    if (is_ctrl && speed != USB_SPEED_HIGH)
        ep_char |= EHCI_QH_CONTROL_EP;
    if (!is_periodic)
        ep_char |= EHCI_QH_RL(4);
    qh->qh_endp = ep_char;

    uint32_t cap = EHCI_QH_MULT(1);
    if (is_periodic) {
        if (speed == USB_SPEED_HIGH) {
            cap |= EHCI_QH_SMASK(0x01);
        } else {
            cap |= EHCI_QH_SMASK(0x01) | EHCI_QH_CMASK(0x1C);
            if (tt_addr != 0)
                cap |= EHCI_QH_HUB_ADDR(tt_addr) | EHCI_QH_HUB_PORT(tt_port);
        }
    } else if (speed != USB_SPEED_HIGH && tt_addr != 0) {
        /* Async Split transactions keep S-Mask and C-Mask at zero */
        cap |= EHCI_QH_HUB_ADDR(tt_addr) | EHCI_QH_HUB_PORT(tt_port);
    }
    qh->qh_endphub = cap;
    qh->qtd_next = EHCI_LINK_TERMINATE;
    qh->qtd_altnext = EHCI_LINK_TERMINATE;
}

static int ehci_hcd_control_transfer(usb_hcd_t *hcd, usb_device_t *dev, const usb_setup_pkt_t *setup,
                                     void *data, uint16_t len) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized || !dev || !setup || len > 2048)
        return -1;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);

    ehci_qtd_t *setup_qtd = &hc->ctrl_qtd_pool[0];
    ehci_qtd_t *data_qtd = &hc->ctrl_qtd_pool[1];
    ehci_qtd_t *status_qtd = &hc->ctrl_qtd_pool[2];

    uint32_t setup_phys = (uint32_t)hc->ctrl_qtd_pool_phys;
    uint32_t data_phys = setup_phys + (uint32_t)sizeof(ehci_qtd_t);
    uint32_t status_phys = data_phys + (uint32_t)sizeof(ehci_qtd_t);

    memcpy(hc->ctrl_data_buf, setup, sizeof(usb_setup_pkt_t));
    uint8_t *payload_buf = hc->ctrl_data_buf + 64;
    uintptr_t payload_phys = hc->ctrl_data_buf_phys + 64;

    bool is_in = (setup->bmRequestType & USB_DIR_IN) != 0;
    if (len > 0 && data && !is_in)
        memcpy(payload_buf, data, len);

    ehci_fill_qtd(status_qtd, status_phys, EHCI_LINK_TERMINATE, EHCI_LINK_TERMINATE,
                  (len > 0 && is_in) ? EHCI_QTD_PID_OUT : EHCI_QTD_PID_IN, 1, 0, 0, true);

    if (len > 0) {
        /* Route short IN packet termination directly to status_qtd via qtd_altnext */
        ehci_fill_qtd(data_qtd, data_phys, status_phys, status_phys,
                      is_in ? EHCI_QTD_PID_IN : EHCI_QTD_PID_OUT, 1, len, payload_phys, false);
        ehci_fill_qtd(setup_qtd, setup_phys, data_phys, EHCI_LINK_TERMINATE,
                      EHCI_QTD_PID_SETUP, 0, sizeof(usb_setup_pkt_t), hc->ctrl_data_buf_phys, false);
    } else {
        ehci_fill_qtd(setup_qtd, setup_phys, status_phys, EHCI_LINK_TERMINATE,
                      EHCI_QTD_PID_SETUP, 0, sizeof(usb_setup_pkt_t), hc->ctrl_data_buf_phys, false);
    }

    ehci_init_qh(hc->ctrl_qh, (uint32_t)hc->ctrl_qh_phys, dev->address, 0, dev->speed,
                 dev->ep0_max_packet ? dev->ep0_max_packet : 64, true, false,
                 dev->tt_addr, dev->tt_port);
    hc->ctrl_qh->qtd_next = setup_phys;
    hc->ctrl_qh->qh_link = (uint32_t)hc->async_head_qh_phys | EHCI_LINK_TYPE_QH;

    __asm__ volatile("mfence" ::: "memory");
    hc->async_head_qh->qh_link = (uint32_t)hc->ctrl_qh_phys | EHCI_LINK_TYPE_QH;
    __asm__ volatile("mfence" ::: "memory");

    int ret = -1;
    for (uint32_t elapsed = 0; elapsed < EHCI_CTRL_TIMEOUT_US; elapsed += 50) {
        __asm__ volatile("mfence" ::: "memory");
        uint32_t st = status_qtd->qtd_status;
        if (st & EHCI_QTD_HALTED)
            break;
        if (len > 0 && (data_qtd->qtd_status & EHCI_QTD_HALTED))
            break;
        if (setup_qtd->qtd_status & EHCI_QTD_HALTED)
            break;
        if (!(st & EHCI_QTD_ACTIVE)) {
            if (len > 0 && data && is_in) {
                uint32_t rem = EHCI_QTD_GET_BYTES(data_qtd->qtd_status);
                size_t got = (rem <= len) ? (len - rem) : len;
                memcpy(data, payload_buf, got);
            }
            ret = 0;
            break;
        }
        udelay(50);
    }

    hc->async_head_qh->qh_link = (uint32_t)hc->async_head_qh_phys | EHCI_LINK_TYPE_QH;
    __asm__ volatile("mfence" ::: "memory");
    ehci_ring_async_doorbell(hc);

    spinlock_release_irqrestore(&hc->lock, flags);
    return ret;
}

static int ehci_hcd_alloc_address(usb_hcd_t *hcd, usb_device_t *dev) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !dev)
        return -1;
    uint8_t new_addr = hc->next_address++;
    if (hc->next_address >= 127)
        hc->next_address = 1;
    if (usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_RECIP_DEVICE,
                             USB_REQ_SET_ADDRESS, new_addr, 0, NULL, 0) != 0)
        return -1;
    dev->address = new_addr;
    return 0;
}

static void ehci_rebuild_periodic_links_locked(ehci_controller_t *hc) {
    uint32_t head_phys = EHCI_LINK_TERMINATE;
    ehci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        cur->qh->qh_link = head_phys;
        head_phys = cur->qh_phys | EHCI_LINK_TYPE_QH;
        cur = cur->next;
    }
    __asm__ volatile("mfence" ::: "memory");
    hc->periodic_anchor_qh->qh_link = head_phys;
    __asm__ volatile("mfence" ::: "memory");
}

static int ehci_hcd_config_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->dev)
        return -1;

    uintptr_t dma_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!dma_phys)
        return -1;
    uint8_t *dma_virt = (uint8_t *)PHYS_TO_VIRT(dma_phys);
    memset(dma_virt, 0, PAGE_SIZE);

    ehci_intr_priv_t *ep_priv = (ehci_intr_priv_t *)kzalloc(sizeof(ehci_intr_priv_t));
    if (!ep_priv) {
        pmm_free_page(dma_phys);
        return -1;
    }

    ep_priv->dma_page_phys = dma_phys;
    ep_priv->qh = (ehci_qh_t *)dma_virt;
    ep_priv->qh_phys = (uint32_t)dma_phys;
    ep_priv->qtd = (ehci_qtd_t *)(dma_virt + 256);
    ep_priv->qtd_phys = (uint32_t)(dma_phys + 256);
    ep_priv->pipe = pipe;

    ehci_init_qh(ep_priv->qh, ep_priv->qh_phys, pipe->dev->address, pipe->ep_num, pipe->dev->speed,
                 pipe->max_packet, false, true, pipe->dev->tt_addr, pipe->dev->tt_port);
    ehci_fill_qtd(ep_priv->qtd, ep_priv->qtd_phys, EHCI_LINK_TERMINATE, EHCI_LINK_TERMINATE,
                  EHCI_QTD_PID_IN, pipe->toggle, pipe->buf_size, pipe->buf_phys, true);
    ep_priv->qh->qtd_next = ep_priv->qtd_phys;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->hcd_ep_priv = ep_priv;
    ep_priv->next = hc->periodic_list;
    hc->periodic_list = ep_priv;
    ehci_rebuild_periodic_links_locked(hc);
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void ehci_hcd_close_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return;

    ehci_intr_priv_t *target = (ehci_intr_priv_t *)pipe->hcd_ep_priv;
    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    ehci_intr_priv_t **pp = &hc->periodic_list;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            break;
        }
        pp = &(*pp)->next;
    }
    ehci_rebuild_periodic_links_locked(hc);
    pipe->hcd_ep_priv = NULL;
    spinlock_release_irqrestore(&hc->lock, flags);

    /* Ensure hardware frame advances past unlinked QH before freeing DMA memory */
    usb_msleep(4);
    if (target->dma_page_phys)
        pmm_free_page(target->dma_page_phys);
    kfree(target);
}

static int ehci_hcd_reset_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return -1;
    ehci_intr_priv_t *ep_priv = (ehci_intr_priv_t *)pipe->hcd_ep_priv;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->toggle = 0;
    ep_priv->qh->qtd_status = 0;
    ep_priv->qh->qtd_next = EHCI_LINK_TERMINATE;
    ehci_fill_qtd(ep_priv->qtd, ep_priv->qtd_phys, EHCI_LINK_TERMINATE, EHCI_LINK_TERMINATE,
                  EHCI_QTD_PID_IN, pipe->toggle, pipe->buf_size, pipe->buf_phys, true);
    ep_priv->qh->qtd_next = ep_priv->qtd_phys;
    __asm__ volatile("mfence" ::: "memory");
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void ehci_hcd_poll(usb_hcd_t *hcd) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    if (!spinlock_try_acquire(&hc->lock))
        return;

    ehci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        usb_intr_pipe_t *pipe = cur->pipe;
        if (pipe && pipe->active && !pipe->pending_halt_clear) {
            uint32_t token = cur->qtd->qtd_status;
            if (!(token & EHCI_QTD_ACTIVE)) {
                if (token & EHCI_QTD_HALTED) {
                    usb_pipe_mark_halted(pipe);
                } else {
                    if (!(token & (EHCI_QTD_BABBLE | EHCI_QTD_XACT_ERR | EHCI_QTD_DATA_BUFF_ERR))) {
                        uint32_t rem = EHCI_QTD_GET_BYTES(token);
                        if (rem < pipe->buf_size) {
                            size_t got = pipe->buf_size - rem;
                            if (pipe->on_data)
                                pipe->on_data(pipe, pipe->buf_virt, got);
                        }
                        pipe->toggle ^= 1;
                    }
                    cur->qh->qtd_status = 0;
                    ehci_fill_qtd(cur->qtd, cur->qtd_phys, EHCI_LINK_TERMINATE, EHCI_LINK_TERMINATE,
                                  EHCI_QTD_PID_IN, pipe->toggle, pipe->buf_size, pipe->buf_phys, true);
                    cur->qh->qtd_next = cur->qtd_phys;
                }
            }
        }
        cur = cur->next;
    }

    uint32_t sts = ehci_read32(hc->op_base + EHCI_USBSTS);
    if (sts & EHCI_STS_PCD) {
        ehci_write32(hc->op_base + EHCI_USBSTS, EHCI_STS_PCD);
        hc->hcd.port_change_pending = true;
        usb_wake_worker();
    }

    spinlock_release(&hc->lock);
}

static void ehci_probe_root_port(ehci_controller_t *hc, uint8_t port) {
    uintptr_t reg = hc->op_base + EHCI_PORTSC_BASE + (uintptr_t)(port - 1) * 4;
    uint32_t portsc = ehci_read32(reg);

    if (portsc & EHCI_PORT_CSC) {
        ehci_write32(reg, (portsc & ~EHCI_PORT_W1C_MASK) | EHCI_PORT_CSC);
        portsc = ehci_read32(reg);
    }

    usb_device_t *existing = hc->root_children[port - 1];
    bool connected = (portsc & EHCI_PORT_CCS) != 0 && !(portsc & EHCI_PORT_PO);

    if (connected && !existing) {
        /* Line status K-state (01) indicates Low-Speed -> immediately hand to Companion UHCI/OHCI */
        if (((portsc >> 10) & 0x03) == 1) {
            klog_info("EHCI: Port %u Low-Speed device -> handing to companion controller", port);
            ehci_write32(reg, (portsc & ~EHCI_PORT_W1C_MASK) | EHCI_PORT_PO);
            return;
        }

        usb_msleep(50);
        portsc = ehci_read32(reg);
        if (!(portsc & EHCI_PORT_CCS))
            return;

        ehci_write32(reg, (portsc & ~(EHCI_PORT_PE | EHCI_PORT_W1C_MASK)) | EHCI_PORT_PR);
        usb_msleep(55);
        portsc = ehci_read32(reg);
        ehci_write32(reg, portsc & ~(EHCI_PORT_PR | EHCI_PORT_W1C_MASK));
        for (int t = 0; t < 20; t++) {
            portsc = ehci_read32(reg);
            if (!(portsc & EHCI_PORT_PR))
                break;
            usb_msleep(5);
        }

        if (!(portsc & EHCI_PORT_CCS))
            return;

        /* If EHCI failed to enable port, chirp failed -> Full-Speed device, hand to Companion */
        if (!(portsc & EHCI_PORT_PE)) {
            klog_info("EHCI: Port %u Full-Speed chirp failed -> handing to companion controller", port);
            ehci_write32(reg, (portsc & ~EHCI_PORT_W1C_MASK) | EHCI_PORT_PO);
            return;
        }

        usb_device_t *dev = usb_attach_device(&hc->hcd, NULL, port, USB_SPEED_HIGH);
        if (dev)
            hc->root_children[port - 1] = dev;
    } else if (!connected && existing) {
        hc->root_children[port - 1] = NULL;
        usb_detach_device(existing);
    }
}

static void ehci_hcd_check_ports(usb_hcd_t *hcd) {
    ehci_controller_t *hc = (ehci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    for (uint8_t p = 1; p <= hc->max_ports && p <= EHCI_MAX_ROOT_PORTS; p++) {
        uint32_t portsc = ehci_read32(hc->op_base + EHCI_PORTSC_BASE + (uintptr_t)(p - 1) * 4);
        bool connected = (portsc & EHCI_PORT_CCS) != 0 && !(portsc & EHCI_PORT_PO);
        bool has_child = (hc->root_children[p - 1] != NULL);
        if ((portsc & EHCI_PORT_CSC) || connected != has_child)
            ehci_probe_root_port(hc, p);
    }
}

static const usb_hcd_ops_t g_ehci_ops = {
    .control_transfer = ehci_hcd_control_transfer,
    .alloc_address = ehci_hcd_alloc_address,
    .config_intr_ep = ehci_hcd_config_intr_ep,
    .close_intr_ep = ehci_hcd_close_intr_ep,
    .reset_intr_ep = ehci_hcd_reset_intr_ep,
    .poll = ehci_hcd_poll,
    .check_ports = ehci_hcd_check_ports,
};

static bool ehci_init_controller(pci_device_t *pci_dev, size_t idx) {
    ehci_controller_t *hc = &g_ehci_controllers[idx];
    memset(hc, 0, sizeof(*hc));
    hc->pci_dev = pci_dev;
    hc->next_address = 1;
    spinlock_init(&hc->lock);

    pci_enable_bus_mastering(pci_dev);
    uintptr_t bar0_virt = pci_map_bar_uc(pci_dev, 0, 8192);
    if (!bar0_virt)
        return false;

    hc->cap_base = bar0_virt;
    hc->cap_length = *(volatile uint8_t *)(hc->cap_base + EHCI_CAPLENGTH);
    hc->version = *(volatile uint16_t *)(hc->cap_base + EHCI_HCIVERSION);
    hc->op_base = hc->cap_base + hc->cap_length;

    uint32_t hcsparams = ehci_read32(hc->cap_base + EHCI_HCSPARAMS);
    uint32_t hccparams = ehci_read32(hc->cap_base + EHCI_HCCPARAMS);
    hc->max_ports = EHCI_HCS_N_PORTS(hcsparams);
    if (hc->max_ports > EHCI_MAX_ROOT_PORTS)
        hc->max_ports = EHCI_MAX_ROOT_PORTS;
    hc->has_64bit = EHCI_HCC_64BIT(hccparams) != 0;
    hc->has_ppc = EHCI_HCS_PPC(hcsparams) != 0;

    ehci_bios_handover(hc);

    /* Halt then reset controller cleanly */
    uint32_t cmd = ehci_read32(hc->op_base + EHCI_USBCMD);
    ehci_write32(hc->op_base + EHCI_USBCMD, cmd & ~EHCI_CMD_RS);
    for (int t = 0; t < 50; t++) {
        if (ehci_read32(hc->op_base + EHCI_USBSTS) & EHCI_STS_HCH)
            break;
        mdelay(1);
    }

    ehci_write32(hc->op_base + EHCI_USBCMD, EHCI_CMD_HCRESET);
    for (int t = 0; t < 250; t++) {
        if (!(ehci_read32(hc->op_base + EHCI_USBCMD) & EHCI_CMD_HCRESET))
            break;
        mdelay(1);
    }
    if (ehci_read32(hc->op_base + EHCI_USBCMD) & EHCI_CMD_HCRESET) {
        klog_error("EHCI: Controller reset timeout");
        return false;
    }

    /* Allocate 32-bit DMA (<4 GiB) Frame List and Control Pool */
    hc->periodic_frame_list_phys = pmm_alloc_page_below(0x100000000ULL);
    uintptr_t pool_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!hc->periodic_frame_list_phys || !pool_phys)
        return false;

    hc->periodic_frame_list = (uint32_t *)PHYS_TO_VIRT(hc->periodic_frame_list_phys);
    uint8_t *pool = (uint8_t *)PHYS_TO_VIRT(pool_phys);
    memset(pool, 0, PAGE_SIZE);

    hc->async_head_qh = (ehci_qh_t *)pool;
    hc->async_head_qh_phys = pool_phys;
    hc->periodic_anchor_qh = (ehci_qh_t *)(pool + 128);
    hc->periodic_anchor_phys = pool_phys + 128;
    hc->ctrl_qh = (ehci_qh_t *)(pool + 256);
    hc->ctrl_qh_phys = pool_phys + 256;
    hc->ctrl_qtd_pool = (ehci_qtd_t *)(pool + 512);
    hc->ctrl_qtd_pool_phys = pool_phys + 512;
    hc->ctrl_data_buf = pool + 1024;
    hc->ctrl_data_buf_phys = pool_phys + 1024;

    memset(hc->periodic_anchor_qh, 0, sizeof(ehci_qh_t));
    hc->periodic_anchor_qh->qh_self_phys = (uint32_t)hc->periodic_anchor_phys;
    hc->periodic_anchor_qh->qh_link = EHCI_LINK_TERMINATE;
    hc->periodic_anchor_qh->qtd_next = EHCI_LINK_TERMINATE;
    hc->periodic_anchor_qh->qtd_altnext = EHCI_LINK_TERMINATE;
    hc->periodic_anchor_qh->qtd_status = EHCI_QTD_HALTED;

    for (size_t i = 0; i < EHCI_FRAMELIST_COUNT; i++) {
        hc->periodic_frame_list[i] = (uint32_t)hc->periodic_anchor_phys | EHCI_LINK_TYPE_QH;
    }

    ehci_init_qh(hc->async_head_qh, (uint32_t)hc->async_head_qh_phys, 0, 0, USB_SPEED_HIGH, 64, false, false, 0, 0);
    hc->async_head_qh->qh_endp |= EHCI_QH_HRECL;
    hc->async_head_qh->qh_link = (uint32_t)hc->async_head_qh_phys | EHCI_LINK_TYPE_QH;
    hc->async_head_qh->qtd_status = EHCI_QTD_HALTED;

    if (hc->has_64bit)
        ehci_write32(hc->op_base + EHCI_CTRLDSSEGMENT, 0);

    ehci_write32(hc->op_base + EHCI_PERIODICLISTBASE, (uint32_t)hc->periodic_frame_list_phys);
    ehci_write32(hc->op_base + EHCI_ASYNCLISTADDR, (uint32_t)hc->async_head_qh_phys);
    ehci_write32(hc->op_base + EHCI_USBSTS, 0x3FU);
    ehci_write32(hc->op_base + EHCI_USBINTR, 0);

    ehci_write32(hc->op_base + EHCI_USBCMD, EHCI_CMD_RS | EHCI_CMD_ASE | EHCI_CMD_PSE | EHCI_CMD_ITC_1);
    ehci_write32(hc->op_base + EHCI_CONFIGFLAG, EHCI_CONFIGFLAG_ROUTE);
    (void)ehci_read32(hc->op_base + EHCI_CONFIGFLAG);

    for (int t = 0; t < 100; t++) {
        if (!(ehci_read32(hc->op_base + EHCI_USBSTS) & EHCI_STS_HCH))
            break;
        mdelay(1);
    }

    if (hc->has_ppc) {
        for (uint8_t p = 0; p < hc->max_ports; p++) {
            uint32_t psc = ehci_read32(hc->op_base + EHCI_PORTSC_BASE + (uintptr_t)p * 4);
            if (!(psc & EHCI_PORT_PP))
                ehci_write32(hc->op_base + EHCI_PORTSC_BASE + (uintptr_t)p * 4, (psc & ~EHCI_PORT_W1C_MASK) | EHCI_PORT_PP);
        }
        mdelay(25);
    }

    hc->hcd.type = USB_HCD_EHCI;
    hc->hcd.name = "EHCI";
    hc->hcd.address_before_desc = false;
    hc->hcd.priv = hc;
    hc->hcd.ops = &g_ehci_ops;
    hc->initialized = true;

    usb_register_hcd(&hc->hcd);
    klog_info("EHCI: USB 2.0 v%x.%02x initialized (bus %u, %u ports, 64bit=%d)",
              hc->version >> 8, hc->version & 0xFF, hc->hcd.bus_id, hc->max_ports, hc->has_64bit);

    for (uint8_t p = 1; p <= hc->max_ports; p++) {
        uint32_t psc = ehci_read32(hc->op_base + EHCI_PORTSC_BASE + (uintptr_t)(p - 1) * 4);
        if (psc & EHCI_PORT_CCS)
            ehci_probe_root_port(hc, p);
    }
    return true;
}

void ehci_init(void) {
    g_ehci_count = 0;
    for (pci_device_t *dev = pci_get_device_list(); dev != NULL; dev = dev->next) {
        if (dev->class_code == 0x0C && dev->subclass == 0x03 && dev->prog_if == 0x20) {
            if (g_ehci_count < MAX_EHCI_CONTROLLERS) {
                if (ehci_init_controller(dev, g_ehci_count))
                    g_ehci_count++;
            }
        }
    }
}

void ehci_poll(void) {
    for (size_t i = 0; i < g_ehci_count; i++) {
        ehci_hcd_poll(&g_ehci_controllers[i].hcd);
    }
}

bool ehci_is_active(void) {
    return g_ehci_count > 0;
}

size_t ehci_get_device_list_info(char *buf, size_t max_len) {
    (void)buf;
    (void)max_len;
    return 0;
}
