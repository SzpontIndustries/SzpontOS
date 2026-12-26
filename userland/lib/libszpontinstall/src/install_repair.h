#ifndef INSTALL_REPAIR_H
#define INSTALL_REPAIR_H

#include <SzpontInstall/install_engine.h>

const char *install_repair_read_gpt(int fd, layout_t plan, uint8_t metadata[INSTALL_GPT_MAX]);

typedef struct {
    install_result_t *result;
    const device_t *disk;
    const device_t *esp;
    const uint8_t *metadata;
    const esp_file_t *files;
    const install_recovery_t *expected_recovery;
    int reader;
    int reservation; /* Independent of the read-only verifier. */
    void *context;
    void (*stage)(void *, install_stage_t);
    install_error_t (*revalidate)(void *);
    bool (*checkpoint)(void *);
} install_repair_t;

install_error_t install_repair_execute(const install_repair_t *repair, bool write);
install_error_t install_repair_fresh_esp(const install_repair_t *, const install_manifest_t *, uint32_t serial);
install_error_t install_repair_runtime(install_repair_t *, const install_manifest_t *, install_target_t *);
install_error_t install_repair_runtime_esp(install_repair_t *, const install_manifest_t *, install_target_t *);
bool install_runtime_legacy(const install_manifest_t *, const install_runtime_plan_t *, const esp_file_t *);
bool install_runtime_publish(install_result_t *, const install_manifest_t *, install_target_t *, int, bool);
#endif
