#ifndef INSTALL_REINSTALL_H
#define INSTALL_REINSTALL_H
#include "install_repair.h"

typedef struct reinstall_snapshot {
    char version[8];
    install_binding_t original;
    install_config_t config;
    install_accounts_t accounts;
    uint8_t home_uuid[16], root_uuid[16];
} reinstall_snapshot_t;

bool install_retry_home(install_result_t *, install_target_t *, reinstall_snapshot_t *);
install_error_t install_reinstall_prepare(const install_repair_t *, install_target_t *, reinstall_snapshot_t *);
install_error_t install_reinstall_execute(const install_repair_t *, reinstall_snapshot_t *,
    const install_reinstall_target_t *, const install_manifest_t *, install_target_t *, deploy_progress_t);
#endif
