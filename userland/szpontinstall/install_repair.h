#ifndef INSTALL_REPAIR_H
#define INSTALL_REPAIR_H

#include "install_engine.h"

const char *install_repair_read_gpt(int fd, layout_t plan, uint8_t metadata[INSTALL_GPT_MAX]);

typedef struct {
    install_result_t *result;
    const device_t *disk;
    const device_t *esp;
    const uint8_t *metadata;
    const esp_file_t *files;
    const install_recovery_t *expected_recovery;
    int reader;
    int reservation; /* Reinstall only; independent of the read-only verifier. */
    void *context;
    void (*stage)(void *, install_stage_t);
    install_error_t (*revalidate)(void *);
    bool (*checkpoint)(void *);
} install_repair_t;

install_error_t install_repair_execute(const install_repair_t *repair, bool write);
#endif
