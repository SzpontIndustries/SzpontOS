#ifndef INSTALL_INTERACTIVE_H
#define INSTALL_INTERACTIVE_H

#include "install_engine.h"

typedef struct {
    int64_t started, last_update;
    install_stage_t stage;
    bool shown;
} progress_view_t;

const char *install_stage_name(install_stage_t stage);
bool install_progress_due(progress_view_t *view, install_stage_t stage, unsigned done, unsigned total);

int install_interactive(const install_profile_t *preset, void (*warning)(const char *path),
                        const char *(*diagnostic)(const install_result_t *, install_mode_t));

#endif
