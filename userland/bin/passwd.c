#include <SzpontAccounts/account_edit.h>
#include <SzpontAccounts/account_store.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc >= 2 && (!strcmp(argv[1], "--check") || !strcmp(argv[1], "--recover"))) {
        if (getuid() || geteuid()) { fputs("passwd: root required\n", stderr); return 1; }
        if (argc > 3 || (argc == 3 && argv[2][0] != '/')) {
            fputs("usage: passwd --check|--recover [/mounted-root]\n", stderr);
            return 2;
        }
        const char *root = argc == 3 ? argv[2] : "";
        install_accounts_t db;
        account_state_t state = !strcmp(argv[1], "--check") ? account_inspect(root, &db, NULL) : account_replay(root);
        fprintf(stderr, "passwd: %s\n", account_diagnostic(state));
        return state == ACCOUNT_READY ? 0 : 3;
    }
    if (argc > 2) { fputs("usage: passwd [user] | passwd --check|--recover [/mounted-root]\n", stderr); return 2; }
    if (!account_password(argc == 2 ? argv[1] : NULL)) {
        return account_failure("passwd", "password update failed");
    }
    puts("Password updated.");
    return 0;
}
