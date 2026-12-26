#include "account_edit.h"
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc > 2) { fputs("usage: passwd [user]\n", stderr); return 2; }
    if (!account_password(argc == 2 ? argv[1] : NULL)) {
        return account_failure("passwd", "password update failed");
    }
    puts("Password updated.");
    return 0;
}
