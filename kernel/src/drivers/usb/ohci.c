/*
 * SzpontOS - OHCI (Open Host Controller Interface - USB 1.x) Driver
 * Supports AMD/NVIDIA/Laptop OHCI controllers & EHCI OHCI companions.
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

#define MAX_OHCI_CONTROLLERS 4
#define OHCI_MAX_ROOT_PORTS 15

#define OHCI_REVISION 0x00
#define OHCI_CONTROL 0x04
#define OHCI_CMDSTATUS 0x08
#define OHCI_INTRSTATUS 0x0C
#define OHCI_INTRENABLE 0x10
#define OHCI_INTRDISABLE 0x14
#define OHCI_HCCA 0x18
#define OHCI_CONTROLHEADED 0x20
#define OHCI_CONTROLCURRENTED 0x24
#define OHCI_FMINTERVAL 0x34
#define OHCI_PERIODICSTART 0x40
#define OHCI_RHDESCRIPTORA 0x48
#define OHCI_RHSTATUS 0x50
#define OHCI_RHPORTSTATUS 0x54

#define OHCI_CTRL_PLE (1U << 2)
#define OHCI_CTRL_CLE (1U << 4)
#define OHCI_CTRL_HCFS_MASK (3U << 6)
#define OHCI_CTRL_HCFS_OP (2U << 6)
#define OHCI_CTRL_IR (1U << 8)

#define OHCI_CMD_HCR (1U << 0)
#define OHCI_CMD_CLF (1U << 1)
#define OHCI_CMD_OCR (1U << 3)

#define OHCI_RH_PORT_CCS (1U << 0)
#define OHCI_RH_PORT_PES (1U << 1)
#define OHCI_RH_PORT_PRS (1U << 4)
#define OHCI_RH_PORT_PPS (1U << 8)
#define OHCI_RH_PORT_LSDA (1U << 9)
#define OHCI_RH_PORT_CSC (1U << 16)
#define OHCI_RH_PORT_PESC (1U << 17)
#define OHCI_RH_PORT_PRSC (1U << 20)

#define OHCI_TD_R (1U << 18)
#define OHCI_TD_DP_SETUP (0U << 19)
#define OHCI_TD_DP_OUT (1U << 19)
#define OHCI_TD_DP_IN (2U << 19)
#define OHCI_TD_T_DATA0 (2U << 24)
#define OHCI_TD_T_DATA1 (3U << 24)
#define OHCI_TD_CC_SHIFT 28

typedef struct __attribute__((packed, aligned(256))) ohci_hcca {
    uint32_t int_table[32];
    uint16_t frame_no;
    uint16_t pad1;
    uint32_t done_head;
    uint8_t rsvd[116];
} ohci_hcca_t;

typedef struct __attribute__((packed, aligned(16))) ohci_td {
    uint32_t info;
    uint32_t cbp;
    uint32_t next_td;
    uint32_t be;
} ohci_td_t;

typedef struct __attribute__((packed, aligned(16))) ohci_ed {
    uint32_t info;
    uint32_t tail_p;
    uint32_t head_p;
    uint32_t next_ed;
} ohci_ed_t;

typedef struct ohci_intr_priv {
    ohci_ed_t *ed;
    uint32_t ed_phys;
    ohci_td_t *td;
    uint32_t td_phys;
    ohci_td_t *tail_td;
    uint32_t tail_phys;
    uintptr_t dma_page_phys;
    usb_intr_pipe_t *pipe;
    struct ohci_intr_priv *next;
} ohci_intr_priv_t;

typedef struct ohci_controller {
    pci_device_t *pci_dev;
    uintptr_t mmio;
    uint8_t max_ports;
    bool initialized;
    uint8_t next_address;

    ohci_hcca_t *hcca;
    uintptr_t hcca_phys;
    ohci_ed_t *ctrl_ed;
    uintptr_t ctrl_ed_phys;
    ohci_td_t *ctrl_tds;
    uintptr_t ctrl_tds_phys;
    uint8_t *ctrl_buf;
    uintptr_t ctrl_buf_phys;

    ohci_intr_priv_t *periodic_list;
    usb_device_t *root_children[OHCI_MAX_ROOT_PORTS];
    usb_hcd_t hcd;
    spinlock_t lock;
} ohci_controller_t;

static ohci_controller_t g_ohci[MAX_OHCI_CONTROLLERS];
static size_t g_ohci_count = 0;

static inline uint32_t ohci_r32(uintptr_t addr) {
    return *(volatile uint32_t *)addr;
}

static inline void ohci_w32(uintptr_t addr, uint32_t v) {
    *(volatile uint32_t *)addr = v;
}

static void ohci_setup_td(ohci_td_t *td, uint32_t dp_flags, uint32_t toggle_flags,
                          uint32_t buf_phys, size_t len, uint32_t next_phys) {
    td->info = (15U << OHCI_TD_CC_SHIFT) | dp_flags | toggle_flags | OHCI_TD_R | (7U << 21);
    if (len > 0 && buf_phys != 0) {
        td->cbp = buf_phys;
        td->be = buf_phys + (uint32_t)len - 1U;
    } else {
        td->cbp = 0;
        td->be = 0;
    }
    td->next_td = next_phys;
}

static int ohci_hcd_control_transfer(usb_hcd_t *hcd, usb_device_t *dev, const usb_setup_pkt_t *setup,
                                     void *data, uint16_t len) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized || !dev || !setup || len > 1024)
        return -1;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    uint32_t ctrl = ohci_r32(hc->mmio + OHCI_CONTROL);
    ohci_w32(hc->mmio + OHCI_CONTROL, ctrl & ~OHCI_CTRL_CLE);

    memcpy(hc->ctrl_buf, setup, sizeof(usb_setup_pkt_t));
    uint8_t *payload = hc->ctrl_buf + 64;
    uint32_t payload_phys = (uint32_t)(hc->ctrl_buf_phys + 64);
    bool is_in = (setup->bmRequestType & USB_DIR_IN) != 0;
    if (len > 0 && data && !is_in)
        memcpy(payload, data, len);

    uint32_t td0 = (uint32_t)hc->ctrl_tds_phys;
    uint32_t td1 = td0 + (uint32_t)sizeof(ohci_td_t);
    uint32_t td2 = td1 + (uint32_t)sizeof(ohci_td_t);
    uint32_t tail = td2 + (uint32_t)sizeof(ohci_td_t);
    memset(&hc->ctrl_tds[3], 0, sizeof(ohci_td_t));

    if (len > 0) {
        ohci_setup_td(&hc->ctrl_tds[0], OHCI_TD_DP_SETUP, OHCI_TD_T_DATA0,
                      (uint32_t)hc->ctrl_buf_phys, sizeof(usb_setup_pkt_t), td1);
        ohci_setup_td(&hc->ctrl_tds[1], is_in ? OHCI_TD_DP_IN : OHCI_TD_DP_OUT,
                      OHCI_TD_T_DATA1, payload_phys, len, td2);
        ohci_setup_td(&hc->ctrl_tds[2], is_in ? OHCI_TD_DP_OUT : OHCI_TD_DP_IN,
                      OHCI_TD_T_DATA1, 0, 0, tail);
    } else {
        ohci_setup_td(&hc->ctrl_tds[0], OHCI_TD_DP_SETUP, OHCI_TD_T_DATA0,
                      (uint32_t)hc->ctrl_buf_phys, sizeof(usb_setup_pkt_t), td2);
        ohci_setup_td(&hc->ctrl_tds[2], OHCI_TD_DP_IN, OHCI_TD_T_DATA1, 0, 0, tail);
    }

    uint16_t mps = dev->ep0_max_packet ? dev->ep0_max_packet : 8;
    uint32_t ed_info = (uint32_t)(dev->address & 0x7F) | ((uint32_t)(mps & 0x7FF) << 16);
    if (dev->speed == USB_SPEED_LOW)
        ed_info |= (1U << 13);

    hc->ctrl_ed->info = ed_info;
    hc->ctrl_ed->head_p = td0;
    hc->ctrl_ed->tail_p = tail;
    hc->ctrl_ed->next_ed = 0;

    ohci_w32(hc->mmio + OHCI_CONTROLHEADED, (uint32_t)hc->ctrl_ed_phys);
    ohci_w32(hc->mmio + OHCI_CONTROLCURRENTED, 0);
    ohci_w32(hc->mmio + OHCI_CONTROL, ctrl | OHCI_CTRL_CLE);
    ohci_w32(hc->mmio + OHCI_CMDSTATUS, OHCI_CMD_CLF);

    int ret = -1;
    for (uint32_t elapsed = 0; elapsed < 500000; elapsed += 50) {
        __asm__ volatile("mfence" ::: "memory");
        uint32_t hp = hc->ctrl_ed->head_p;
        if (hp & 1U) /* Halted */
            break;
        if ((hp & ~0xFU) == tail) {
            uint8_t st_cc = (uint8_t)(hc->ctrl_tds[2].info >> OHCI_TD_CC_SHIFT);
            if (st_cc == 0) {
                if (len > 0 && data && is_in) {
                    uint32_t cbp = hc->ctrl_tds[1].cbp;
                    size_t got = (cbp == 0) ? len : (size_t)(cbp - payload_phys);
                    if (got > len)
                        got = len;
                    memcpy(data, payload, got);
                }
                ret = 0;
            }
            break;
        }
        udelay(50);
    }

    ohci_w32(hc->mmio + OHCI_CONTROL, ohci_r32(hc->mmio + OHCI_CONTROL) & ~OHCI_CTRL_CLE);
    ohci_w32(hc->mmio + OHCI_CONTROLHEADED, 0);
    spinlock_release_irqrestore(&hc->lock, flags);
    return ret;
}

static int ohci_hcd_alloc_address(usb_hcd_t *hcd, usb_device_t *dev) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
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

static void ohci_rebuild_periodic_locked(ohci_controller_t *hc) {
    uint32_t head = 0;
    ohci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        cur->ed->next_ed = head;
        head = cur->ed_phys;
        cur = cur->next;
    }
    __asm__ volatile("mfence" ::: "memory");
    for (int i = 0; i < 32; i++) {
        hc->hcca->int_table[i] = head;
    }
    __asm__ volatile("mfence" ::: "memory");
}

static void ohci_arm_intr_td(ohci_intr_priv_t *priv) {
    usb_intr_pipe_t *pipe = priv->pipe;
    ohci_setup_td(priv->td, OHCI_TD_DP_IN,
                  pipe->toggle ? OHCI_TD_T_DATA1 : OHCI_TD_T_DATA0,
                  (uint32_t)pipe->buf_phys, pipe->buf_size, priv->tail_phys);
    priv->ed->tail_p = priv->tail_phys;
    priv->ed->head_p = priv->td_phys;
}

static int ohci_hcd_config_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->dev)
        return -1;

    uintptr_t dma_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!dma_phys)
        return -1;
    uint8_t *dma_virt = (uint8_t *)PHYS_TO_VIRT(dma_phys);
    memset(dma_virt, 0, PAGE_SIZE);

    ohci_intr_priv_t *priv = (ohci_intr_priv_t *)kzalloc(sizeof(ohci_intr_priv_t));
    if (!priv) {
        pmm_free_page(dma_phys);
        return -1;
    }
    priv->dma_page_phys = dma_phys;
    priv->ed = (ohci_ed_t *)dma_virt;
    priv->ed_phys = (uint32_t)dma_phys;
    priv->td = (ohci_td_t *)(dma_virt + 64);
    priv->td_phys = (uint32_t)(dma_phys + 64);
    priv->tail_td = (ohci_td_t *)(dma_virt + 128);
    priv->tail_phys = (uint32_t)(dma_phys + 128);
    priv->pipe = pipe;

    uint32_t info = (uint32_t)(pipe->dev->address & 0x7F) | ((uint32_t)(pipe->ep_num & 0x0F) << 7) |
                    (2U << 11) /* IN */ | ((uint32_t)(pipe->max_packet & 0x7FF) << 16);
    if (pipe->dev->speed == USB_SPEED_LOW)
        info |= (1U << 13);
    priv->ed->info = info;
    ohci_arm_intr_td(priv);

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->hcd_ep_priv = priv;
    priv->next = hc->periodic_list;
    hc->periodic_list = priv;
    ohci_rebuild_periodic_locked(hc);
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void ohci_hcd_close_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return;

    ohci_intr_priv_t *target = (ohci_intr_priv_t *)pipe->hcd_ep_priv;
    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    ohci_intr_priv_t **pp = &hc->periodic_list;
    while (*pp) {
        if (*pp == target) {
            *pp = target->next;
            break;
        }
        pp = &(*pp)->next;
    }
    ohci_rebuild_periodic_locked(hc);
    pipe->hcd_ep_priv = NULL;
    spinlock_release_irqrestore(&hc->lock, flags);

    usb_msleep(3);
    pmm_free_page(target->dma_page_phys);
    kfree(target);
}

static int ohci_hcd_reset_intr_ep(usb_hcd_t *hcd, usb_intr_pipe_t *pipe) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !pipe || !pipe->hcd_ep_priv)
        return -1;
    ohci_intr_priv_t *priv = (ohci_intr_priv_t *)pipe->hcd_ep_priv;

    uint64_t flags;
    spinlock_acquire_irqsave(&hc->lock, &flags);
    pipe->toggle = 0;
    ohci_arm_intr_td(priv);
    spinlock_release_irqrestore(&hc->lock, flags);
    return 0;
}

static void ohci_hcd_poll(usb_hcd_t *hcd) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    if (!spinlock_try_acquire(&hc->lock))
        return;

    ohci_intr_priv_t *cur = hc->periodic_list;
    while (cur) {
        usb_intr_pipe_t *pipe = cur->pipe;
        if (pipe && pipe->active && !pipe->pending_halt_clear) {
            uint32_t hp = cur->ed->head_p;
            if ((hp & ~0xFU) == cur->tail_phys || (hp & 1U)) {
                uint8_t cc = (uint8_t)(cur->td->info >> OHCI_TD_CC_SHIFT);
                if (cc == 4 /* STALL */) {
                    usb_pipe_mark_halted(pipe);
                } else {
                    if (cc == 0 || cc == 9 /* DATAUNDERRUN */) {
                        uint32_t cbp = cur->td->cbp;
                        size_t got = (cbp == 0) ? pipe->buf_size : (size_t)(cbp - (uint32_t)pipe->buf_phys);
                        if (got > 0 && got <= pipe->buf_size && pipe->on_data)
                            pipe->on_data(pipe, pipe->buf_virt, got);
                        pipe->toggle ^= 1;
                    }
                    ohci_arm_intr_td(cur);
                }
            }
        }
        cur = cur->next;
    }

    uint32_t isr = ohci_r32(hc->mmio + OHCI_INTRSTATUS);
    if (isr & (1U << 6)) { /* RHSC */
        ohci_w32(hc->mmio + OHCI_INTRSTATUS, 1U << 6);
        hc->hcd.port_change_pending = true;
        usb_wake_worker();
    }
    spinlock_release(&hc->lock);
}

static void ohci_probe_port(ohci_controller_t *hc, uint8_t port) {
    uintptr_t reg = hc->mmio + OHCI_RHPORTSTATUS + (uintptr_t)(port - 1) * 4;
    uint32_t st = ohci_r32(reg);
    if (st & (OHCI_RH_PORT_CSC | OHCI_RH_PORT_PESC | OHCI_RH_PORT_PRSC))
        ohci_w32(reg, st & (OHCI_RH_PORT_CSC | OHCI_RH_PORT_PESC | OHCI_RH_PORT_PRSC));

    usb_device_t *existing = hc->root_children[port - 1];
    bool connected = (ohci_r32(reg) & OHCI_RH_PORT_CCS) != 0;

    if (connected && !existing) {
        usb_msleep(30);
        ohci_w32(reg, OHCI_RH_PORT_PRS);
        for (int t = 0; t < 30; t++) {
            usb_msleep(5);
            if (!(ohci_r32(reg) & OHCI_RH_PORT_PRS))
                break;
        }
        ohci_w32(reg, OHCI_RH_PORT_CSC | OHCI_RH_PORT_PESC | OHCI_RH_PORT_PRSC);
        usb_msleep(10);

        uint32_t post = ohci_r32(reg);
        if (!(post & OHCI_RH_PORT_CCS) || !(post & OHCI_RH_PORT_PES))
            return;

        uint8_t speed = (post & OHCI_RH_PORT_LSDA) ? USB_SPEED_LOW : USB_SPEED_FULL;
        usb_device_t *dev = usb_attach_device(&hc->hcd, NULL, port, speed);
        if (dev)
            hc->root_children[port - 1] = dev;
    } else if (!connected && existing) {
        hc->root_children[port - 1] = NULL;
        usb_detach_device(existing);
    }
}

static void ohci_hcd_check_ports(usb_hcd_t *hcd) {
    ohci_controller_t *hc = (ohci_controller_t *)hcd->priv;
    if (!hc || !hc->initialized)
        return;
    for (uint8_t p = 1; p <= hc->max_ports && p <= OHCI_MAX_ROOT_PORTS; p++) {
        uint32_t st = ohci_r32(hc->mmio + OHCI_RHPORTSTATUS + (uintptr_t)(p - 1) * 4);
        bool connected = (st & OHCI_RH_PORT_CCS) != 0;
        bool has_child = (hc->root_children[p - 1] != NULL);
        if ((st & OHCI_RH_PORT_CSC) || connected != has_child)
            ohci_probe_port(hc, p);
    }
}

static const usb_hcd_ops_t g_ohci_ops = {
    .control_transfer = ohci_hcd_control_transfer,
    .alloc_address = ohci_hcd_alloc_address,
    .config_intr_ep = ohci_hcd_config_intr_ep,
    .close_intr_ep = ohci_hcd_close_intr_ep,
    .reset_intr_ep = ohci_hcd_reset_intr_ep,
    .poll = ohci_hcd_poll,
    .check_ports = ohci_hcd_check_ports,
};

static bool ohci_init_controller(pci_device_t *pci_dev, size_t idx) {
    ohci_controller_t *hc = &g_ohci[idx];
    memset(hc, 0, sizeof(*hc));
    hc->pci_dev = pci_dev;
    hc->next_address = 1;
    spinlock_init(&hc->lock);

    pci_enable_bus_mastering(pci_dev);
    hc->mmio = pci_map_bar_uc(pci_dev, 0, 4096);
    if (!hc->mmio)
        return false;

    /* SMM BIOS handover if InterruptRouting bit is active */
    if (ohci_r32(hc->mmio + OHCI_CONTROL) & OHCI_CTRL_IR) {
        ohci_w32(hc->mmio + OHCI_CMDSTATUS, OHCI_CMD_OCR);
        for (int t = 0; t < 500; t++) {
            if (!(ohci_r32(hc->mmio + OHCI_CONTROL) & OHCI_CTRL_IR))
                break;
            mdelay(1);
        }
    }

    uint32_t fm_interval = ohci_r32(hc->mmio + OHCI_FMINTERVAL);
    ohci_w32(hc->mmio + OHCI_INTRDISABLE, 0x8000007FU);
    ohci_w32(hc->mmio + OHCI_CMDSTATUS, OHCI_CMD_HCR);
    for (int t = 0; t < 50; t++) {
        if (!(ohci_r32(hc->mmio + OHCI_CMDSTATUS) & OHCI_CMD_HCR))
            break;
        mdelay(1);
    }
    if ((fm_interval & 0x3FFFU) == 0)
        fm_interval = 0x27782EDFU;
    ohci_w32(hc->mmio + OHCI_FMINTERVAL, fm_interval);
    ohci_w32(hc->mmio + OHCI_PERIODICSTART, ((fm_interval & 0x3FFFU) * 9U) / 10U);

    hc->hcca_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!hc->hcca_phys)
        return false;
    uint8_t *pool = (uint8_t *)PHYS_TO_VIRT(hc->hcca_phys);
    memset(pool, 0, PAGE_SIZE);

    hc->hcca = (ohci_hcca_t *)pool;
    hc->ctrl_ed = (ohci_ed_t *)(pool + 256);
    hc->ctrl_ed_phys = hc->hcca_phys + 256;
    hc->ctrl_tds = (ohci_td_t *)(pool + 320);
    hc->ctrl_tds_phys = hc->hcca_phys + 320;
    hc->ctrl_buf = pool + 1024;
    hc->ctrl_buf_phys = hc->hcca_phys + 1024;

    ohci_w32(hc->mmio + OHCI_HCCA, (uint32_t)hc->hcca_phys);
    ohci_w32(hc->mmio + OHCI_CONTROL, OHCI_CTRL_HCFS_OP | OHCI_CTRL_PLE);

    uint32_t rha = ohci_r32(hc->mmio + OHCI_RHDESCRIPTORA);
    hc->max_ports = (uint8_t)(rha & 0xFFU);
    if (hc->max_ports > OHCI_MAX_ROOT_PORTS)
        hc->max_ports = OHCI_MAX_ROOT_PORTS;

    /* Power on all root ports */
    ohci_w32(hc->mmio + OHCI_RHSTATUS, 1U << 16);
    for (uint8_t p = 1; p <= hc->max_ports; p++) {
        ohci_w32(hc->mmio + OHCI_RHPORTSTATUS + (uintptr_t)(p - 1) * 4, OHCI_RH_PORT_PPS);
    }
    mdelay(30);

    hc->hcd.type = USB_HCD_OHCI;
    hc->hcd.name = "OHCI";
    hc->hcd.address_before_desc = false;
    hc->hcd.priv = hc;
    hc->hcd.ops = &g_ohci_ops;
    hc->initialized = true;

    usb_register_hcd(&hc->hcd);
    klog_info("OHCI: USB 1.1 initialized (bus %u, %u ports)", hc->hcd.bus_id, hc->max_ports);

    for (uint8_t p = 1; p <= hc->max_ports; p++) {
        if (ohci_r32(hc->mmio + OHCI_RHPORTSTATUS + (uintptr_t)(p - 1) * 4) & OHCI_RH_PORT_CCS)
            ohci_probe_port(hc, p);
    }
    return true;
}

void ohci_init(void) {
    g_ohci_count = 0;
    for (pci_device_t *dev = pci_get_device_list(); dev != NULL; dev = dev->next) {
        if (dev->class_code == 0x0C && dev->subclass == 0x03 && dev->prog_if == 0x10) {
            if (g_ohci_count < MAX_OHCI_CONTROLLERS) {
                if (ohci_init_controller(dev, g_ohci_count))
                    g_ohci_count++;
            }
        }
    }
}
