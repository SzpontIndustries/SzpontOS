/*
 * SzpontOS - Unified USB Core Subsystem & Hotplug Worker
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/usb.h>
#include <drivers/usb_hub.h>
#include <drivers/hid.h>
#include <drivers/xhci.h>
#include <drivers/ehci.h>
#include <drivers/keyboard.h>
#include <arch/x86_64/io.h>
#include <arch/x86_64/pit.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <mm/vmm.h>
#include <sched/process.h>
#include <sched/sched.h>
#include <sched/waitqueue.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

extern void ohci_init(void);
extern void uhci_init(void);
extern bool usb_hid_probe_interface(usb_device_t *dev, const usb_if_desc_t *if_desc,
                                    const uint8_t *cfg_buf, size_t cfg_len);
extern void usb_hid_detach_device(usb_device_t *dev);
extern void usb_hid_worker_sync(void);

static usb_hcd_t *g_hcds[USB_MAX_HCDS];
static size_t g_hcd_count = 0;

static usb_device_t *g_usb_devices[USB_MAX_DEVICES];
static spinlock_t g_usb_lock = SPINLOCK_INIT;
static wait_queue_t g_usb_worker_wq;
static volatile bool g_usb_worker_running = false;
static volatile bool g_usb_worker_wake_flag = false;

void usb_msleep(uint32_t ms) {
    if (g_usb_worker_running && sched_get_current_thread() != NULL) {
        thread_sleep(ms);
    } else {
        mdelay(ms);
    }
}

bool usb_worker_is_running(void) {
    return g_usb_worker_running;
}

void usb_wake_worker(void) {
    __atomic_store_n(&g_usb_worker_wake_flag, true, __ATOMIC_RELEASE);
    if (g_usb_worker_running)
        wait_queue_wake_all(&g_usb_worker_wq);
}

const char *usb_speed_name(uint8_t speed) {
    switch (speed) {
    case USB_SPEED_LOW: return "1.5M (Low)";
    case USB_SPEED_FULL: return "12M (Full)";
    case USB_SPEED_HIGH: return "480M (High)";
    case USB_SPEED_SUPER: return "5G (Super)";
    case USB_SPEED_SUPER_PLUS: return "10G (Super+)";
    default: return "Unknown";
    }
}

void usb_register_hcd(usb_hcd_t *hcd) {
    if (!hcd)
        return;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_usb_lock, &flags);
    if (g_hcd_count < USB_MAX_HCDS) {
        hcd->bus_id = (uint8_t)(g_hcd_count + 1);
        g_hcds[g_hcd_count++] = hcd;
    }
    spinlock_release_irqrestore(&g_usb_lock, flags);
}

int usb_control_transfer(usb_device_t *dev, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                         uint16_t wIndex, void *data, uint16_t wLength) {
    if (!dev || !dev->hcd || !dev->hcd->ops || !dev->hcd->ops->control_transfer)
        return -1;
    usb_setup_pkt_t setup;
    setup.bmRequestType = bmRequestType;
    setup.bRequest = bRequest;
    setup.wValue = wValue;
    setup.wIndex = wIndex;
    setup.wLength = wLength;
    return dev->hcd->ops->control_transfer(dev->hcd, dev, &setup, data, wLength);
}

int usb_get_descriptor(usb_device_t *dev, uint8_t type, uint8_t index, uint16_t wIndex, void *buf, uint16_t len) {
    uint8_t recip = (type == USB_DESC_HID || type == USB_DESC_REPORT) ? USB_RECIP_INTERFACE : USB_RECIP_DEVICE;
    return usb_control_transfer(dev, USB_DIR_IN | USB_REQ_TYPE_STANDARD | recip,
                                USB_REQ_GET_DESCRIPTOR, (uint16_t)(((uint16_t)type << 8) | index), wIndex, buf, len);
}

int usb_set_configuration(usb_device_t *dev, uint8_t cfg_val) {
    return usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_RECIP_DEVICE,
                                USB_REQ_SET_CONFIGURATION, cfg_val, 0, NULL, 0);
}

int usb_set_interface(usb_device_t *dev, uint8_t iface, uint8_t alt) {
    return usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_RECIP_INTERFACE,
                                USB_REQ_SET_INTERFACE, alt, iface, NULL, 0);
}

int usb_clear_halt(usb_device_t *dev, uint8_t ep_addr) {
    return usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_STANDARD | USB_RECIP_ENDPOINT,
                                USB_REQ_CLEAR_FEATURE, USB_FEATURE_ENDPOINT_HALT, ep_addr, NULL, 0);
}

static void usb_read_string_ascii(usb_device_t *dev, uint8_t str_idx, char *out, size_t out_cap) {
    if (!out || out_cap == 0)
        return;
    out[0] = '\0';
    if (!dev || str_idx == 0)
        return;

    uint8_t buf[128];
    memset(buf, 0, sizeof(buf));
    if (usb_get_descriptor(dev, USB_DESC_STRING, str_idx, 0x0409, buf, 4) != 0)
        return;
    uint8_t slen = buf[0];
    if (slen < 4 || buf[1] != USB_DESC_STRING)
        return;
    if (slen > sizeof(buf))
        slen = sizeof(buf);
    if (usb_get_descriptor(dev, USB_DESC_STRING, str_idx, 0x0409, buf, slen) != 0)
        return;

    size_t pos = 0;
    for (size_t i = 2; i + 1 < buf[0] && pos + 1 < out_cap; i += 2) {
        uint16_t ch = (uint16_t)buf[i] | ((uint16_t)buf[i + 1] << 8);
        out[pos++] = (ch >= 0x20 && ch < 0x7F) ? (char)ch : '?';
    }
    out[pos] = '\0';
}

usb_intr_pipe_t *usb_open_intr_pipe(usb_device_t *dev, uint8_t if_num, const usb_ep_desc_t *ep,
                                     const usb_ss_ep_comp_desc_t *ss_comp,
                                     void (*on_data)(usb_intr_pipe_t *, const uint8_t *, size_t),
                                     void (*on_disconnect)(usb_intr_pipe_t *), void *user_data) {
    if (!dev || !dev->hcd || !dev->hcd->ops || !dev->hcd->ops->config_intr_ep || !ep)
        return NULL;

    int slot = -1;
    for (int i = 0; i < USB_MAX_PIPES_PER_DEV; i++) {
        if (!dev->pipes[i]) {
            slot = i;
            break;
        }
    }
    if (slot < 0)
        return NULL;

    usb_intr_pipe_t *pipe = (usb_intr_pipe_t *)kzalloc(sizeof(usb_intr_pipe_t));
    if (!pipe)
        return NULL;

    /* Allocate <4 GiB DMA buffer so UHCI/OHCI/EHCI32 and xHCI all share cleanly */
    uintptr_t buf_phys = pmm_alloc_page_below(0x100000000ULL);
    if (!buf_phys) {
        kfree(pipe);
        return NULL;
    }

    uint16_t mps = ep->wMaxPacketSize & 0x7FFU;
    if (mps == 0)
        mps = 8;
    if (mps > PAGE_SIZE)
        mps = PAGE_SIZE;

    pipe->dev = dev;
    pipe->ep_addr = ep->bEndpointAddress;
    pipe->ep_num = ep->bEndpointAddress & 0x0F;
    pipe->if_num = if_num;
    pipe->max_packet = mps;
    pipe->max_burst = ss_comp ? ss_comp->bMaxBurst : 0;
    pipe->interval = ep->bInterval ? ep->bInterval : 10;
    pipe->toggle = 0;
    pipe->buf_phys = buf_phys;
    pipe->buf_virt = (uint8_t *)PHYS_TO_VIRT(buf_phys);
    memset(pipe->buf_virt, 0, PAGE_SIZE);
    pipe->buf_size = mps;
    pipe->on_data = on_data;
    pipe->on_disconnect = on_disconnect;
    pipe->user_data = user_data;
    pipe->active = true;

    dev->pipes[slot] = pipe;
    if (dev->hcd->ops->config_intr_ep(dev->hcd, pipe) != 0) {
        dev->pipes[slot] = NULL;
        pmm_free_page(pipe->buf_phys);
        kfree(pipe);
        return NULL;
    }

    return pipe;
}

void usb_close_intr_pipe(usb_intr_pipe_t *pipe) {
    if (!pipe)
        return;
    pipe->active = false;
    usb_device_t *dev = pipe->dev;
    if (dev && dev->hcd && dev->hcd->ops && dev->hcd->ops->close_intr_ep) {
        dev->hcd->ops->close_intr_ep(dev->hcd, pipe);
    }
    if (dev) {
        for (int i = 0; i < USB_MAX_PIPES_PER_DEV; i++) {
            if (dev->pipes[i] == pipe)
                dev->pipes[i] = NULL;
        }
    }
    if (pipe->buf_phys)
        pmm_free_page(pipe->buf_phys);
    kfree(pipe);
}

void usb_pipe_mark_halted(usb_intr_pipe_t *pipe) {
    if (pipe) {
        pipe->pending_halt_clear = true;
        usb_wake_worker();
    }
}

static void usb_register_device(usb_device_t *dev) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_usb_lock, &flags);
    for (size_t i = 0; i < USB_MAX_DEVICES; i++) {
        if (!g_usb_devices[i]) {
            g_usb_devices[i] = dev;
            break;
        }
    }
    spinlock_release_irqrestore(&g_usb_lock, flags);
}

static void usb_unregister_device(usb_device_t *dev) {
    uint64_t flags;
    spinlock_acquire_irqsave(&g_usb_lock, &flags);
    for (size_t i = 0; i < USB_MAX_DEVICES; i++) {
        if (g_usb_devices[i] == dev) {
            g_usb_devices[i] = NULL;
            break;
        }
    }
    spinlock_release_irqrestore(&g_usb_lock, flags);
}

usb_device_t *usb_attach_device(usb_hcd_t *hcd, usb_device_t *parent, uint8_t port_num, uint8_t speed) {
    if (!hcd || !hcd->ops)
        return NULL;

    usb_device_t *dev = (usb_device_t *)kzalloc(sizeof(usb_device_t));
    if (!dev)
        return NULL;

    dev->hcd = hcd;
    dev->parent = parent;
    dev->bus_id = hcd->bus_id;
    dev->parent_port = port_num;
    dev->depth = parent ? (uint8_t)(parent->depth + 1) : 0;

    if (!parent) {
        dev->root_port = port_num;
        dev->route_string = 0;
        dev->tt_addr = 0;
        dev->tt_port = 0;
        dev->tt_multi = false;
    } else {
        dev->root_port = parent->root_port;
        uint8_t clamped = (port_num > 15) ? 15 : port_num;
        if (dev->depth >= 1 && dev->depth <= 5) {
            dev->route_string = parent->route_string | ((uint32_t)clamped << ((dev->depth - 1) * 4));
        } else {
            dev->route_string = parent->route_string;
        }

        /* Nearest High-Speed TT hub for LS/FS devices downstream of HS hubs */
        if (speed == USB_SPEED_LOW || speed == USB_SPEED_FULL) {
            if (parent->speed == USB_SPEED_HIGH) {
                dev->tt_addr = parent->address;
                dev->tt_port = port_num;
                dev->tt_multi = ((usb_hub_t *)parent->hub_state) ? ((usb_hub_t *)parent->hub_state)->mtt : false;
            } else if (parent->tt_addr != 0) {
                dev->tt_addr = parent->tt_addr;
                dev->tt_port = parent->tt_port;
                dev->tt_multi = parent->tt_multi;
            }
        }
    }

    dev->speed = speed;
    if (speed == USB_SPEED_SUPER || speed == USB_SPEED_SUPER_PLUS)
        dev->ep0_max_packet = 512;
    else if (speed == USB_SPEED_HIGH)
        dev->ep0_max_packet = 64;
    else
        dev->ep0_max_packet = 8;

    /* Enumeration sequencing differs between xHCI (Address first) and USB 1/2 HCDs (Desc/Addr) */
    if (hcd->address_before_desc) {
        if (!hcd->ops->alloc_address || hcd->ops->alloc_address(hcd, dev) != 0) {
            kfree(dev);
            return NULL;
        }
        usb_msleep(4);
        if (usb_get_descriptor(dev, USB_DESC_DEVICE, 0, 0, &dev->dev_desc, 8) != 0) {
            usb_detach_device(dev);
            return NULL;
        }
        uint16_t actual_mps = (dev->speed >= USB_SPEED_SUPER) ? (uint16_t)(1U << dev->dev_desc.bMaxPacketSize0)
                                                              : dev->dev_desc.bMaxPacketSize0;
        if (actual_mps >= 8 && actual_mps != dev->ep0_max_packet) {
            dev->ep0_max_packet = actual_mps;
            if (hcd->ops->update_ep0_mps)
                hcd->ops->update_ep0_mps(hcd, dev, actual_mps);
        }
        if (usb_get_descriptor(dev, USB_DESC_DEVICE, 0, 0, &dev->dev_desc, sizeof(usb_dev_desc_t)) != 0) {
            usb_detach_device(dev);
            return NULL;
        }
    } else {
        if (speed == USB_SPEED_FULL)
            dev->ep0_max_packet = 64; /* Temporary guess for reading first 8 bytes */
        if (usb_get_descriptor(dev, USB_DESC_DEVICE, 0, 0, &dev->dev_desc, 8) != 0) {
            if (speed == USB_SPEED_FULL) {
                dev->ep0_max_packet = 8;
                if (usb_get_descriptor(dev, USB_DESC_DEVICE, 0, 0, &dev->dev_desc, 8) != 0) {
                    kfree(dev);
                    return NULL;
                }
            } else {
                kfree(dev);
                return NULL;
            }
        }
        if (dev->dev_desc.bMaxPacketSize0 >= 8)
            dev->ep0_max_packet = dev->dev_desc.bMaxPacketSize0;

        if (!hcd->ops->alloc_address || hcd->ops->alloc_address(hcd, dev) != 0) {
            kfree(dev);
            return NULL;
        }
        usb_msleep(5);
        if (usb_get_descriptor(dev, USB_DESC_DEVICE, 0, 0, &dev->dev_desc, sizeof(usb_dev_desc_t)) != 0) {
            usb_detach_device(dev);
            return NULL;
        }
    }

    usb_read_string_ascii(dev, dev->dev_desc.iManufacturer, dev->manufacturer, sizeof(dev->manufacturer));
    usb_read_string_ascii(dev, dev->dev_desc.iProduct, dev->product, sizeof(dev->product));

    usb_cfg_desc_t cfg_hdr;
    memset(&cfg_hdr, 0, sizeof(cfg_hdr));
    if (usb_get_descriptor(dev, USB_DESC_CONFIGURATION, 0, 0, &cfg_hdr, sizeof(cfg_hdr)) != 0 ||
        cfg_hdr.wTotalLength < sizeof(cfg_hdr)) {
        usb_detach_device(dev);
        return NULL;
    }

    size_t total_len = cfg_hdr.wTotalLength;
    if (total_len > 4096)
        total_len = 4096;

    uint8_t *cfg_buf = (uint8_t *)kmalloc(total_len);
    if (!cfg_buf) {
        usb_detach_device(dev);
        return NULL;
    }
    memset(cfg_buf, 0, total_len);

    if (usb_get_descriptor(dev, USB_DESC_CONFIGURATION, 0, 0, cfg_buf, (uint16_t)total_len) != 0) {
        kfree(cfg_buf);
        usb_detach_device(dev);
        return NULL;
    }

    dev->attached = true;
    usb_register_device(dev);

    klog_info("USB [%s bus %u]: Dev %u VID:PID=%04x:%04x %s class=0x%02x '%s%s%s'",
              hcd->name, hcd->bus_id, dev->address, dev->dev_desc.idVendor, dev->dev_desc.idProduct,
              usb_speed_name(dev->speed), dev->dev_desc.bDeviceClass,
              dev->manufacturer, (dev->manufacturer[0] && dev->product[0]) ? " " : "", dev->product);

    if (dev->dev_desc.bDeviceClass == USB_CLASS_HUB) {
        dev->is_hub = true;
        usb_hub_attach(dev, cfg_buf, total_len);
        kfree(cfg_buf);
        return dev;
    }

    uint8_t cfg_val = cfg_hdr.bConfigurationValue ? cfg_hdr.bConfigurationValue : 1;
    if (usb_set_configuration(dev, cfg_val) == 0) {
        dev->configured = true;
    } else {
        klog_warn("USB: SET_CONFIGURATION(%u) failed for %04x:%04x", cfg_val,
                  dev->dev_desc.idVendor, dev->dev_desc.idProduct);
    }

    /* Probe ALL interfaces so composite external keyboards bind keyboard + consumer/media + mouse */
    size_t bound_ifaces = 0;
    size_t pos = 0;
    while (pos + 2 <= total_len) {
        uint8_t dlen = cfg_buf[pos];
        uint8_t dtype = cfg_buf[pos + 1];
        if (dlen < 2 || pos + dlen > total_len)
            break;

        if (dtype == USB_DESC_INTERFACE && dlen >= sizeof(usb_if_desc_t)) {
            const usb_if_desc_t *if_desc = (const usb_if_desc_t *)(cfg_buf + pos);
            if (if_desc->bInterfaceClass == USB_CLASS_HID && if_desc->bAlternateSetting == 0) {
                if (usb_hid_probe_interface(dev, if_desc, cfg_buf + pos, total_len - pos)) {
                    bound_ifaces++;
                }
            }
        }
        pos += dlen;
    }

    kfree(cfg_buf);
    (void)bound_ifaces;
    return dev;
}

void usb_detach_device(usb_device_t *dev) {
    if (!dev)
        return;

    klog_info("USB [%s bus %u]: Detaching Dev %u (VID:PID=%04x:%04x)",
              dev->hcd ? dev->hcd->name : "?", dev->bus_id, dev->address,
              dev->dev_desc.idVendor, dev->dev_desc.idProduct);

    dev->attached = false;
    usb_unregister_device(dev);

    if (dev->is_hub) {
        usb_hub_detach(dev);
    }
    usb_hid_detach_device(dev);

    for (int i = 0; i < USB_MAX_PIPES_PER_DEV; i++) {
        if (dev->pipes[i]) {
            if (dev->pipes[i]->on_disconnect)
                dev->pipes[i]->on_disconnect(dev->pipes[i]);
            usb_close_intr_pipe(dev->pipes[i]);
        }
    }

    if (dev->hcd && dev->hcd->ops && dev->hcd->ops->free_dev) {
        dev->hcd->ops->free_dev(dev->hcd, dev);
    }
    kfree(dev);
}

static void usb_worker_entry(void) {
    klog_info("USB: Kernel Hotplug & Hub Worker thread started");
    while (1) {
        __atomic_store_n(&g_usb_worker_wake_flag, false, __ATOMIC_RELEASE);

        /* Check root hub ports on any controller needing hotplug / status evaluation */
        for (size_t i = 0; i < g_hcd_count; i++) {
            usb_hcd_t *hcd = g_hcds[i];
            if (!hcd || !hcd->ops)
                continue;
            if (hcd->ops->check_ports) {
                hcd->port_change_pending = false;
                hcd->ops->check_ports(hcd);
            }
        }

        /* Poll external USB hubs for downstream connect/disconnect */
        usb_hub_poll_all();

        /* Recover halted interrupt pipes cleanly in thread context */
        usb_device_t *snap[USB_MAX_DEVICES];
        uint64_t flags;
        spinlock_acquire_irqsave(&g_usb_lock, &flags);
        memcpy(snap, g_usb_devices, sizeof(snap));
        spinlock_release_irqrestore(&g_usb_lock, flags);

        for (size_t d = 0; d < USB_MAX_DEVICES; d++) {
            usb_device_t *dev = snap[d];
            if (!dev || !dev->attached || !dev->hcd || !dev->hcd->ops)
                continue;
            for (int p = 0; p < USB_MAX_PIPES_PER_DEV; p++) {
                usb_intr_pipe_t *pipe = dev->pipes[p];
                if (pipe && pipe->active && pipe->pending_halt_clear) {
                    pipe->pending_halt_clear = false;
                    usb_clear_halt(dev, pipe->ep_addr);
                    if (dev->hcd->ops->reset_intr_ep)
                        dev->hcd->ops->reset_intr_ep(dev->hcd, pipe);
                }
            }
        }

        /* Flush deferred USB HID LED SET_REPORT writes safely */
        usb_hid_worker_sync();

        wait_node_t wn;
        wait_queue_prepare(&g_usb_worker_wq, &wn, NULL);
        if (__atomic_load_n(&g_usb_worker_wake_flag, __ATOMIC_ACQUIRE)) {
            wait_queue_cancel(&g_usb_worker_wq, &wn);
            continue;
        }
        wait_queue_commit_timeout(&g_usb_worker_wq, &wn, 50, true);
    }
}

void usb_init(void) {
    wait_queue_init(&g_usb_worker_wq);
    memset(g_hcds, 0, sizeof(g_hcds));
    memset(g_usb_devices, 0, sizeof(g_usb_devices));
    g_hcd_count = 0;

    klog_info("USB: Initializing USB 3.0 (xHCI), 2.0 (EHCI), and 1.x (OHCI/UHCI) Host Controllers...");
    xhci_init();
    ehci_init();
    ohci_init();
    uhci_init();
    klog_info("USB: Initialized %zu host controller(s)", g_hcd_count);
}

void usb_start_worker(void) {
    if (g_usb_worker_running)
        return;
    process_t *kproc = process_get_by_pid(0);
    if (!kproc)
        kproc = sched_get_current_process();
    if (!kproc)
        kproc = process_create("usb-worker");
    if (!kproc)
        return;
    g_usb_worker_running = true;
    thread_create(kproc, usb_worker_entry, false);
}

void usb_poll(void) {
    for (size_t i = 0; i < g_hcd_count; i++) {
        usb_hcd_t *hcd = g_hcds[i];
        if (hcd && hcd->ops && hcd->ops->poll) {
            hcd->ops->poll(hcd);
        }
    }
}

size_t usb_get_device_list_info(char *buf, size_t max_len) {
    if (!buf || max_len == 0)
        return 0;

    size_t pos = 0;
    uint64_t flags;
    spinlock_acquire_irqsave(&g_usb_lock, &flags);
    for (size_t i = 0; i < g_hcd_count; i++) {
        usb_hcd_t *hcd = g_hcds[i];
        if (!hcd)
            continue;
        pos += ksnprintf(buf + pos, (pos < max_len) ? (max_len - pos) : 0,
                         "Bus %03u Device 001: ID 1d6b:%04x SzpontOS %s Root Hub\n",
                         hcd->bus_id,
                         (hcd->type == USB_HCD_XHCI) ? 0x0003 :
                         (hcd->type == USB_HCD_EHCI) ? 0x0002 : 0x0001,
                         hcd->name);

        for (size_t d = 0; d < USB_MAX_DEVICES; d++) {
            usb_device_t *dev = g_usb_devices[d];
            if (!dev || !dev->attached || dev->hcd != hcd)
                continue;
            const char *desc = dev->product[0] ? dev->product :
                               (dev->is_hub ? "USB Hub" : "USB Device");
            pos += ksnprintf(buf + pos, (pos < max_len) ? (max_len - pos) : 0,
                             "Bus %03u Device %03u: ID %04x:%04x %s (%s, Port %u%s)\n",
                             dev->bus_id, dev->address ? dev->address : (uint8_t)(d + 2),
                             dev->dev_desc.idVendor, dev->dev_desc.idProduct,
                             desc, usb_speed_name(dev->speed), dev->parent_port,
                             dev->parent ? ", Hub" : "");
        }
    }
    spinlock_release_irqrestore(&g_usb_lock, flags);

    if (pos == 0) {
        pos += ksnprintf(buf, max_len, "No active USB host controllers or devices found.\n");
    }
    return pos;
}
