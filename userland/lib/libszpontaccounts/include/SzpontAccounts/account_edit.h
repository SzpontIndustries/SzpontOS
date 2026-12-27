#ifndef SZPONT_ACCOUNT_EDIT_H
#define SZPONT_ACCOUNT_EDIT_H
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *name, *full, *uid, *primary, *extra, *home, *shell;
} user_options_t;

bool account_add_user(const user_options_t *opts);
bool account_delete_user(const char *name);
bool account_add_group(const char *name, const char *gid);
bool account_password(const char *name);
int account_failure(const char *tool, const char *reason);

#ifdef __cplusplus
}
#endif
#endif
