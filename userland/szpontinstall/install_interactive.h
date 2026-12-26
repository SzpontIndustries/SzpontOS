#ifndef INSTALL_INTERACTIVE_H
#define INSTALL_INTERACTIVE_H

#include <libszpontinstall/szpontinstall.h>
bool install_prompt_account(install_account_t *account);

void install_existing_nodes_hint(const char *path, const install_result_t *result);
int install_interactive(const install_profile_t *preset, void (*warning)(const char *path),
                        const char *(*diagnostic)(const install_result_t *, install_mode_t));

#endif
