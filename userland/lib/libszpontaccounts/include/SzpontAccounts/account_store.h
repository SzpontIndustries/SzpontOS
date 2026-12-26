#ifndef SZPONT_ACCOUNT_STORE_H
#define SZPONT_ACCOUNT_STORE_H
#include <SzpontAccounts/account_lock.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ACCOUNT_READY, ACCOUNT_REDO, ACCOUNT_HOME_PENDING, ACCOUNT_BAD_JOURNAL,
    ACCOUNT_INVALID, ACCOUNT_IO
} account_state_t;

/* Empty prefix denotes the active root. Only READY and REDO are safe to
 * preserve without writing /home. A clean store has an all-zero journal ID. */
account_state_t account_inspect(const char *root, install_accounts_t *db, unsigned char journal[32]);
account_state_t account_replay(const char *root);
bool account_checkpoint(const char *root, bool verify_only);
bool account_backup_inspect(const char *root, unsigned char digest[32]);
account_state_t account_restore_offline(const char *root, const unsigned char digest[32]);
const char *account_diagnostic(account_state_t state);
/* Returns a held writer descriptor; close it after commit or abort. */
int account_begin(install_accounts_t *db);
bool account_commit(install_accounts_t *db, const char *creating, const char *invalidate);

#ifdef __cplusplus
}
#endif
#endif
