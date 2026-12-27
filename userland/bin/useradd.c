#include <SzpontAccounts/account_edit.h>
#include <stdio.h>
#include <string.h>

int main(int argc, char **argv) {
    user_options_t opts = {0};
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-m")) continue;
        if (argv[i][0] != '-') {
            if (opts.name) goto usage;
            opts.name = argv[i];
            continue;
        }
        if (!argv[i][1] || argv[i][2] || i + 1 == argc) goto usage;
        const char **field;
        switch (argv[i][1]) {
        case 'c': field = &opts.full; break;
        case 'u': field = &opts.uid; break;
        case 'g': field = &opts.primary; break;
        case 'G': field = &opts.extra; break;
        case 'd': field = &opts.home; break;
        case 's': field = &opts.shell; break;
        default: goto usage;
        }
        if (*field) goto usage;
        *field = argv[++i];
    }
    if (!opts.name) goto usage;
    if (account_add_user(&opts)) {
        printf("Account created. Run passwd %s to enable login.\n", opts.name);
        return 0;
    }
    return account_failure("useradd", "cannot create account; check privileges, IDs, groups and home");
usage:
    fputs("usage: useradd [-m] [-c name] [-u uid] [-g group] [-G group,...] [-d /home/user] [-s /bin/sh] user\n", stderr);
    return 2;
}
