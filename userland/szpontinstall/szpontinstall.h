#ifndef SZPONTINSTALL_H
#define SZPONTINSTALL_H

/* Public C ABI shared by the terminal and desktop clients. */
#ifdef __cplusplus
extern "C" {
#endif

#include "install_engine.h"
#include "install_preview.h"
#include "install_boot.h"

typedef struct {
    int64_t started, last_update;
    install_stage_t stage;
    bool shown;
} progress_view_t;

int64_t install_monotonic_ms(void);
const char *install_stage_name(install_stage_t stage);
bool install_progress_due(progress_view_t *view, install_stage_t stage, unsigned done, unsigned total);

/* Presentation only. The controller retains the original checked snapshot. */
typedef struct {
    const char *state, *action, *effects;
    char checks[144], transaction[112];
} install_gui_recovery_view_t;
install_gui_recovery_view_t install_gui_describe(const install_recovery_t *snapshot);
bool install_gui_filter(const void *native_event, unsigned long window, const char *path);

#ifdef __cplusplus
}
#endif
#endif
