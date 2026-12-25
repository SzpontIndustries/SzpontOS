#include "account_edit.h"
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 2) { fputs("usage: userdel user\n", stderr); return 2; }
    if (!account_delete_user(argv[1])) {
        fputs("userdel: cannot delete account; an enabled administrator must remain\n", stderr);
        return 1;
    }
    puts("Account removed; home directory retained.");
    return 0;
}
