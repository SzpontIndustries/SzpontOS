#define _POSIX_C_SOURCE 200809L
#include "install_repair.h"
#include <SzpontInstall/install_gpt_disk.h>
#include "install_recovery.h"
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

const char *install_repair_read_gpt(int fd, layout_t p, uint8_t metadata[INSTALL_GPT_MAX]) {
    return install_read_gpt(fd, p, metadata);
}

static install_error_t reserve_esp(const install_repair_t *op, int fd) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    struct szpont_blk_esp_repair pin = {
        .generation = op->disk->generation, .write_generation = op->disk->write_generation,
        .partition = op->esp->partition, .start_lba = p.esp_start, .sector_count = p.root_start - p.esp_start
    };
    memcpy(pin.partuuid, op->esp->partuuid, sizeof(pin.partuuid));
    if (ioctl(fd, SZPONT_BLK_RESERVE_ESP_REPAIR, &pin)) {
        if (errno == EAGAIN) return INSTALL_CHANGED;
        r->detail = "Cannot reserve existing ESP; disk busy or unavailable";
        return INSTALL_RESERVATION;
    }
    return INSTALL_OK;
}

static install_error_t repair_reserved(const install_repair_t *op, int fd, const esp_image_t *image,
                                       const install_manifest_t *fresh) {
    install_result_t *r = op->result;
    layout_t p = r->plan;
    bool pending = r->recovery.state == RECOVERY_REINSTALL_ESP;
    bool staged = r->recovery.state == RECOVERY_ESP_THEN_RUNTIME;
    if (!pending && !staged && !fresh) {
        install_error_t admission = reserve_esp(op, fd);
        if (admission) return admission;
    }
    op->stage(op->context, STAGE_REVALIDATE);
    uint8_t current[INSTALL_GPT_MAX];
    r->detail = install_repair_read_gpt(fd, p, current);
    if (r->detail || memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector))
        return INSTALL_CHANGED;
    if (fresh && !install_manifest_current(fresh, r->recovery.profile)) return INSTALL_SOURCE;
    install_error_t error = op->revalidate(op->context);
    if (error) return error;
    if (!install_recovery_authorized(op)) return INSTALL_CHANGED;
    if (pending || staged || fresh) {
        if (!op->expected_recovery || (pending && r->recovery.manifest != FILES_MATCH) ||
            r->recovery.esp != CHECK_MISMATCH) return INSTALL_UNSAFE;
        if (ioctl(fd, fresh ? SZPONT_BLK_FRESH_ESP : SZPONT_BLK_REINSTALL_ESP, NULL)) return INSTALL_RESERVATION;
    }

    op->stage(op->context, STAGE_ESP);
    r->cause.esp = install_esp_write_image(fd, image);
    if (r->cause.esp == ESP_RESERVATION_FAILED) return INSTALL_RESERVATION;
    if (!pending) r->state = DISK_INCOMPLETE;
    if (r->cause.esp == ESP_SYNC) r->stage = STAGE_SYNC_ESP;
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    op->stage(op->context, STAGE_SYNC_ESP);
    r->cause.esp = install_esp_sync_image(fd, image);
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    /* Fresh transactions independently verify files and the journal's
     * original serial together in install_fresh_execute(). */
    if (fresh) return INSTALL_OK;
    op->stage(op->context, STAGE_VERIFY_ESP);
    /* Keep the writer open and exclusive through the independent readback. */
    r->cause.esp = install_esp_verify(op->reader, p, op->files, INSTALL_BOOT_FILES + 1, &r->esp_mismatch);
    return r->cause.esp == ESP_OK ? INSTALL_OK : INSTALL_ESP_ERROR;
}

install_error_t install_repair_fresh_esp(const install_repair_t *op, const install_manifest_t *manifest, uint32_t serial) {
    install_result_t *r = op->result;
    if (!manifest || (r->recovery.state != RECOVERY_FRESH_ESP && r->recovery.state != RECOVERY_FRESH_PREPARING) ||
        r->recovery.record != RECORD_FRESH || !op->expected_recovery ||
        (r->recovery.state == RECOVERY_FRESH_ESP && op->expected_recovery->allowed != RECOVER_ESP) ||
        (r->recovery.state == RECOVERY_FRESH_PREPARING && op->expected_recovery->allowed != RECOVER_RESUME))
        return INSTALL_UNSAFE;
    op->stage(op->context, STAGE_PREPARE_ESP);
    esp_image_t *image = NULL;
    r->cause.esp = install_esp_prepare_image(r->plan, serial, op->files, INSTALL_BOOT_FILES + 1, &image);
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    install_error_t error = repair_reserved(op, op->reservation, image, manifest);
    install_esp_release_image(image);
    return error;
}

static install_error_t reserve_runtime(install_repair_t *op, const install_manifest_t *m,
                                       install_target_t *target, install_operation_t operation) {
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    layout_t p = r->plan;
    struct szpont_blk_fresh pin = {.map = {
        .generation = c->generation, .write_generation = c->write_generation,
        .sector_size = p.sector, .sector_count = p.total,
        .esp = {.start_lba = p.esp_start, .end_lba = p.root_start},
        .root = {.start_lba = p.root_start, .end_lba = p.root_end}
    }};
    memcpy(pin.map.disk_guid, c->disk_guid, 16);
    memcpy(&pin.map.entries_crc, op->metadata + p.sector + 88, 4);
    strcpy(pin.map.esp.partuuid, c->esp_id);
    strcpy(pin.map.root.partuuid, c->root_id);
    memcpy(pin.root_uuid, c->root_uuid, 16);
    if (p.home_end) {
        pin.map.home.start_lba = p.root_end;
        pin.map.home.end_lba = p.home_end;
        strcpy(pin.map.home.partuuid, c->home_id);
        memcpy(pin.home_uuid, c->home_uuid, 16);
    }
    unsigned long command = operation == RECOVER_ESP ? SZPONT_BLK_RESERVE_RUNTIME_ESP : SZPONT_BLK_RESERVE_RUNTIME;
    if (ioctl(op->reservation, command, &pin))
        return errno == EAGAIN ? INSTALL_CHANGED : INSTALL_RESERVATION;
    op->stage(op->context, STAGE_REVALIDATE);
    uint8_t current[INSTALL_GPT_MAX];
    if (!op->expected_recovery || !install_recovery_authorized(op) ||
        install_repair_read_gpt(op->reservation, p, current) ||
        memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector)) return INSTALL_CHANGED;
    install_error_t error = install_recovery_check(op, m, NULL, target, NULL, operation);
    if (error) return error;
    if (!install_manifest_current(m, c->profile) || op->revalidate(op->context) || !install_recovery_authorized(op))
        return INSTALL_CHANGED;
    return INSTALL_OK;
}

install_error_t install_repair_runtime_esp(install_repair_t *op, const install_manifest_t *m, install_target_t *target) {
    install_error_t error = reserve_runtime(op, m, target, RECOVER_ESP);
    if (error) return error;
    return install_repair_execute(op, true);
}

install_error_t install_repair_runtime(install_repair_t *op, const install_manifest_t *m, install_target_t *target) {
    install_error_t error = reserve_runtime(op, m, target, RECOVER_RUNTIME);
    if (error) return error;
    install_result_t *r = op->result;
    install_recovery_t *c = &r->recovery;
    layout_t p = r->plan;
    uint8_t current[INSTALL_GPT_MAX];

    /* Keep the boot barrier through an independent read-only mount. Only
     * remove it when the complete installation verifies, then remount again. */
    install_config_t regional = c->runtime.regional;
    uint8_t source_digest[32];
    memcpy(source_digest, c->runtime.source_digest, sizeof(source_digest));
    op->expected_recovery = NULL;
    r->state = DISK_INCOMPLETE;
    for (unsigned finish = 0; finish < 2; ++finish) {
        if (!install_manifest_current(m, c->profile) || install_repair_read_gpt(op->reservation, p, current) ||
            memcmp(current, op->metadata, (p.usable_start + p.total - p.usable_end) * p.sector)) return INSTALL_CHANGED;
        op->stage(op->context, finish ? STAGE_COMMIT : STAGE_COPY);
        if (!install_runtime_publish(r, m, target, op->reservation, finish)) return INSTALL_DEPLOYMENT;
        op->stage(op->context, finish ? STAGE_VERIFY_COMMIT : STAGE_VERIFY);
        error = install_recovery_check(op, m, NULL, target, NULL, RECOVER_NONE);
        if (error) return error;
        if (memcmp(source_digest, c->runtime.source_digest, sizeof(source_digest)) ||
            memcmp(&regional, &c->runtime.regional, sizeof(regional)) || c->runtime.count ||
            c->runtime.interrupted_mount || c->runtime.pending != !finish || c->esp != CHECK_MATCH ||
            c->manifest != FILES_MATCH || c->state != (finish ? RECOVERY_VERIFIED : RECOVERY_RUNTIME))
            return INSTALL_VERIFICATION;
    }
    if (!op->checkpoint(op->context) || op->revalidate(op->context)) return INSTALL_CHANGED;
    return INSTALL_OK;
}

install_error_t install_repair_execute(const install_repair_t *op, bool write) {
    install_result_t *r = op->result;
    op->stage(op->context, STAGE_PREPARE_ESP);
    uint32_t serial;
    if (getentropy(&serial, sizeof(serial))) {
        r->detail = "Cannot generate FAT32 volume ID";
        return INSTALL_METADATA;
    }
    esp_image_t *image = NULL;
    r->cause.esp = install_esp_prepare_image(r->plan, serial, op->files, INSTALL_BOOT_FILES + 1, &image);
    if (r->cause.esp != ESP_OK) return INSTALL_ESP_ERROR;
    install_error_t error;
    if (!write) error = op->revalidate(op->context);
    else if (r->recovery.state == RECOVERY_REINSTALL_ESP || r->recovery.state == RECOVERY_ESP_THEN_RUNTIME)
        error = repair_reserved(op, op->reservation, image, NULL);
    else {
        op->stage(op->context, STAGE_RESERVE);
        int fd = open(r->checked_disk, O_RDWR | O_NOFOLLOW);
        if (fd < 0) error = INSTALL_OPEN;
        else {
            error = repair_reserved(op, fd, image, NULL);
            if (!error) op->stage(op->context, STAGE_CLOSE);
            if (close(fd) && !error) error = INSTALL_CLOSE;
        }
    }
    install_esp_release_image(image);
    return error;
}
