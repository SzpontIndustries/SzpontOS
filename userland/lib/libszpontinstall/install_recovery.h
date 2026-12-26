#ifndef INSTALL_RECOVERY_H
#define INSTALL_RECOVERY_H
#include "install_reinstall.h"

void install_recovery_disk(install_recovery_t *, const device_t *, const char *path);
install_error_t install_recovery_blank(install_recovery_t *);
install_error_t install_recovery_probe(const install_repair_t *, bool *unformatted);
install_error_t install_recovery_check(const install_repair_t *, const install_manifest_t *,
                                       const reinstall_snapshot_t *, install_target_t *,
                                       deploy_progress_t, install_operation_t);
bool install_recovery_authorized(const install_repair_t *);
install_operation_t install_recovery_operation(install_recovery_state_t state);
#endif
