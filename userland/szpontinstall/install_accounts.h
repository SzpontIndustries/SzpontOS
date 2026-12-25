#ifndef INSTALL_ACCOUNTS_H
#define INSTALL_ACCOUNTS_H
#include <stdbool.h>

/* Only the verified PHC record crosses the UI/engine boundary. */
typedef struct {
    char name[33], full_name[65], hash[128];
} install_account_t;

const char *install_account_prepare(install_account_t *out, const char *name, const char *full_name,
                                    const char *password, const char *repeat);
bool install_account_valid(const install_account_t *account);
bool install_account_path(const char *path);
bool install_accounts_write(const char *root, const install_account_t *account);
/* Without an expected account, reconstruct the policy from the installed identity. */
bool install_accounts_verify(const char *root, const install_account_t *expected);
#endif
