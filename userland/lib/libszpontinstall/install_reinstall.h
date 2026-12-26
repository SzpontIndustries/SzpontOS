#ifndef INSTALL_REINSTALL_H
#define INSTALL_REINSTALL_H
#include "install_repair.h"

typedef struct reinstall_snapshot {
    char version[8];
    install_binding_t original;
    uint8_t previous_uuid[16], root_uuid[16], home_uuid[16];
    install_binding_t destination;
    uint8_t manifest[32];
    char esp_id[37], root_id[37], home_id[37];
    install_config_t config;
    install_accounts_t accounts;
    uint8_t account_journal[32];
} reinstall_snapshot_t;

bool install_manifest_identity(const install_manifest_t *, uint8_t digest[32]);
install_record_t install_reinstall_probe(const install_repair_t *, uint8_t digest[32]);
bool install_verify_reinstall(const install_manifest_t *, const char *, const install_root_t *,
                              install_target_t *, deploy_progress_t, void *);
bool install_retry_home(install_result_t *, install_target_t *, reinstall_snapshot_t *, int reservation);
install_error_t install_reinstall_reserve(const install_repair_t *);
install_error_t install_reinstall_prepare(const install_repair_t *, install_target_t *, reinstall_snapshot_t *);
install_error_t install_reinstall_execute(const install_repair_t *, reinstall_snapshot_t *,
    const install_reinstall_target_t *, const install_manifest_t *, install_target_t *, deploy_progress_t);
#endif
