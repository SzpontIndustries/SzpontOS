#include <SzpontInstall/install_gpt_io.h>
#include "install_io.h"

static gpt_io_result_t verify_region(int fd, off_t at, const uint8_t *data, size_t len,
                                     gpt_io_result_t read_error, gpt_io_result_t mismatch) {
    int rc = install_verify(fd, at, data, len);
    if (rc < 0) return read_error;
    return rc ? mismatch : GPT_IO_OK;
}

static gpt_io_result_t write_and_verify(int fd, layout_t p, const uint8_t *data, size_t capacity, int disk) {
    if (install_gpt_validate(p, data, capacity) || p.total > INT64_MAX / p.sector)
        return GPT_IO_INVALID_PLAN;
    install_target_t target = install_check_target(fd, p, disk);
    if (!disk && target != TARGET_OK) return GPT_IO_INVALID_IMAGE;
    switch (target) {
    case TARGET_ACCESS: return GPT_IO_INVALID_ACCESS;
    case TARGET_TYPE: return GPT_IO_INVALID_DEVICE;
    case TARGET_RESERVATION: return GPT_IO_RESERVATION_FAILED;
    case TARGET_SIZE: return GPT_IO_GEOMETRY_MISMATCH;
    case TARGET_OK: break;
    }

    size_t sector = p.sector, primary = p.usable_start * sector;
    size_t table = primary - 2 * sector;
    if ((p.total - p.usable_end) * sector != table + sector ||
        (p.home_end ? p.home_end : p.root_end) > p.usable_end) return GPT_IO_INVALID_PLAN;
    off_t backup = p.usable_end * sector;
    const uint8_t *second = data + primary;
    if (install_write_all(fd, backup, second, table)) return GPT_IO_BACKUP_TABLE;
    if (install_write_all(fd, backup + table, second + table, sector)) return GPT_IO_BACKUP_HEADER;
    if (install_sync(fd)) return GPT_IO_BACKUP_SYNC;
    gpt_io_result_t rc = verify_region(fd, backup, second, table + sector,
                                       GPT_IO_BACKUP_READ, GPT_IO_BACKUP_MISMATCH);
    if (rc != GPT_IO_OK) return rc;

    if (install_write_all(fd, 2 * sector, data + 2 * sector, table)) return GPT_IO_PRIMARY_TABLE;
    if (install_write_all(fd, sector, data + sector, sector)) return GPT_IO_PRIMARY_HEADER;
    if (install_write_all(fd, 0, data, sector)) return GPT_IO_MBR;
    if (install_sync(fd)) return GPT_IO_PRIMARY_SYNC;

    rc = verify_region(fd, 0, data, primary, GPT_IO_PRIMARY_READ, GPT_IO_PRIMARY_MISMATCH);
    if (rc != GPT_IO_OK) return rc;
    return verify_region(fd, backup, second, table + sector,
                         GPT_IO_BACKUP_READ, GPT_IO_BACKUP_MISMATCH);
}

gpt_io_result_t install_gpt_write(int fd, layout_t p, const uint8_t *data, size_t capacity) {
    return write_and_verify(fd, p, data, capacity, 0);
}

gpt_io_result_t install_gpt_write_disk(int fd, layout_t p, const uint8_t *data, size_t capacity) {
    return write_and_verify(fd, p, data, capacity, 1);
}
