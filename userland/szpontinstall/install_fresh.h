#ifndef INSTALL_FRESH_H
#define INSTALL_FRESH_H
#include "install_recovery.h"
#include <linux/szpont_block.h>

typedef union {
    struct {
        struct szpont_fresh_header header;
        install_binding_t binding;
        uint32_t esp_serial;
        uint8_t manifest[32];
        char model[41];
        install_config_t config;
        install_account_t administrator;
    } data;
    uint8_t bytes[SZPONT_REINSTALL_JOURNAL_BYTES];
} fresh_record_t;

bool install_fresh_begin(fresh_record_t *, const struct szpont_blk_fresh *, const char *, uint32_t,
                         const install_root_t *, const install_manifest_t *);
bool install_fresh_publish(int, fresh_record_t *, unsigned phase);
install_error_t install_fresh_load(const install_repair_t *, fresh_record_t *, install_manifest_t **, install_boot_t **);
install_error_t install_fresh_execute(const install_repair_t *, fresh_record_t *, const install_manifest_t *,
                                      install_target_t *, deploy_progress_t, bool recovering);
identity_status_t install_fresh_marker(const char *, const install_root_t *, install_target_t *, const install_manifest_t *);
int install_fresh_passes(const install_manifest_t *, const char *, const install_root_t *, install_target_t *,
                         deploy_progress_t, void *, enum deploy_phase first, enum deploy_phase last);
#endif
