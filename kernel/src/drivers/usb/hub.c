/*
 * SzpontOS - Unified USB Hub Driver (USB 1.1 / 2.0 / 3.0 SuperSpeed)
 * Follows Linux drivers/usb/core/hub.c & Vinix hub enumeration logic:
 *   - USB_DT_HUB (0x29) & USB_DT_SS_HUB (0x2A) + SET_HUB_DEPTH
 *   - Single-TT & Multi-TT activation (SET_INTERFACE alt 1)
 *   - Downstream port power-on good wait, reset, debounce & recursive hotplug
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/usb_hub.h>
#include <mm/heap.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>
#include <kernel/string.h>

#define USB_MAX_HUBS 16

static usb_hub_t *g_hubs[USB_MAX_HUBS];
static spinlock_t g_hubs_lock = SPINLOCK_INIT;

static int hub_get_port_status(usb_device_t *hub_dev, uint8_t port, uint16_t *out_status, uint16_t *out_change) {
    uint32_t st = 0;
    int r = usb_control_transfer(hub_dev, USB_DIR_IN | USB_REQ_TYPE_CLASS | USB_RECIP_OTHER,
                                 USB_REQ_GET_STATUS, 0, port, &st, 4);
    if (r == 0) {
        if (out_status)
            *out_status = (uint16_t)(st & 0xFFFFU);
        if (out_change)
            *out_change = (uint16_t)((st >> 16) & 0xFFFFU);
    }
    return r;
}

static int hub_set_port_feature(usb_device_t *hub_dev, uint8_t port, uint16_t feature) {
    return usb_control_transfer(hub_dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_OTHER,
                                USB_REQ_SET_FEATURE, feature, port, NULL, 0);
}

static int hub_clear_port_feature(usb_device_t *hub_dev, uint8_t port, uint16_t feature) {
    return usb_control_transfer(hub_dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_OTHER,
                                USB_REQ_CLEAR_FEATURE, feature, port, NULL, 0);
}

static void hub_status_intr_cb(usb_intr_pipe_t *pipe, const uint8_t *data, size_t len) {
    (void)data;
    (void)len;
    usb_hub_t *hub = (usb_hub_t *)pipe->user_data;
    if (hub) {
        hub->status_dirty = true;
        usb_wake_worker();
    }
}

static void hub_probe_port(usb_hub_t *hub, uint8_t port) {
    if (!hub || !hub->dev || !hub->dev->attached || port < 1 || port > hub->num_ports)
        return;

    uint16_t status = 0, change = 0;
    if (hub_get_port_status(hub->dev, port, &status, &change) != 0)
        return;

    if (change & USB_PORT_STAT_C_CONNECTION)
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_CONNECTION);
    if (change & USB_PORT_STAT_C_ENABLE)
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_ENABLE);
    if (change & USB_PORT_STAT_C_SUSPEND)
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_SUSPEND);
    if (change & USB_PORT_STAT_C_OVERCURRENT)
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_OVER_CURRENT);
    if (change & USB_PORT_STAT_C_RESET)
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_RESET);

    usb_device_t *existing = hub->children[port - 1];
    bool connected = (status & USB_PORT_STAT_CONNECTION) != 0;

    if (connected && !existing) {
        if (hub->dev->depth >= 5)
            return;
        usb_msleep(40);
        if (hub_set_port_feature(hub->dev, port, USB_PORT_FEAT_RESET) != 0)
            return;

        uint16_t ps = 0, pc = 0;
        for (int t = 0; t < 30; t++) {
            usb_msleep(10);
            if (hub_get_port_status(hub->dev, port, &ps, &pc) != 0)
                return;
            if ((pc & USB_PORT_STAT_C_RESET) || !(ps & USB_PORT_STAT_RESET))
                break;
        }
        hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_RESET);
        if (hub->is_ss)
            hub_clear_port_feature(hub->dev, port, USB_PORT_FEAT_C_BH_PORT_RESET);
        usb_msleep(15);

        if (hub_get_port_status(hub->dev, port, &ps, &pc) != 0)
            return;
        if (!(ps & USB_PORT_STAT_CONNECTION) || !(ps & USB_PORT_STAT_ENABLE))
            return;

        uint8_t child_speed = USB_SPEED_FULL;
        if (hub->is_ss) {
            child_speed = USB_SPEED_SUPER;
        } else if (ps & USB_PORT_STAT_LOW_SPEED) {
            child_speed = USB_SPEED_LOW;
        } else if (ps & USB_PORT_STAT_HIGH_SPEED) {
            child_speed = USB_SPEED_HIGH;
        }

        usb_device_t *child = usb_attach_device(hub->dev->hcd, hub->dev, port, child_speed);
        if (child) {
            hub->children[port - 1] = child;
        }
    } else if (!connected && existing) {
        hub->children[port - 1] = NULL;
        usb_detach_device(existing);
    } else if (connected && existing && (change & USB_PORT_STAT_C_CONNECTION)) {
        /* Rapid unplug + replug between polls */
        hub->children[port - 1] = NULL;
        usb_detach_device(existing);
        hub_probe_port(hub, port);
    }
}

bool usb_hub_attach(usb_device_t *dev, const uint8_t *cfg_buf, size_t cfg_len) {
    if (!dev || !dev->hcd || !cfg_buf || cfg_len < sizeof(usb_cfg_desc_t))
        return false;

    const usb_cfg_desc_t *cfg = (const usb_cfg_desc_t *)cfg_buf;
    if (usb_set_configuration(dev, cfg->bConfigurationValue ? cfg->bConfigurationValue : 1) != 0)
        return false;
    dev->configured = true;

    usb_hub_t *hub = (usb_hub_t *)kzalloc(sizeof(usb_hub_t));
    if (!hub)
        return false;

    hub->dev = dev;
    hub->is_ss = (dev->speed >= USB_SPEED_SUPER);

    /* Activate Multi-TT if hub advertises bDeviceProtocol == 2 */
    const usb_if_desc_t *hub_if = NULL;
    const usb_ep_desc_t *hub_ep = NULL;
    const usb_ss_ep_comp_desc_t *hub_ss_comp = NULL;
    bool has_alt1 = false;

    size_t pos = 0;
    const usb_if_desc_t *cur_if = NULL;
    while (pos + 2 <= cfg_len) {
        uint8_t dlen = cfg_buf[pos];
        uint8_t dtype = cfg_buf[pos + 1];
        if (dlen < 2 || pos + dlen > cfg_len)
            break;
        if (dtype == USB_DESC_INTERFACE && dlen >= sizeof(usb_if_desc_t)) {
            cur_if = (const usb_if_desc_t *)(cfg_buf + pos);
            if (cur_if->bInterfaceClass == USB_CLASS_HUB) {
                if (cur_if->bAlternateSetting == 0 && !hub_if)
                    hub_if = cur_if;
                if (cur_if->bAlternateSetting == 1 && cur_if->bInterfaceProtocol == 2)
                    has_alt1 = true;
            }
        } else if (dtype == USB_DESC_ENDPOINT && dlen >= sizeof(usb_ep_desc_t) && cur_if &&
                   cur_if->bInterfaceClass == USB_CLASS_HUB) {
            const usb_ep_desc_t *ep = (const usb_ep_desc_t *)(cfg_buf + pos);
            if ((ep->bmAttributes & 0x03) == 3 && (ep->bEndpointAddress & 0x80)) {
                if (!hub_ep || (has_alt1 && cur_if->bAlternateSetting == 1))
                    hub_ep = ep;
            }
        } else if (dtype == USB_DESC_SS_EP_COMP && dlen >= sizeof(usb_ss_ep_comp_desc_t) && hub_ep) {
            hub_ss_comp = (const usb_ss_ep_comp_desc_t *)(cfg_buf + pos);
        }
        pos += dlen;
    }

    if (dev->speed == USB_SPEED_HIGH && dev->dev_desc.bDeviceProtocol == 2 && has_alt1) {
        if (usb_set_interface(dev, 0, 1) == 0) {
            hub->mtt = true;
        }
    }

    if (hub->is_ss && dev->depth > 0) {
        usb_control_transfer(dev, USB_DIR_OUT | USB_REQ_TYPE_CLASS | USB_RECIP_DEVICE,
                             USB_HUB_REQ_SET_DEPTH, (uint16_t)(dev->depth - 1), 0, NULL, 0);
    }

    uint8_t raw_desc[32];
    memset(raw_desc, 0, sizeof(raw_desc));
    uint8_t desc_type = hub->is_ss ? USB_DESC_SS_HUB : USB_DESC_HUB;
    if (usb_control_transfer(dev, USB_DIR_IN | USB_REQ_TYPE_CLASS | USB_RECIP_DEVICE,
                             USB_REQ_GET_DESCRIPTOR, (uint16_t)(desc_type << 8), 0, raw_desc, 12) != 0) {
        kfree(hub);
        return false;
    }

    const usb_hub_desc_t *hd = (const usb_hub_desc_t *)raw_desc;
    hub->num_ports = hd->bNbrPorts;
    if (hub->num_ports == 0 || hub->num_ports > USB_HUB_MAX_PORTS)
        hub->num_ports = USB_HUB_MAX_PORTS;
    hub->ttt = (uint8_t)((hd->wHubCharacteristics >> 5) & 0x03);
    hub->pwr_good_ms = (uint16_t)(hd->bPwrOn2PwrGood * 2U);
    if (hub->pwr_good_ms < 50)
        hub->pwr_good_ms = 50;
    if (hub->pwr_good_ms > 400)
        hub->pwr_good_ms = 400;

    dev->hub_state = hub;

    if (dev->hcd->ops && dev->hcd->ops->update_hub) {
        if (dev->hcd->ops->update_hub(dev->hcd, dev, hub->num_ports, hub->mtt, hub->ttt) != 0) {
            klog_warn("USB Hub: update_hub failed for Dev %u", dev->address);
        }
    }

    if (hub_ep) {
        hub->status_pipe = usb_open_intr_pipe(dev, hub_if ? hub_if->bInterfaceNumber : 0,
                                              hub_ep, hub_ss_comp, hub_status_intr_cb, NULL, hub);
    }

    uint64_t flags;
    spinlock_acquire_irqsave(&g_hubs_lock, &flags);
    for (size_t i = 0; i < USB_MAX_HUBS; i++) {
        if (!g_hubs[i]) {
            g_hubs[i] = hub;
            break;
        }
    }
    spinlock_release_irqrestore(&g_hubs_lock, flags);

    klog_info("USB Hub: Dev %u (%s, %u ports, MTT=%d, pwr_good=%ums)",
              dev->address, hub->is_ss ? "SuperSpeed" : "USB2", hub->num_ports, hub->mtt, hub->pwr_good_ms);

    /* Power on all downstream ports cleanly */
    for (uint8_t p = 1; p <= hub->num_ports; p++) {
        hub_set_port_feature(dev, p, USB_PORT_FEAT_POWER);
    }
    usb_msleep(hub->pwr_good_ms + 30);

    for (uint8_t p = 1; p <= hub->num_ports; p++) {
        hub_probe_port(hub, p);
    }
    return true;
}

void usb_hub_detach(usb_device_t *dev) {
    if (!dev || !dev->hub_state)
        return;
    usb_hub_t *hub = (usb_hub_t *)dev->hub_state;
    dev->hub_state = NULL;

    uint64_t flags;
    spinlock_acquire_irqsave(&g_hubs_lock, &flags);
    for (size_t i = 0; i < USB_MAX_HUBS; i++) {
        if (g_hubs[i] == hub) {
            g_hubs[i] = NULL;
            break;
        }
    }
    spinlock_release_irqrestore(&g_hubs_lock, flags);

    if (hub->status_pipe) {
        usb_close_intr_pipe(hub->status_pipe);
        hub->status_pipe = NULL;
    }

    for (uint8_t p = 0; p < hub->num_ports && p < USB_HUB_MAX_PORTS; p++) {
        if (hub->children[p]) {
            usb_device_t *child = hub->children[p];
            hub->children[p] = NULL;
            usb_detach_device(child);
        }
    }
    kfree(hub);
}

void usb_hub_poll_all(void) {
    usb_hub_t *snap[USB_MAX_HUBS];
    uint64_t flags;
    spinlock_acquire_irqsave(&g_hubs_lock, &flags);
    memcpy(snap, g_hubs, sizeof(snap));
    spinlock_release_irqrestore(&g_hubs_lock, flags);

    for (size_t i = 0; i < USB_MAX_HUBS; i++) {
        usb_hub_t *hub = snap[i];
        if (!hub || !hub->dev || !hub->dev->attached)
            continue;
        hub->status_dirty = false;
        for (uint8_t p = 1; p <= hub->num_ports; p++) {
            uint16_t ps = 0, pc = 0;
            if (hub_get_port_status(hub->dev, p, &ps, &pc) != 0)
                continue;
            bool connected = (ps & USB_PORT_STAT_CONNECTION) != 0;
            bool has_child = (hub->children[p - 1] != NULL);
            if ((pc & (USB_PORT_STAT_C_CONNECTION | USB_PORT_STAT_C_ENABLE)) ||
                connected != has_child) {
                hub_probe_port(hub, p);
            }
        }
    }
}
