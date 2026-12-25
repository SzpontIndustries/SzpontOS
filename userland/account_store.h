#ifndef SZPONT_ACCOUNT_STORE_H
#define SZPONT_ACCOUNT_STORE_H
#include "account_lock.h"

bool account_recover(void);
/* Returns a held writer descriptor; close it after commit or abort. */
int account_begin(install_accounts_t *db);
bool account_commit(install_accounts_t *db, const char *creating, const char *invalidate);
#endif
