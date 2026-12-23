#ifndef INSTALL_INTERACTIVE_H
#define INSTALL_INTERACTIVE_H

#include "install_engine.h"

int install_interactive(void (*warning)(const char *path),
                        const char *(*diagnostic)(const install_result_t *, install_mode_t));

#endif
