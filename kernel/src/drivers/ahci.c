/*
 * SzpontOS - AHCI (Advanced Host Controller Interface) SATA Driver
 * Modern Bare Metal SATA Storage Subsystem
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <drivers/ahci.h>
#include <drivers/pci.h>
#include <drivers/ata.h>
#include <drivers/dma.h>
#include <drivers/ioapic.h>
#include <drivers/rtc.h>
#include <arch/x86_64/idt.h>
#include <sched/sched.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <mm/pmm.h>
#include <arch/x86_64/io.h>
#include <kernel/kprint.h>
#include <kernel/string.h>

#define AHCI_PCI_CLASS_STORAGE 0x01
#define AHCI_PCI_SUBCLASS_SATA 0x06
#define AHCI_PCI_PROGIF_AHCI 0x01

#define HBA_GHC_AE (1U << 31) /* AHCI Enable */
#define HBA_GHC_HR (1U << 0)  /* HBA Reset */

#define HBA_PORT_CMD_ST (1U << 0)  /* Start */
#define HBA_PORT_CMD_FRE (1U << 4) /* FIS Receive Enable */
#define HBA_PORT_CMD_FR (1U << 14) /* FIS Receive Running */
#define HBA_PORT_CMD_CR (1U << 15) /* Command List Running */

#define HBA_PORT_TFD_ERR (1U << 0)
#define HBA_PORT_TFD_DRQ (1U << 3)
#define HBA_PORT_TFD_BSY (1U << 7)

#define SATA_SIG_ATA 0x00000101   /* SATA drive */
#define SATA_SIG_ATAPI 0xEB140101 /* SATAPI optical drive */
#define SATA_SIG_SEMB 0xC33C0101  /* Enclosure management */
#define SATA_SIG_PM 0x96690101    /* Port multiplier */

#define FIS_TYPE_REG_H2D 0x27

#define ATA_CMD_READ_DMA_EXT 0x25
#define ATA_CMD_WRITE_DMA_EXT 0x35
#define ATA_CMD_FLUSH_EXT 0xEA
#define AHCI_MSI_VECTOR 0x50
#define AHCI_ERROR_MASK ((1U << 30) | (1U << 29) | (1U << 28) | (1U << 27))

/* AHCI Port Memory Structure */
typedef struct hba_port {
    volatile uint32_t clb;
    volatile uint32_t clbu;
    volatile uint32_t fb;
    volatile uint32_t fbu;
    volatile uint32_t is;
    volatile uint32_t ie;
    volatile uint32_t cmd;
    volatile uint32_t reserved0;
    volatile uint32_t tfd;
    volatile uint32_t sig;
    volatile uint32_t ssts;
    volatile uint32_t sctl;
    volatile uint32_t serr;
    volatile uint32_t sact;
    volatile uint32_t ci;
    volatile uint32_t sntf;
    volatile uint32_t fbs;
    volatile uint32_t reserved1[11];
    volatile uint32_t vendor[4];
} __attribute__((packed)) hba_port_t;

/* Generic Host Control Register Map */
typedef struct hba_mem {
    volatile uint32_t cap;
    volatile uint32_t ghc;
    volatile uint32_t is;
    volatile uint32_t pi;
    volatile uint32_t vs;
    volatile uint32_t ccc_ctl;
    volatile uint32_t ccc_pts;
    volatile uint32_t em_loc;
    volatile uint32_t em_ctl;
    volatile uint32_t cap2;
    volatile uint32_t bohc;
    volatile uint8_t reserved[0xA0 - 0x2C];
    volatile uint8_t vendor[0x100 - 0xA0];
    hba_port_t ports[32];
} __attribute__((packed)) hba_mem_t;

/* Command Header */
typedef struct hba_cmd_header {
    uint8_t cfl : 5; /* Command FIS length in DWORDS, 2-16 */
    uint8_t a : 1;   /* ATAPI */
    uint8_t w : 1;   /* Write, 1: H2D, 0: D2H */
    uint8_t p : 1;   /* Prefetchable */
    uint8_t r : 1;   /* Reset */
    uint8_t b : 1;   /* BIST */
    uint8_t c : 1;   /* Clear busy upon R_OK */
    uint8_t reserved0 : 1;
    uint8_t pmp : 4;         /* Port multiplier port */
    uint16_t prdtl;          /* Physical Region Descriptor Table length in entries */
    volatile uint32_t prdbc; /* PRD Byte Count transferred */
    uint32_t ctba;           /* Command Table Descriptor Base Address */
    uint32_t ctbau;          /* Command Table Descriptor Base Address Upper */
    uint32_t reserved1[4];
} __attribute__((packed)) hba_cmd_header_t;

/* PRDT Entry */
typedef struct hba_prdt_entry {
    uint32_t dba;  /* Data Base Address */
    uint32_t dbau; /* Data Base Address Upper */
    uint32_t reserved0;
    uint32_t dbc : 22; /* Byte count (0-indexed, up to 4MB) */
    uint32_t reserved1 : 9;
    uint32_t i : 1; /* Interrupt on completion */
} __attribute__((packed)) hba_prdt_entry_t;

/* Command FIS Structure */
typedef struct fis_reg_h2d {
    uint8_t fis_type;   /* FIS_TYPE_REG_H2D */
    uint8_t pmport : 4; /* Port multiplier */
    uint8_t reserved0 : 3;
    uint8_t c : 1;    /* 1: Command, 0: Control */
    uint8_t command;  /* ATA Command */
    uint8_t featurel; /* Feature Low */
    uint8_t lba0;     /* LBA Low */
    uint8_t lba1;     /* LBA Mid */
    uint8_t lba2;     /* LBA High */
    uint8_t device;   /* Device Register */
    uint8_t lba3;     /* LBA3 */
    uint8_t lba4;     /* LBA4 */
    uint8_t lba5;     /* LBA5 */
    uint8_t featureh; /* Feature High */
    uint8_t countl;   /* Count Low */
    uint8_t counth;   /* Count High */
    uint8_t icc;      /* Isochronous Command Completion */
    uint8_t control;  /* Control Register */
    uint8_t reserved1[4];
} __attribute__((packed)) fis_reg_h2d_t;

/* Command Table */
typedef struct hba_cmd_tbl {
    uint8_t cfis[64];
    uint8_t acmd[16];
    uint8_t reserved[48];
    hba_prdt_entry_t prdt_entries[1];
} __attribute__((packed)) hba_cmd_tbl_t;

typedef struct ahci_device {
    hba_port_t *port;
    int port_num;
    block_device_t block;
    wait_queue_t completion;
    uint32_t errors;
    bool offline;
    hba_cmd_header_t *cmd_headers;
    uintptr_t cmd_headers_phys;
    hba_cmd_tbl_t *cmd_tbl;
    uintptr_t cmd_tbl_phys;
    void *received_fis;
    uintptr_t received_fis_phys;
} ahci_device_t;

#define MAX_AHCI_DEVICES 8
static ahci_device_t g_sata_devices[MAX_AHCI_DEVICES];
static size_t g_sata_dev_count = 0;
static bool g_ahci_active = false;
static hba_mem_t *controller;
static bool use_msi;

static void *alloc_dma_zero(size_t bytes, uintptr_t *out_phys) {
    return dma_alloc_zero(bytes, out_phys, controller->cap & (1U << 31));
}

static bool port_stop_cmd(hba_port_t *port) {
    port->cmd &= ~HBA_PORT_CMD_ST;
    uint64_t start = rtc_get_monotonic_ns();
    while (port->cmd & HBA_PORT_CMD_CR) {
        if (rtc_get_monotonic_ns() - start > 500000000ULL) return false;
        udelay(10);
    }
    port->cmd &= ~HBA_PORT_CMD_FRE;
    while (port->cmd & HBA_PORT_CMD_FR) {
        if (rtc_get_monotonic_ns() - start > 1000000000ULL) return false;
        udelay(10);
    }
    return true;
}

static void ahci_interrupt(interrupt_frame_t *frame) {
    UNUSED(frame);
    uint32_t pending = controller->is;
    for (size_t i = 0; i < g_sata_dev_count; ++i) {
        ahci_device_t *dev = &g_sata_devices[i];
        if (!(pending & (1U << dev->port_num))) continue;
        uint32_t status = dev->port->is;
        if (status & AHCI_ERROR_MASK)
            __atomic_fetch_or(&dev->errors, status & AHCI_ERROR_MASK, __ATOMIC_RELEASE);
        dev->port->is = status;
        controller->is = 1U << dev->port_num;
        wait_queue_wake_all(&dev->completion);
    }
}

/* A failed non-NCQ command can leave PxCI set. Stop the engine before
 * releasing its DMA pages, then rearm the same slot for a later retry. */
static bool ahci_abort(ahci_device_t *dev, bool task_error) {
    hba_port_t *port = dev->port;
    uint32_t interrupts = port->ie;
    port->ie = 0;
    dev->offline = true;
    if (!port_stop_cmd(port)) return false;
    port->serr = UINT32_MAX;
    port->is = UINT32_MAX;
    controller->is = 1U << dev->port_num;
    if (task_error && !port->ci && !(port->tfd & (HBA_PORT_TFD_BSY | HBA_PORT_TFD_DRQ)) &&
        (port->ssts & 0xf) == 3) {
        port->cmd |= HBA_PORT_CMD_FRE;
        port->cmd |= HBA_PORT_CMD_ST;
        port->ie = interrupts;
        dev->offline = false;
    }
    return true;
}

static int ahci_command(ahci_device_t *dev, uint8_t command, uint64_t lba, uint32_t count, void *buf) {
    if (dev->offline) return -5;
    hba_port_t *port = dev->port;
    size_t bytes = command == ATA_CMD_IDENTIFY ? 512 : count * dev->block.sector_size;
    bool is_write = command == ATA_CMD_WRITE_DMA_EXT;
    __atomic_store_n(&dev->errors, 0, __ATOMIC_RELEASE);
    port->is = (uint32_t)-1; /* Clear interrupt status */

    /* Setup Command Header (Slot 0) */
    hba_cmd_header_t *cmd_hdr = &dev->cmd_headers[0];
    cmd_hdr->cfl = sizeof(fis_reg_h2d_t) / sizeof(uint32_t);
    cmd_hdr->w = is_write ? 1 : 0;
    cmd_hdr->prdtl = bytes ? 1 : 0;
    cmd_hdr->prdbc = 0;
    cmd_hdr->ctba = (uint32_t)(dev->cmd_tbl_phys & 0xFFFFFFFF);
    cmd_hdr->ctbau = (uint32_t)((dev->cmd_tbl_phys >> 32) & 0xFFFFFFFF);

    /* Allocate or map DMA buffer for the transfer */
    uintptr_t buf_phys = 0;
    void *dma_buf = NULL;
    if (bytes) {
        dma_buf = alloc_dma_zero(bytes, &buf_phys);
        if (!dma_buf) return -12;
        if (is_write) memcpy(dma_buf, buf, bytes);
        hba_prdt_entry_t *prdt = &dev->cmd_tbl->prdt_entries[0];
        prdt->dba = (uint32_t)buf_phys;
        prdt->dbau = (uint32_t)(buf_phys >> 32);
        prdt->dbc = bytes - 1;
        prdt->i = 1;
    }

    /* Setup Command FIS */
    fis_reg_h2d_t *cmdfis = (fis_reg_h2d_t *)dev->cmd_tbl->cfis;
    memset(cmdfis, 0, sizeof(fis_reg_h2d_t));
    cmdfis->fis_type = FIS_TYPE_REG_H2D;
    cmdfis->c = 1; /* Command */
    cmdfis->command = command;

    cmdfis->lba0 = (uint8_t)lba;
    cmdfis->lba1 = (uint8_t)(lba >> 8);
    cmdfis->lba2 = (uint8_t)(lba >> 16);
    cmdfis->device = count ? 1 << 6 : 0;

    cmdfis->lba3 = (uint8_t)(lba >> 24);
    cmdfis->lba4 = (uint8_t)(lba >> 32);
    cmdfis->lba5 = (uint8_t)(lba >> 40);

    cmdfis->countl = (uint8_t)(count & 0xFF);
    cmdfis->counth = (uint8_t)((count >> 8) & 0xFF);

    bool can_sleep = sched_is_started() && sched_get_current_thread();
    uint64_t start = rtc_get_monotonic_ns();
    int rc = 0;
    while (port->tfd & (HBA_PORT_TFD_BSY | HBA_PORT_TFD_DRQ)) {
        if (rtc_get_monotonic_ns() - start >= 1000000000ULL) {
            rc = -110;
            goto done;
        }
        if (can_sleep) thread_sleep(1);
        else udelay(10);
    }
    __atomic_thread_fence(__ATOMIC_RELEASE);
    port->ci = 1;
    while (port->ci & 1) {
        /* The previous completion's PxTFD.ERR remains until the next FIS. */
        uint32_t errors = (port->is & AHCI_ERROR_MASK) | __atomic_load_n(&dev->errors, __ATOMIC_ACQUIRE);
        if (errors || rtc_get_monotonic_ns() - start > 5000000000ULL) {
            klog_error("AHCI: Failed command 0x%x on port %d", command, dev->port_num);
            /* DMA memory must remain pinned if the command engine won't stop. */
            if (!ahci_abort(dev, errors == (1U << 30))) return -5;
            rc = -5;
            goto done;
        }
        if (!can_sleep) {
            udelay(5);
        } else if (use_msi) {
            wait_node_t waiter;
            wait_queue_prepare(&dev->completion, &waiter, NULL);
            if (port->ci & 1) wait_queue_commit_timeout(&dev->completion, &waiter, 10, true);
            else wait_queue_cancel(&dev->completion, &waiter);
        } else {
            thread_sleep(1);
        }
    }
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    if ((port->tfd & HBA_PORT_TFD_ERR) || (port->is & AHCI_ERROR_MASK) ||
        __atomic_load_n(&dev->errors, __ATOMIC_ACQUIRE) || cmd_hdr->prdbc != bytes) {
        rc = -5;
    } else if (bytes && !is_write) {
        memcpy(buf, dma_buf, bytes);
    }
done:
    if (buf_phys) pmm_free_pages(buf_phys, DIV_ROUND_UP(bytes, PAGE_SIZE));
    return rc;
}

static int ahci_block_read(block_device_t *bdev, uint64_t sector, uint32_t count, void *buf) {
    ahci_device_t *dev = (ahci_device_t *)bdev->driver_data;
    if (!dev)
        return -1;
    return ahci_command(dev, ATA_CMD_READ_DMA_EXT, sector, count, buf);
}

static int ahci_block_write(block_device_t *bdev, uint64_t sector, uint32_t count, const void *buf) {
    ahci_device_t *dev = (ahci_device_t *)bdev->driver_data;
    if (!dev)
        return -1;
    return ahci_command(dev, ATA_CMD_WRITE_DMA_EXT, sector, count, (void *)buf);
}

static int ahci_flush(block_device_t *bdev) {
    return ahci_command(bdev->driver_data, ATA_CMD_FLUSH_EXT, 0, 0, NULL);
}

static void ahci_init_port(hba_mem_t *abar, int port_num) {
    hba_port_t *port = &abar->ports[port_num];

    uint32_t ssts = port->ssts;
    uint8_t ipm = (ssts >> 8) & 0x0F;
    uint8_t det = ssts & 0x0F;

    if (det != 3 || ipm != 1) {
        return; /* No active SATA PHY connection */
    }

    uint32_t sig = port->sig;
    if (sig != SATA_SIG_ATA) {
        /* Not an ATA Hard Disk (e.g. ATAPI CDROM or SEMB) */
        return;
    }

    klog_info("AHCI: SATA hard disk found on Port %d (DET: 0x%x, SIG: 0x%08x)", port_num, det, sig);

    if (g_sata_dev_count >= MAX_AHCI_DEVICES || !port_stop_cmd(port)) return;
    port->ie = 0;

    ahci_device_t *dev = &g_sata_devices[g_sata_dev_count];
    memset(dev, 0, sizeof(ahci_device_t));
    dev->port = port;
    dev->port_num = port_num;
    wait_queue_init(&dev->completion);

    /* 1. Allocate Command List (1 KiB, 32 entries) */
    dev->cmd_headers = (hba_cmd_header_t *)alloc_dma_zero(sizeof(hba_cmd_header_t) * 32, &dev->cmd_headers_phys);
    if (!dev->cmd_headers) return;
    port->clb = (uint32_t)(dev->cmd_headers_phys & 0xFFFFFFFF);
    port->clbu = (uint32_t)((dev->cmd_headers_phys >> 32) & 0xFFFFFFFF);

    /* 2. Allocate Received FIS (256 bytes) */
    dev->received_fis = alloc_dma_zero(256, &dev->received_fis_phys);
    if (!dev->received_fis) goto fail;
    port->fb = (uint32_t)(dev->received_fis_phys & 0xFFFFFFFF);
    port->fbu = (uint32_t)((dev->received_fis_phys >> 32) & 0xFFFFFFFF);

    /* 3. Allocate Command Table for Slot 0 */
    dev->cmd_tbl = (hba_cmd_tbl_t *)alloc_dma_zero(sizeof(hba_cmd_tbl_t), &dev->cmd_tbl_phys);
    if (!dev->cmd_tbl) goto fail;
    port->serr = UINT32_MAX;
    port->cmd |= HBA_PORT_CMD_FRE;
    port->cmd |= HBA_PORT_CMD_ST;

    uint16_t id[256];
    if (ahci_command(dev, ATA_CMD_IDENTIFY, 0, 0, id) || !(id[83] & (1U << 10))) goto fail;
    block_device_t *disk = &dev->block;
    ata_decode_model(disk, id);
    memcpy(&disk->sector_count, &id[100], sizeof(disk->sector_count));
    if (disk->sector_count > (1ULL << 48)) goto fail;
    disk->sector_size = 512;
    if ((id[106] & 0xD000) == 0x5000) {
        uint32_t words = id[117] | ((uint32_t)id[118] << 16);
        if (words < 256 || words > PAGE_SIZE / 2) goto fail;
        disk->sector_size = 2 * words;
    }
    ksnprintf(disk->name, sizeof(disk->name), "sd%c", (int)('a' + g_sata_dev_count));
    disk->max_sectors = 128 * 1024 / disk->sector_size;
    disk->driver_data = dev;
    disk->read_blocks = ahci_block_read;
    disk->write_blocks = ahci_block_write;
    disk->flush = ahci_flush;
    if (block_device_register(disk)) goto fail;
    g_sata_dev_count++;
    return;

fail:
    klog_error("AHCI: Could not initialize port %d", port_num);
    if (!port_stop_cmd(port)) return;
    if (dev->cmd_tbl_phys) pmm_free_page(dev->cmd_tbl_phys);
    if (dev->received_fis_phys) pmm_free_page(dev->received_fis_phys);
    pmm_free_page(dev->cmd_headers_phys);
}

void ahci_init(void) {
    pci_device_t *pci_dev = pci_find_class(AHCI_PCI_CLASS_STORAGE, AHCI_PCI_SUBCLASS_SATA);
    if (!pci_dev) {
        klog_info("AHCI: No SATA AHCI controller found on PCI bus");
        return;
    }

    pci_enable_bus_mastering(pci_dev);

    controller = (hba_mem_t *)pci_map_bar_uc(pci_dev, 5, sizeof(hba_mem_t));
    if (!controller) {
        klog_warn("AHCI: Controller BAR5 (ABAR) is invalid");
        return;
    }

    hba_mem_t *abar = controller;

    /* Enable AHCI Mode in Generic Host Control */
    abar->ghc = (abar->ghc | HBA_GHC_AE) & ~2U;

    uint32_t pi = abar->pi;
    uint32_t vs = abar->vs;
    klog_info("AHCI: AHCI Controller v%x.%x initialized (Ports Implemented: 0x%08x)", (vs >> 16), vs & 0xFFFF, pi);

    /* Enumerate SATA Ports */
    for (int p = 0; p < 32; p++) {
        if (pi & (1 << p)) {
            ahci_init_port(abar, p);
        }
    }

    if (g_sata_dev_count > 0) {
        g_ahci_active = true;
        if (ioapic_is_active()) {
            isr_register_handler(AHCI_MSI_VECTOR, ahci_interrupt);
            use_msi = pci_enable_msi(pci_dev, AHCI_MSI_VECTOR);
        }
        if (use_msi) {
            for (size_t i = 0; i < g_sata_dev_count; ++i) {
                g_sata_devices[i].port->is = UINT32_MAX;
                g_sata_devices[i].port->ie = AHCI_ERROR_MASK | 1U;
            }
            abar->is = UINT32_MAX;
            abar->ghc |= 2U;
        }
    }
}

bool ahci_is_active(void) {
    return g_ahci_active;
}
