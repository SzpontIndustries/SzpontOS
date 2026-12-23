#ifndef INSTALL_INTERACTIVE_H
#define INSTALL_INTERACTIVE_H

#include "install_engine.h"

int install_interactive(void (*warning)(const char *path), install_progress_t progress);

#endif
