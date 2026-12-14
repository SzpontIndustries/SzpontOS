/*
 * SzpontOS - UHCI (Universal Host Controller Interface - USB 1.x) Driver
 * Supports legacy PC USB 1.1 ports, EHCI UHCI companions, hubs & external USB keyboards.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/pci.h>
#include <drivers/usb.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pit.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

#define MAX_UHCI_CONTROLLERS 4
#define UHCI_MAX_ROOT_PORTS 2

#define UHCI_USBCMD 0x00
#define UHCI_USBSTS 0x02
#define UHCI_USBINTR 0x04
#define UHCI_FRNUM 0x06
#define UHCI_FLBASEADD 0x08
#define UHCI_SOFMOD 0x0C
#define UHCI_PORTSC1 0x10
#define UHCI_PORTSC2 0x12

#define UHCI_CMD_RS (1 << 0)
#define UHCI_CMD_HCRESET (1 << 1)
#define UHCI_CMD_GRESET (1 << 2)
#define UHCI_CMD_CF (1 << 6)
#define UHCI_CMD_MAXP (1 << 7)

#define UHCI_STS_HCHALTED (1 << 5)

#define UHCI_PORT_CCS (1 << 0)
#define UHCI_PORT_CSC (1 << 1)
#define UHCI_PORT_PE (1 << 2)
#define UHCI_PORT_PEC (1 << 3)
#define UHCI_PORT_LSDA (1 << 8)
#define UHCI_PORT_PR (1 << 9)

#define UHCI_PTR_TERM (1 << 0)
#define UHCI_PTR_QH (1 << 1)

#define UHCI_TD_ACTIVE (1U << 23)
#define UHCI_TD_STALLED (1U << 22)
#define UHCI_TD_DBUF (1U << 21)
#define UHCI_TD_BABBLE (1U << 20)
#define UHCI_TD_NAK (1U << 19)
#define UHCI_TD_CRC (1U << 18)
#define UHCI_TD_BITSTUFF (1U << 17)
#define UHCI_TD_LS (1U << 26)
#define UHCI_TD_IOS (1U << 25)
#define UHCI_TD_IOC (1U << 24)
#define UHCI_TD_SPD (1U << 29)
#define UHCI_TD_CERR(n) (((uint32_t)(n) & 3U) << 27)
#define UHCI_TD_ERR_MASK (UHCI_TD_STALLED | UHCI_TD_DBUF | UHCI_TD_BABBLE | UHCI_TD_CRC | UHCI_TD_BITSTUFF)

#define UHCI_PID_SETUP 0x2D
#define UHCI_PID_IN 0x69
#define UHCI_PID_OUT 0xE1

typedef struct __attribute__((packed, aligned(16))) uhci_td {
    uint32_t link;
    uint32_t status;
    uint32_t token;
    uint32_t buffer;
} uhci_td_t;

typedef struct __attribute__((packed, aligned(16))) uhci_qh {
    uint32_t head;
    uint32_t element;
    uint32_t rsvd[2];
} uhci_qh_t;

typedef struct uhci_intr_priv {
    uhci_qh_t *qh;
    uint32_t qh_phys;
    uhci_td_t *td;
    uint32_t td_phys;
    uintptr_t dma_page_phys;
    usb_intr_pipe_t *pipe;
    struct uhci_intr_priv *next;
} uhci_intr_priv_t;

typedef struct uhci_controller {
    pci_device_t *pci_dev;
    uint16_t io_base;
    bool initialized;
    uint8_t next_address;

    uint32_t *frame_list;
    uintptr_t frame_list_phys;

    uhci_qh_t *intr_anchor;
    uint32_t intr_anchor_phys;
    uhci_qh_t *async_qh;
    uint32_t async_qh_phys;
    uhci_td_t *ctrl_tds;
    uintptr_t ctrl_tds_phys;
    uint8_t *ctrl_buf;
    uintptr_t ctrl_buf_phys;

    uhci_intr_priv_t *periodic_list;
    usb_device_t *root_children[UHCI_MAX_ROOT_PORTS];
    usb_hcd_t hcd;
    spinlock_t lock;
} uhci_controller_t;

static uhci_controller_t g_uhci[MAX_UHCI_CONTROLLERS];
static size_t g_uhci_count = 0;

static uint32_t uhci_td_token(uint8_t pid, uint8_t addr, uint8_t ep, uint8_t toggle, size_t len) {
    uint32_t maxlen = (len == 0) ? 0x7FFU : (uint32_t)(len - 1U);
    return (uint32_t)pid | ((uint32_t)(addr & 0x7F) << 8) | ((uint32_t)(ep & 0x0F) << 15) |
           ((uint32_t)(toggle & 1) << 19) | (maxlen << 21);
}

static void uhci_setup_td(uhci_td_t *td, uint32_t link, uint8_t pid, uint8_t addr, uint8_t ep,
                          uint8_t toggle, uint8_t speed, size_t len, uint32_t buf_phys, bool ioc) {
    td->link = link;
    uint32_t st = UHCI_TD_ACTIVE | UHCI_TD_CERR(3) | 0x7FFU;
    if (speed == USB_SPEED_LOW)
        st |= UHCI_TD_LS;
    if (ioc)
        st |= UHCI_TD_IOC;
    td->status = st;
    td->token = uhci_td_token(pid, addr, ep, toggle, len);
    td->buffer = (len > 0) ? buf_phys : 0;
}

static int uhci_hcd_control_transfer(usb_hcd_t *hcd, usb_device_t *dev, const usb_setup_pkt_t *setup,
                                     void *data, uint16_t len) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized || !dev || !setup || len > 1024)
        return -1;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    uint16_t mps = dev->ep0_max_packet ? dev->ep0_max_packet : 8;
    if (mps > 64)
        mps = 64;

    memcpy(hc->ctrl_buf, setup, sizeof(usb_setup_pkt_t));
    uint8_t *payload = hc->ctrl_buf + 64;
    uint32_t payload_phys = (uint32_t)(hc->ctrl_buf_phys + 64);
    bool is_in = (setup->bmRequestType & USB_DIR_IN) != 0;
    if (len > 0 && data && !is_in)
        memcpy(payload, data, len);

    /* Up to 128 TDs available in dedicated DMA page */
    int td_idx = 0;
    uint32_t td_base_phys = (uint32_t)hc->ctrl_tds_phys;
    uint8_t toggle = 0;

    /* Setup TD */
    uhci_setup_td(&hc->ctrl_tds[td_idx], td_base_phys + (uint32_t)((td_idx + 1) * sizeof(uhci_td_t)),
                  UHCI_PID_SETUP, dev->address, 0, toggle, dev->speed, sizeof(usb_setup_pkt_t),
                  (uint32_t)hc->ctrl_buf_phys, false);
    td_idx++;
    toggle ^= 1;

    /* Data TDs */
    size_t offset = 0;
    while (offset < len && td_idx < 120) {
        size_t chunk = len - offset;
        if (chunk > mps)
            chunk = mps;
        uint32_t next_link = (td_base_phys + (uint32_t)((td_idx + 1) * sizeof(uhci_td_t))) | 4U; /* Depth-first */
        uhci_setup_td(&hc->ctrl_tds[td_idx], next_link,
                      is_in ? UHCI_PID_IN : UHCI_PID_OUT, dev->address, 0, toggle, dev->speed,
                      chunk, payload_phys + (uint32_t)offset, false);
        offset += chunk;
        td_idx++;
        toggle ^= 1;
    }

    /* Fix last data TD link to status TD cleanly */
    int status_idx = td_idx;
    if (status_idx > 1)
        hc->ctrl_tds[status_idx - 1].link = td_base_phys + (uint32_t)(status_idx * sizeof(uhci_td_t));

    /* Status TD */
    uhci_setup_td(&hc->ctrl_tds[status_idx], UHCI_PTR_TERM,
                  (len > 0 && is_in) ? UHCI_PID_OUT : UHCI_PID_IN, dev->address, 0, 1, dev->speed,
                  0, 0, true);

    hc->async_qh->element = td_base_phys;
    __asm__ volatile("mfence" ::: "memory");

    int ret = -1;
    for (uint32_t elapsed = 0; elapsed < 500000; elapsed += 50) {
        __asm__ volatile("mfence" ::: "memory");
        bool err = false;
        for (int i = 0; i <= status_idx; i++) {
            uint32_t st = hc->ctrl_tds[i].status;
            if (st & UHCI_TD_ERR_MASK) {
                err = true;
                break;
            }
        }
        if (err)
            break;

        uint32_t st_status = hc->ctrl_tds[status_idx].status;
        if (!(st_status & UHCI_TD_ACTIVE)) {
            if (len > 0 && data && is_in) {
                size_t total_got = 0;
                for (int i = 1; i < status_idx; i++) {
                    uint32_t actlen = (hc->ctrl_tds[i].status + 1U) & 0x7FFU;
                    if ((hc->ctrl_tds[i].status & 0x7FFU) == 0x7FFU)
                        actlen = 0;
                    total_got += actlen;
                    if (actlen < mps)
                        break;
                }
                if (total_got > len)
                    total_got = len;
                memcpy(data, payload, total_got);
            }
            ret = 0;
            break;
        }
        /* Handle short-packet IN case where TD stops mid-data: re-point QH directly to status */
        if (len > 0 && is_in && hc->async_qh->element != UHCI_PTR_TERM) {
            uint32_t cur_elem = hc->async_qh->element & ~0xFU;
            int cur_i = (int)((cur_elem - td_base_phys) / sizeof(uhci_td_t));
            if (cur_i > 0 && cur_i < status_idx && !(hc->ctrl_tds[cur_i].status & UHCI_TD_ACTIVE) &&
                !(hc->ctrl_tds[cur_i].status & UHCI_TD_ERR_MASK)) {
                uint32_t got = (hc->ctrl_tds[cur_i].status + 1U) & 0x7FFU;
                if ((hc->ctrl_tds[cur_i].status & 0x7FFU) == 0x7FFU)
                    got = 0;
                if (got < mps) {
                    hc->async_qh->element = td_base_phys + (uint32_t)(status_idx * sizeof(uhci_td_t));
                }
            }
        }
        udelay(50);
    }

    hc->async_qh->element = UHCI_PTR_TERM;
    __asm__ volatile("mfence" ::: "memory");
    spinlock_release_irqrestore(&hc->lock, flags);
    return ret;
}

static int uhci_hcd_alloc_address(usb_hcd_t *hcd, usb_device_t *dev) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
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

static void uhci_rebuild_periodic_locked(uhci_controller_t *hc) {
    uint32_t link = hc->async_qh_phys | UHCI_PTR_QH;
    uhci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        cur->qh->head = link;
        link = cur->qh_phys | UHCI_PTR_QH;
        cur = cur->next;
    }
    __asm__ volatile("mfence" ::: "memory");
    hc->intr_anchor->head = link;
    __asm__ volatile("mfence" ::: "memory");
}

static int uhci_hcd_config_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->dev)
        return -1;

    uintptr_t dma_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!dma_phys)
        return -1;
    uint8_t *dma_virt = (uint8_t *)PHYS_TO_VIRT(dma_phys);
    memset(dma_virt, 0, PAGE_SIZE);

    uhci_intr_priv_t *priv = (uhci_intr_priv_t *)kzalloc(sizeof(uhci_intr_priv_t));
    if (!priv) {
        pmm_free_page(dma_phys);
        return -1;
    }
    priv->dma_page_phys = dma_phys;
    priv->qh = (uhci_qh_t *)dma_virt;
    priv->qh_phys = (uint32_t)dma_phys;
    priv->td = (uhci_td_t *)(dma_virt + 128);
    priv->td_phys = (uint32_t)(dma_phys + 128);
    priv->pipe = pipe;

    uhci_setup_td(priv->td, UHCI_PTR_TERM, UHCI_PID_IN, pipe->dev->address, pipe->ep_num,
                  pipe->toggle, pipe->dev->speed, pipe->buf_size, (uint32_t)pipe->buf_phys, true);
    priv->qh->element = priv->td_phys;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->hcd_ep_priv = priv;
    priv->next = hc->periodic_list;
    hc->periodic_list = priv;
    uhci_rebuild_periodic_locked(hc);
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void uhci_hcd_close_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return;

    uhci_intr_priv_t *target = (uhci_intr_priv_t *)pipe->hcd_ep_priv;
    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    uhci_intr_priv_t **pp = &hc->periodic_list;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            break;
        }
        pp = &(*pp)->next;
    }
    uhci_rebuild_periodic_locked(hc);
    pipe->hcd_ep_priv = NULL;
    spinlock_release_irqrestore(&hc->lock, flags);

    usb_msleep(3);
    pmm_free_page(target->dma_page_phys);
    kfree(target);
}

static int uhci_hcd_reset_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return -1;
    uhci_intr_priv_t *priv = (uhci_intr_priv_t *)pipe->hcd_ep_priv;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->toggle = 0;
    uhci_setup_td(priv->td, UHCI_PTR_TERM, UHCI_PID_IN, pipe->dev->address, pipe->ep_num,
                  pipe->toggle, pipe->dev->speed, pipe->buf_size, (uint32_t)pipe->buf_phys, true);
    priv->qh->element = priv->td_phys;
    __asm__ volatile("mfence" ::: "memory");
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void uhci_hcd_poll(usb_hcd_t *hcd) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    if (!spinlock_try_acquire(&hc->lock))
        return;

    uhci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        usb_intr_pipe_t *pipe = cur->pipe;
        if (pipe && pipe->active && !pipe->pending_halt_clear) {
            uint32_t st = cur->td->status;
            if (!(st & UHCI_TD_ACTIVE)) {
                if (st & UHCI_TD_STALLED) {
                    usb_pipe_mark_halted(pipe);
                } else {
                    if (!(st & UHCI_TD_ERR_MASK)) {
                        uint32_t act = (st + 1U) & 0x7FFU;
                        if ((st & 0x7FFU) == 0x7FFU)
                            act = 0;
                        if (act > 0 && act <= pipe->buf_size && pipe->on_data)
                            pipe->on_data(pipe, pipe->buf_virt, act);
                        pipe->toggle ^= 1;
                    }
                    uhci_setup_td(cur->td, UHCI_PTR_TERM, UHCI_PID_IN, pipe->dev->address, pipe->ep_num,
                                  pipe->toggle, pipe->dev->speed, pipe->buf_size,
                                  (uint32_t)pipe->buf_phys, true);
                    cur->qh->element = cur->td_phys;
                }
            }
        }
        cur = cur->next;
    }

    uint16_t sts = inw((uint16_t)(hc->io_base + UHCI_USBSTS));
    if (sts & 0x0F)
        outw((uint16_t)(hc->io_base + UHCI_USBSTS), sts & 0x0F);

    spinlock_release(&hc->lock);
}

static void uhci_probe_port(uhci_controller_t *hc, uint8_t port) {
    uint16_t reg = (uint16_t)(hc->io_base + UHCI_PORTSC1 + (port - 1) * 2);
    uint16_t st = inw(reg);
    if (st == 0xFFFF)
        return;

    if (st & UHCI_PORT_CSC)
        outw(reg, (uint16_t)(st | UHCI_PORT_CSC));

    usb_device_t *existing = hc->root_children[port - 1];
    bool connected = (inw(reg) & UHCI_PORT_CCS) != 0;

    if (connected && !existing) {
        usb_msleep(30);
        outw(reg, (uint16_t)((inw(reg) & ~(UHCI_PORT_CSC | UHCI_PORT_PEC)) | UHCI_PORT_PR));
        usb_msleep(55);
        outw(reg, (uint16_t)(inw(reg) & ~(UHCI_PORT_PR | UHCI_PORT_CSC | UHCI_PORT_PEC)));
        usb_msleep(10);
        outw(reg, (uint16_t)(inw(reg) | UHCI_PORT_PE | UHCI_PORT_CSC | UHCI_PORT_PEC));
        usb_msleep(10);

        uint16_t post = inw(reg);
        if (!(post & UHCI_PORT_CCS) || !(post & UHCI_PORT_PE))
            return;

        uint8_t speed = (post & UHCI_PORT_LSDA) ? USB_SPEED_LOW : USB_SPEED_FULL;
        usb_device_t *dev = usb_attach_device(&hc->hcd, NULL, port, speed);
        if (dev)
            hc->root_children[port - 1] = dev;
    } else if (!connected && existing) {
        hc->root_children[port - 1] = NULL;
        usb_detach_device(existing);
    }
}

static void uhci_hcd_check_ports(usb_hcd_t *hcd) {
    uhci_controller_t *hc = (uhci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    for (uint8_t p = 1; p <= UHCI_MAX_ROOT_PORTS; p++) {
        uint16_t st = inw((uint16_t)(hc->io_base + UHCI_PORTSC1 + (p - 1) * 2));
        if (st == 0xFFFF)
            continue;
        bool connected = (st & UHCI_PORT_CCS) != 0;
        bool has_child = (hc->root_children[p - 1] != NULL);
        if ((st & UHCI_PORT_CSC) || connected != has_child)
            uhci_probe_port(hc, p);
    }
}

static const usb_hcd_ops_t g_uhci_ops = {
    .control_transfer = uhci_hcd_control_transfer,
    .alloc_address = uhci_hcd_alloc_address,
    .config_intr_ep = uhci_hcd_config_intr_ep,
    .close_intr_ep = uhci_hcd_close_intr_ep,
    .reset_intr_ep = uhci_hcd_reset_intr_ep,
    .poll = uhci_hcd_poll,
    .check_ports = uhci_hcd_check_ports,
};

static bool uhci_init_controller(pci_device_t *pci_dev, size_t idx) {
    uint16_t io_base = (uint16_t)(pci_dev->bar[4] & ~0x1FU);
    if (!io_base || !pci_dev->bar_is_io[4])
        return false;

    uhci_controller_t *hc = &g_uhci[idx];
    memset(hc, 0, sizeof(*hc));
    hc->pci_dev = pci_dev;
    hc->io_base = io_base;
    hc->next_address = 1;
    spinlock_init(&hc->lock);

    pci_enable_bus_mastering(pci_dev);
    /* Clear legacy BIOS PIRQ / keyboard trap */
    pci_write16(pci_dev->bus, pci_dev->slot, pci_dev->func, 0xC0, 0x8F00U);

    outw((uint16_t)(io_base + UHCI_USBCMD), UHCI_CMD_GRESET);
    mdelay(15);
    outw((uint16_t)(io_base + UHCI_USBCMD), 0);
    outw((uint16_t)(io_base + UHCI_USBCMD), UHCI_CMD_HCRESET);
    for (int t = 0; t < 50; t++) {
        if (!(inw((uint16_t)(io_base + UHCI_USBCMD)) & UHCI_CMD_HCRESET))
            break;
        mdelay(1);
    }

    hc->frame_list_phys = pmm_alloc_page_below(0x100000000ULL);
    uintptr_t pool_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!hc->frame_list_phys || !pool_phys)
        return false;

    hc->frame_list = (uint32_t *)PHYS_TO_VIRT(hc->frame_list_phys);
    uint8_t *pool = (uint8_t *)PHYS_TO_VIRT(pool_phys);
    memset(pool, 0, PAGE_SIZE);

    hc->intr_anchor = (uhci_qh_t *)pool;
    hc->intr_anchor_phys = (uint32_t)pool_phys;
    hc->async_qh = (uhci_qh_t *)(pool + 64);
    hc->async_qh_phys = (uint32_t)(pool_phys + 64);
    hc->ctrl_tds = (uhci_td_t *)(pool + 128);
    hc->ctrl_tds_phys = pool_phys + 128;
    hc->ctrl_buf = pool + 2560;
    hc->ctrl_buf_phys = pool_phys + 2560;

    hc->async_qh->head = UHCI_PTR_TERM;
    hc->async_qh->element = UHCI_PTR_TERM;
    hc->intr_anchor->head = hc->async_qh_phys | UHCI_PTR_QH;
    hc->intr_anchor->element = UHCI_PTR_TERM;

    for (size_t i = 0; i < 1024; i++) {
        hc->frame_list[i] = hc->intr_anchor_phys | UHCI_PTR_QH;
    }

    outw((uint16_t)(io_base + UHCI_USBINTR), 0);
    outw((uint16_t)(io_base + UHCI_FRNUM), 0);
    outl((uint16_t)(io_base + UHCI_FLBASEADD), (uint32_t)hc->frame_list_phys);
    outb((uint16_t)(io_base + UHCI_SOFMOD), 64);
    outw((uint16_t)(io_base + UHCI_USBSTS), 0xFFFFU);
    outw((uint16_t)(io_base + UHCI_USBCMD), UHCI_CMD_RS | UHCI_CMD_CF | UHCI_CMD_MAXP);

    hc->hcd.type = USB_HCD_UHCI;
    hc->hcd.name = "UHCI";
    hc->hcd.address_before_desc = false;
    hc->hcd.priv = hc;
    hc->hcd.ops = &g_uhci_ops;
    hc->initialized = true;

    usb_register_hcd(&hc->hcd);
    klog_info("UHCI: USB 1.1 initialized (bus %u, I/O 0x%04x)", hc->hcd.bus_id, hc->io_base);

    for (uint8_t p = 1; p <= UHCI_MAX_ROOT_PORTS; p++) {
        uint16_t st = inw((uint16_t)(io_base + UHCI_PORTSC1 + (p - 1) * 2));
        if (st != 0xFFFF && (st & UHCI_PORT_CCS))
            uhci_probe_port(hc, p);
    }
    return true;
}

void uhci_init(void) {
    g_uhci_count = 0;
    for (pci_device_t *dev = pci_get_device_list(); dev != NULL; dev = dev->next) {
        if (dev->class_code == 0x0C && dev->subclass == 0x03 && dev->prog_if == 0x00) {
            if (g_uhci_count < MAX_UHCI_CONTROLLERS) {
                if (uhci_init_controller(dev, g_uhci_count))
                    g_uhci_count++;
            }
        }
    }
}
