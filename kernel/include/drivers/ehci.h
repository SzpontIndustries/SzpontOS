/*
 * SzpontOS - EHCI (Enhanced Host Controller Interface - USB 2.0) Driver
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef SZPONTOS_DRIVERS_EHCI_H
#define SZPONTOS_DRIVERS_EHCI_H

#include <drivers/ehci_hw.h>
#include <drivers/pci.h>
#include <drivers/usb.h>
#include <kernel/spinlock.h>

#define EHCI_MAX_ROOT_PORTS 15
#define EHCI_FRAMELIST_COUNT 1024

typedef struct ehci_intr_priv {
    ehci_qh_t *qh;
    uint32_t qh_phys;
    ehci_qtd_t *qtd;
    uint32_t qtd_phys;
    uintptr_t dma_page_phys;
    usb_intr_pipe_t *pipe;
    struct ehci_intr_priv *next;
} ehci_intr_priv_t;

typedef struct ehci_controller {
    pci_device_t *pci_dev;
    uintptr_t cap_base;
    uintptr_t op_base;
    uint8_t cap_length;
    uint16_t version;
    uint8_t max_ports;
    bool has_64bit;
    bool has_ppc;
    bool initialized;
    uint8_t next_address;

    /* 32-bit (<4 GiB) DMA Control & Schedule Structures */
    uint32_t *periodic_frame_list;
    uintptr_t periodic_frame_list_phys;

    ehci_qh_t *periodic_anchor_qh;
    uint32_t periodic_anchor_phys;
    ehci_intr_priv_t *periodic_list;

    ehci_qh_t *async_head_qh;
    uintptr_t async_head_qh_phys;

    ehci_qh_t *ctrl_qh;
    uintptr_t ctrl_qh_phys;
    ehci_qtd_t *ctrl_qtd_pool;
    uintptr_t ctrl_qtd_pool_phys;
    uint8_t *ctrl_data_buf;
    uintptr_t ctrl_data_buf_phys;

    usb_device_t *root_children[EHCI_MAX_ROOT_PORTS];
    usb_hcd_t hcd;
    spinlock_t lock;
} ehci_controller_t;

void ehci_init(void);
void ehci_poll(void);
bool ehci_is_active(void);
size_t ehci_get_device_list_info(char *buf, size_t max_len);

#endif /* SZPONTOS_DRIVERS_EHCI_H */
