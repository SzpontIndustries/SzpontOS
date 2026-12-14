/*
 * SzpontOS - Unified USB Hub Driver (USB 1.1 / 2.0 / 3.0 SuperSpeed, TT/MTT)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_USB_HUB_H
#define SZPONTOS_DRIVERS_USB_HUB_H

#include <drivers/usb.h>

#define USB_HUB_MAX_PORTS 15

typedef struct __attribute__((packed)) {
    uint8_t bDescLength;
    uint8_t bDescriptorType;
    uint8_t bNbrPorts;
    uint16_t wHubCharacteristics;
    uint8_t bPwrOn2PwrGood;
    uint8_t bHubContrCurrent;
    uint8_t var_data[8];
} usb_hub_desc_t;

typedef struct __attribute__((packed)) {
    uint8_t bDescLength;
    uint8_t bDescriptorType;
    uint8_t bNbrPorts;
    uint16_t wHubCharacteristics;
    uint8_t bPwrOn2PwrGood;
    uint8_t bHubContrCurrent;
    uint8_t bHubHdrDecLat;
    uint16_t wHubDelay;
    uint16_t DeviceRemovable;
} usb_ss_hub_desc_t;

#define USB_PORT_FEAT_CONNECTION 0
#define USB_PORT_FEAT_ENABLE 1
#define USB_PORT_FEAT_SUSPEND 2
#define USB_PORT_FEAT_OVER_CURRENT 3
#define USB_PORT_FEAT_RESET 4
#define USB_PORT_FEAT_POWER 8
#define USB_PORT_FEAT_LOWSPEED 9
#define USB_PORT_FEAT_C_CONNECTION 16
#define USB_PORT_FEAT_C_ENABLE 17
#define USB_PORT_FEAT_C_SUSPEND 18
#define USB_PORT_FEAT_C_OVER_CURRENT 19
#define USB_PORT_FEAT_C_RESET 20
#define USB_PORT_FEAT_C_BH_PORT_RESET 29

#define USB_PORT_STAT_CONNECTION 0x0001
#define USB_PORT_STAT_ENABLE 0x0002
#define USB_PORT_STAT_SUSPEND 0x0004
#define USB_PORT_STAT_OVERCURRENT 0x0008
#define USB_PORT_STAT_RESET 0x0010
#define USB_PORT_STAT_POWER 0x0100
#define USB_PORT_STAT_LOW_SPEED 0x0200
#define USB_PORT_STAT_HIGH_SPEED 0x0400

#define USB_PORT_STAT_C_CONNECTION 0x0001
#define USB_PORT_STAT_C_ENABLE 0x0002
#define USB_PORT_STAT_C_SUSPEND 0x0004
#define USB_PORT_STAT_C_OVERCURRENT 0x0008
#define USB_PORT_STAT_C_RESET 0x0010

typedef struct usb_hub {
    usb_device_t *dev;
    uint8_t num_ports;
    bool is_ss;
    bool mtt;
    uint8_t ttt;
    uint16_t pwr_good_ms;
    usb_intr_pipe_t *status_pipe;
    usb_device_t *children[USB_HUB_MAX_PORTS];
    volatile bool status_dirty;
} usb_hub_t;

bool usb_hub_attach(usb_device_t *dev, const uint8_t *cfg_buf, size_t cfg_len);
void usb_hub_detach(usb_device_t *dev);
void usb_hub_poll_all(void);

#endif /* SZPONTOS_DRIVERS_USB_HUB_H */
