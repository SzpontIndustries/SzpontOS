/*
 * SzpontOS - Unified USB (1.x / 2.0 / 3.0) Core & Host Controller Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_USB_H
#define SZPONTOS_DRIVERS_USB_H

#include <kernel/types.h>
#include <stdbool.h>

/* USB Speed constants (aligned with xHCI Port Speed IDs) */
#define USB_SPEED_FULL 1
#define USB_SPEED_LOW 2
#define USB_SPEED_HIGH 3
#define USB_SPEED_SUPER 4
#define USB_SPEED_SUPER_PLUS 5

/* USB Request Directions & Types */
#define USB_DIR_OUT 0x00
#define USB_DIR_IN 0x80
#define USB_REQ_TYPE_STANDARD (0 << 5)
#define USB_REQ_TYPE_CLASS (1 << 5)
#define USB_REQ_TYPE_VENDOR (2 << 5)

/* USB Request Recipients */
#define USB_RECIP_DEVICE 0
#define USB_RECIP_INTERFACE 1
#define USB_RECIP_ENDPOINT 2
#define USB_RECIP_OTHER 3

/* USB Standard Request Codes */
#define USB_REQ_GET_STATUS 0x00
#define USB_REQ_CLEAR_FEATURE 0x01
#define USB_REQ_SET_FEATURE 0x03
#define USB_REQ_SET_ADDRESS 0x05
#define USB_REQ_GET_DESCRIPTOR 0x06
#define USB_REQ_SET_DESCRIPTOR 0x07
#define USB_REQ_GET_CONFIGURATION 0x08
#define USB_REQ_SET_CONFIGURATION 0x09
#define USB_REQ_GET_INTERFACE 0x0A
#define USB_REQ_SET_INTERFACE 0x0B
#define USB_REQ_SYNCH_FRAME 0x0C

#define USB_FEATURE_ENDPOINT_HALT 0x00

/* USB HID Class Request Codes */
#define USB_HID_REQ_GET_REPORT 0x01
#define USB_HID_REQ_GET_IDLE 0x02
#define USB_HID_REQ_GET_PROTOCOL 0x03
#define USB_HID_REQ_SET_REPORT 0x09
#define USB_HID_REQ_SET_IDLE 0x0A
#define USB_HID_REQ_SET_PROTOCOL 0x0B

/* USB Hub Class Request Codes */
#define USB_HUB_REQ_SET_DEPTH 0x0C

/* USB Descriptor Types */
#define USB_DESC_DEVICE 0x01
#define USB_DESC_CONFIGURATION 0x02
#define USB_DESC_STRING 0x03
#define USB_DESC_INTERFACE 0x04
#define USB_DESC_ENDPOINT 0x05
#define USB_DESC_HID 0x21
#define USB_DESC_REPORT 0x22
#define USB_DESC_HUB 0x29
#define USB_DESC_SS_HUB 0x2A
#define USB_DESC_SS_EP_COMP 0x30

/* USB Device Classes */
#define USB_CLASS_PER_INTERFACE 0x00
#define USB_CLASS_AUDIO 0x01
#define USB_CLASS_COMM 0x02
#define USB_CLASS_HID 0x03
#define USB_CLASS_PHYSICAL 0x05
#define USB_CLASS_IMAGE 0x06
#define USB_CLASS_PRINTER 0x07
#define USB_CLASS_MASS_STORAGE 0x08
#define USB_CLASS_HUB 0x09
#define USB_CLASS_DATA 0x0A
#define USB_CLASS_SMART_CARD 0x0B
#define USB_CLASS_VIDEO 0x0E
#define USB_CLASS_WIRELESS 0xE0
#define USB_CLASS_MISC 0xEF

/* USB HID Subclasses & Protocols */
#define USB_HID_SUBCLASS_NONE 0x00
#define USB_HID_SUBCLASS_BOOT 0x01
#define USB_HID_PROTO_NONE 0x00
#define USB_HID_PROTO_KEYBOARD 0x01
#define USB_HID_PROTO_MOUSE 0x02

/* USB Setup Packet Structure (8 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bmRequestType;
    uint8_t bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;
} usb_setup_pkt_t;

/* USB Device Descriptor (18 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bcdUSB;
    uint8_t bDeviceClass;
    uint8_t bDeviceSubClass;
    uint8_t bDeviceProtocol;
    uint8_t bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t iManufacturer;
    uint8_t iProduct;
    uint8_t iSerialNumber;
    uint8_t bNumConfigurations;
} usb_dev_desc_t;

/* USB Configuration Descriptor (9 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t wTotalLength;
    uint8_t bNumInterfaces;
    uint8_t bConfigurationValue;
    uint8_t iConfiguration;
    uint8_t bmAttributes;
    uint8_t bMaxPower;
} usb_cfg_desc_t;

/* USB Interface Descriptor (9 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bInterfaceNumber;
    uint8_t bAlternateSetting;
    uint8_t bNumEndpoints;
    uint8_t bInterfaceClass;
    uint8_t bInterfaceSubClass;
    uint8_t bInterfaceProtocol;
    uint8_t iInterface;
} usb_if_desc_t;

/* USB Endpoint Descriptor (7 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bEndpointAddress;
    uint8_t bmAttributes;
    uint16_t wMaxPacketSize;
    uint8_t bInterval;
} usb_ep_desc_t;

/* USB SuperSpeed Endpoint Companion Descriptor (6 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint8_t bMaxBurst;
    uint8_t bmAttributes;
    uint16_t wBytesPerInterval;
} usb_ss_ep_comp_desc_t;

/* USB HID Descriptor (9 bytes) */
typedef struct __attribute__((packed)) {
    uint8_t bLength;
    uint8_t bDescriptorType;
    uint16_t bcdHID;
    uint8_t bCountryCode;
    uint8_t bNumDescriptors;
    uint8_t bReportDescriptorType;
    uint16_t wDescriptorLength;
} usb_hid_desc_t;

#define USB_MAX_PIPES_PER_DEV 8
#define USB_MAX_DEVICES 64
#define USB_MAX_HCDS 12

typedef enum {
    USB_HCD_XHCI = 0,
    USB_HCD_EHCI = 1,
    USB_HCD_OHCI = 2,
    USB_HCD_UHCI = 3
} usb_hcd_type_t;

struct usb_hcd;
struct usb_device;

typedef struct usb_intr_pipe {
    struct usb_device *dev;
    uint8_t ep_addr;
    uint8_t ep_num;
    uint8_t if_num;
    uint16_t max_packet;
    uint8_t max_burst;
    uint8_t interval;
    uint8_t toggle;
    uintptr_t buf_phys;
    uint8_t *buf_virt;
    size_t buf_size;
    void (*on_data)(struct usb_intr_pipe *pipe, const uint8_t *data, size_t len);
    void (*on_disconnect)(struct usb_intr_pipe *pipe);
    void *user_data;
    void *hcd_ep_priv;
    volatile bool pending_halt_clear;
    volatile bool active;
} usb_intr_pipe_t;

typedef struct usb_device {
    struct usb_hcd *hcd;
    struct usb_device *parent;
    uint8_t bus_id;
    uint8_t root_port;
    uint8_t parent_port;
    uint32_t route_string;
    uint8_t depth;
    uint8_t tt_addr;
    uint8_t tt_port;
    bool tt_multi;
    uint8_t tt_think_time;
    uint8_t speed;
    uint8_t address;
    uint8_t ep0_toggle;
    uint16_t ep0_max_packet;
    usb_dev_desc_t dev_desc;
    char manufacturer[64];
    char product[64];
    bool is_hub;
    bool attached;
    bool configured;
    void *hub_state;
    void *hcd_priv;
    usb_intr_pipe_t *pipes[USB_MAX_PIPES_PER_DEV];
} usb_device_t;

typedef struct usb_hcd_ops {
    int (*control_transfer)(struct usb_hcd *hcd, usb_device_t *dev, const usb_setup_pkt_t *setup,
                            void *data, uint16_t len);
    int (*alloc_address)(struct usb_hcd *hcd, usb_device_t *dev);
    int (*update_ep0_mps)(struct usb_hcd *hcd, usb_device_t *dev, uint16_t new_mps);
    int (*update_hub)(struct usb_hcd *hcd, usb_device_t *dev, uint8_t num_ports, bool mtt, uint8_t ttt);
    int (*config_intr_ep)(struct usb_hcd *hcd, usb_intr_pipe_t *pipe);
    void (*close_intr_ep)(struct usb_hcd *hcd, usb_intr_pipe_t *pipe);
    int (*reset_intr_ep)(struct usb_hcd *hcd, usb_intr_pipe_t *pipe);
    void (*free_dev)(struct usb_hcd *hcd, usb_device_t *dev);
    void (*poll)(struct usb_hcd *hcd);
    void (*check_ports)(struct usb_hcd *hcd);
} usb_hcd_ops_t;

typedef struct usb_hcd {
    usb_hcd_type_t type;
    const char *name;
    uint8_t bus_id;
    bool address_before_desc;
    volatile bool port_change_pending;
    void *priv;
    const usb_hcd_ops_t *ops;
} usb_hcd_t;

void usb_init(void);
void usb_start_worker(void);
void usb_poll(void);
void usb_wake_worker(void);
bool usb_worker_is_running(void);
void usb_msleep(uint32_t ms);

void usb_register_hcd(usb_hcd_t *hcd);
usb_device_t *usb_attach_device(usb_hcd_t *hcd, usb_device_t *parent, uint8_t port_num, uint8_t speed);
void usb_detach_device(usb_device_t *dev);

int usb_control_transfer(usb_device_t *dev, uint8_t bmRequestType, uint8_t bRequest, uint16_t wValue,
                         uint16_t wIndex, void *data, uint16_t wLength);
int usb_get_descriptor(usb_device_t *dev, uint8_t type, uint8_t index, uint16_t wIndex, void *buf, uint16_t len);
int usb_set_configuration(usb_device_t *dev, uint8_t cfg_val);
int usb_set_interface(usb_device_t *dev, uint8_t iface, uint8_t alt);
int usb_clear_halt(usb_device_t *dev, uint8_t ep_addr);

usb_intr_pipe_t *usb_open_intr_pipe(usb_device_t *dev, uint8_t if_num, const usb_ep_desc_t *ep,
                                     const usb_ss_ep_comp_desc_t *ss_comp,
                                     void (*on_data)(usb_intr_pipe_t *, const uint8_t *, size_t),
                                     void (*on_disconnect)(usb_intr_pipe_t *), void *user_data);
void usb_close_intr_pipe(usb_intr_pipe_t *pipe);
void usb_pipe_mark_halted(usb_intr_pipe_t *pipe);

size_t usb_get_device_list_info(char *buf, size_t max_len);
const char *usb_speed_name(uint8_t speed);

#endif /* SZPONTOS_DRIVERS_USB_H */
