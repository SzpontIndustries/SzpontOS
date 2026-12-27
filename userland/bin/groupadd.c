#include <SzpontAccounts/account_edit.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    if (argc != 2 && (argc != 4 || strcmp(argv[1], "-g"))) {
        fputs("usage: groupadd [-g gid] group\n", stderr);
        return 2;
    }
    if (account_add_group(argv[argc - 1], argc == 4 ? argv[2] : NULL)) return 0;
    return account_failure("groupadd", "cannot create group; check privileges, name and GID");
}
