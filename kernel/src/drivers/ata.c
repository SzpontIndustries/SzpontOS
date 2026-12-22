#include <drivers/ata.h>
#include <arch/x86_64/io.h>
#include <mm/heap.h>
#include <kernel/string.h>
#include <kernel/kprint.h>
#include <kernel/spinlock.h>

static ata_drive_t g_ata_drives[4];
static spinlock_t g_ata_lock = SPINLOCK_INIT;

/* 400ns delay on ATA bus */
static void ata_delay(uint16_t io_base) {
    inb(io_base + ATA_REG_STATUS);
    inb(io_base + ATA_REG_STATUS);
    inb(io_base + ATA_REG_STATUS);
    inb(io_base + ATA_REG_STATUS);
}

static int ata_wait_ready(uint16_t io_base) {
    for (int timeout = 0; timeout < 100000; timeout++) {
        uint8_t status = inb(io_base + ATA_REG_STATUS);
        if (!(status & ATA_SR_BSY) && (status & ATA_SR_DRQ)) {
            return 0;
        }
        if (status & ATA_SR_ERR) {
            return -1;
        }
    }
    return -1;
}

static int ata_wait_not_busy(uint16_t io_base) {
    for (int timeout = 0; timeout < 100000; timeout++) {
        uint8_t status = inb(io_base + ATA_REG_STATUS);
        if (!(status & ATA_SR_BSY)) {
            return 0;
        }
    }
    return -1;
}

static int ata_block_dev_read(block_device_t *dev, uint64_t lba, uint32_t count, void *buf) {
    ata_drive_t *drive = (ata_drive_t *)dev->driver_data;
    if (!drive || !buf)
        return -1;
    return ata_read_sectors(drive, (uint32_t)lba, (uint8_t)count, buf);
}

static int ata_block_dev_write(block_device_t *dev, uint64_t lba, uint32_t count, const void *buf) {
    ata_drive_t *drive = (ata_drive_t *)dev->driver_data;
    if (!drive || !buf)
        return -1;
    return ata_write_sectors(drive, (uint32_t)lba, (uint8_t)count, buf);
}

static int ata_flush(block_device_t *dev) {
    ata_drive_t *drive = dev->driver_data;
    uint16_t io = drive->io_base;
    spinlock_acquire(&g_ata_lock);
    outb(io + ATA_REG_DRIVE_SEL, drive->is_slave ? 0xF0 : 0xE0);
    ata_delay(io);
    int rc = 0;
    for (uint32_t i = 0; i < 500000; ++i) {
        uint8_t status = inb(io + ATA_REG_STATUS);
        if (status & (ATA_SR_ERR | ATA_SR_DF)) { rc = -5; break; }
        if (!(status & ATA_SR_BSY)) break;
        if (i == 499999) rc = -110;
        udelay(10);
    }
    if (!rc) {
        outb(io + ATA_REG_COMMAND, 0xE7);
        ata_delay(io);
        for (uint32_t i = 0; i < 500000; ++i) {
            uint8_t status = inb(io + ATA_REG_STATUS);
            if (status & (ATA_SR_ERR | ATA_SR_DF)) { rc = -5; break; }
            if (!(status & ATA_SR_BSY)) break;
            if (i == 499999) rc = -110;
            udelay(10);
        }
    }
    if (rc) {
        klog_error("ATA: FLUSH failed on %s (status=0x%x, rc=%d)", dev->model,
                   inb(io + ATA_REG_STATUS), rc);
    }
    spinlock_release(&g_ata_lock);
    return rc ? -5 : 0;
}

void ata_decode_model(block_device_t *disk, const uint16_t *id) {
    /* IDENTIFY words 27..46 store the first character in the high byte. */
    size_t len = 0;
    for (size_t i = 0; i < 40; i++) {
        uint8_t c = id[27 + i / 2] >> (i % 2 ? 0 : 8);
        if (!c) break;
        disk->model[i] = c >= 32 && c <= 126 ? c : '?';
        if (c != ' ') len = i + 1;
    }
    disk->model[len] = '\0';
}

static int ata_identify(ata_drive_t *drive) {
    uint16_t io = drive->io_base;
    uint8_t drive_select = drive->is_slave ? 0xB0 : 0xA0;

    outb(io + ATA_REG_DRIVE_SEL, drive_select);
    ata_delay(io);

    outb(io + ATA_REG_SECCOUNT, 0);
    outb(io + ATA_REG_LBA_LO, 0);
    outb(io + ATA_REG_LBA_MID, 0);
    outb(io + ATA_REG_LBA_HI, 0);

    outb(io + ATA_REG_COMMAND, ATA_CMD_IDENTIFY);
    ata_delay(io);

    uint8_t status = inb(io + ATA_REG_STATUS);
    if (status == 0) {
        return -1; /* Drive does not exist */
    }

    if (ata_wait_not_busy(io) != 0) {
        return -1;
    }

    uint8_t lba_mid = inb(io + ATA_REG_LBA_MID);
    uint8_t lba_hi = inb(io + ATA_REG_LBA_HI);
    if (lba_mid == 0x14 && lba_hi == 0xEB) {
        /* ATAPI Device (e.g. CD-ROM) */
        return -1;
    }

    if (ata_wait_ready(io) != 0) {
        return -1;
    }

    uint16_t info[256];
    for (int i = 0; i < 256; i++) {
        info[i] = inw(io + ATA_REG_DATA);
    }

    ata_decode_model(&drive->block_dev, info);

    /* Total 28-bit LBA sectors (words 60-61) */
    drive->sectors = ((uint32_t)info[61] << 16) | info[60];
    if (!drive->sectors || drive->sectors > (1ULL << 28) ||
        ((info[106] & 0xD000) == 0x5000 && (info[117] != 256 || info[118] != 0))) {
        return -1;
    }

    drive->present = true;
    return 0;
}

int ata_read_sectors(ata_drive_t *drive, uint32_t lba, uint8_t count, void *buf) {
    if (!drive || !drive->present || !buf || count == 0)
        return -1;

    spinlock_acquire(&g_ata_lock);
    uint16_t io = drive->io_base;

    if (ata_wait_not_busy(io) != 0) {
        spinlock_release(&g_ata_lock);
        return -1;
    }

    uint8_t drive_select = 0xE0 | (drive->is_slave ? 0x10 : 0x00) | ((lba >> 24) & 0x0F);
    outb(io + ATA_REG_DRIVE_SEL, drive_select);
    ata_delay(io);

    outb(io + ATA_REG_FEATURES, 0x00);
    outb(io + ATA_REG_SECCOUNT, count);
    outb(io + ATA_REG_LBA_LO, (uint8_t)(lba & 0xFF));
    outb(io + ATA_REG_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(io + ATA_REG_LBA_HI, (uint8_t)((lba >> 16) & 0xFF));

    outb(io + ATA_REG_COMMAND, ATA_CMD_READ_SECTORS);

    uint16_t *ptr = (uint16_t *)buf;
    for (int s = 0; s < count; s++) {
        if (ata_wait_ready(io) != 0) {
            spinlock_release(&g_ata_lock);
            return -1;
        }

        for (int i = 0; i < 256; i++) {
            *ptr++ = inw(io + ATA_REG_DATA);
        }
    }

    spinlock_release(&g_ata_lock);
    return 0;
}

int ata_write_sectors(ata_drive_t *drive, uint32_t lba, uint8_t count, const void *buf) {
    if (!drive || !drive->present || !buf || count == 0)
        return -1;

    spinlock_acquire(&g_ata_lock);
    uint16_t io = drive->io_base;

    if (ata_wait_not_busy(io) != 0) {
        spinlock_release(&g_ata_lock);
        return -1;
    }

    uint8_t drive_select = 0xE0 | (drive->is_slave ? 0x10 : 0x00) | ((lba >> 24) & 0x0F);
    outb(io + ATA_REG_DRIVE_SEL, drive_select);
    ata_delay(io);

    outb(io + ATA_REG_FEATURES, 0x00);
    outb(io + ATA_REG_SECCOUNT, count);
    outb(io + ATA_REG_LBA_LO, (uint8_t)(lba & 0xFF));
    outb(io + ATA_REG_LBA_MID, (uint8_t)((lba >> 8) & 0xFF));
    outb(io + ATA_REG_LBA_HI, (uint8_t)((lba >> 16) & 0xFF));

    outb(io + ATA_REG_COMMAND, ATA_CMD_WRITE_SECTORS);

    const uint16_t *ptr = (const uint16_t *)buf;
    for (int s = 0; s < count; s++) {
        if (ata_wait_ready(io) != 0) {
            spinlock_release(&g_ata_lock);
            return -1;
        }

        for (int i = 0; i < 256; i++) {
            outw(io + ATA_REG_DATA, *ptr++);
        }
    }

    ata_delay(io);
    int rc = ata_wait_not_busy(io);
    if (inb(io + ATA_REG_STATUS) & (ATA_SR_ERR | ATA_SR_DF)) rc = -5;
    spinlock_release(&g_ata_lock);
    return rc ? -5 : 0;
}

void ata_init(void) {
    spinlock_init(&g_ata_lock);

    struct {
        uint16_t io_base;
        uint16_t ctrl_base;
        bool is_slave;
        const char *name;
    } configs[4] = {
        {ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, false, "hda"},
        {ATA_PRIMARY_IO, ATA_PRIMARY_CTRL, true, "hdb"},
        {ATA_SECONDARY_IO, ATA_SECONDARY_CTRL, false, "hdc"},
        {ATA_SECONDARY_IO, ATA_SECONDARY_CTRL, true, "hdd"},
    };

    for (int i = 0; i < 4; i++) {
        g_ata_drives[i].present = false;
        g_ata_drives[i].io_base = configs[i].io_base;
        g_ata_drives[i].ctrl_base = configs[i].ctrl_base;
        g_ata_drives[i].is_slave = configs[i].is_slave;

        if (ata_identify(&g_ata_drives[i]) == 0) {
            klog_info("ATA: Found drive '/dev/%s' (Model: %s, Sectors: %lu, Size: %lu MiB)", configs[i].name,
                      g_ata_drives[i].block_dev.model, g_ata_drives[i].sectors, (g_ata_drives[i].sectors * 512) / (1024 * 1024));

            strncpy(g_ata_drives[i].block_dev.name, configs[i].name, BLOCK_DEV_NAME_LEN - 1);
            g_ata_drives[i].block_dev.sector_size = 512;
            g_ata_drives[i].block_dev.max_sectors = 255;
            g_ata_drives[i].block_dev.flush = ata_flush;
            g_ata_drives[i].block_dev.sector_count = g_ata_drives[i].sectors;
            g_ata_drives[i].block_dev.driver_data = &g_ata_drives[i];
            g_ata_drives[i].block_dev.read_blocks = ata_block_dev_read;
            g_ata_drives[i].block_dev.write_blocks = ata_block_dev_write;

            if (block_device_register(&g_ata_drives[i].block_dev) != 0)
                klog_error("ATA: Failed to register %s", configs[i].name);
        }
    }
}
