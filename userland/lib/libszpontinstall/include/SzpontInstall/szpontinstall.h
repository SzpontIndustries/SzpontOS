#ifndef SZPONTINSTALL_H
#define SZPONTINSTALL_H

/* Public C ABI shared by the terminal and desktop clients. */
#ifdef __cplusplus
extern "C" {
#endif

#include <SzpontInstall/install_engine.h>
#include <SzpontInstall/install_preview.h>
#include <SzpontInstall/install_boot.h>

typedef struct {
    int64_t started, last_update;
    install_stage_t stage;
    bool shown;
} progress_view_t;

int64_t install_monotonic_ms(void);
const char *install_stage_name(install_stage_t stage);
bool install_progress_due(progress_view_t *view, install_stage_t stage, unsigned done, unsigned total);

#ifdef __cplusplus
}
#endif
#endif
