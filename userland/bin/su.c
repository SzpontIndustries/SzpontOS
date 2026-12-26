/*
 * SzpontOS — Switch User (su)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <pwd.h>
#include <grp.h>
#include <shadow.h>
#include <crypt.h>
#include <termios.h>
#include <fcntl.h>
#include <stdbool.h>

#include "../lib/libszpontaccounts/terminal_auth.h"

int main(int argc, char *argv[]) {
    uid_t real_uid = getuid();
    uid_t eff_uid = geteuid();

    const char *target_user = "root";
    bool login_shell = false;

    int idx = 1;
    while (idx < argc) {
        if (strcmp(argv[idx], "-") == 0 || strcmp(argv[idx], "-l") == 0 || strcmp(argv[idx], "--login") == 0) {
            login_shell = true;
            idx++;
        } else if (argv[idx][0] != '-') {
            target_user = argv[idx++];
            break;
        } else {
            idx++;
        }
    }

    int lock;
    /* If not root, check SUID and authenticate */
    if (real_uid != 0) {
        if (eff_uid != 0) {
            fprintf(stderr, "su: must be installed setuid root (chmod 4755)\n");
            return 1;
        }

        lock = terminal_authenticate(target_user, "Password: ");
        if (lock < 0) {
            fprintf(stderr, "su: Sorry\n");
            return 1;
        }
    } else lock = account_lock(LOCK_SH);

    /* Change supplementary groups */
    struct passwd *pw = lock >= 0 ? getpwnam(target_user) : NULL;
    if (!pw || initgroups(pw->pw_name, pw->pw_gid)) return 1;
    close(lock);

    /* Change credentials */
    if (setgid(pw->pw_gid) != 0) {
        fprintf(stderr, "su: setgid failed\n");
        return 1;
    }

    if (setuid(pw->pw_uid) != 0) {
        fprintf(stderr, "su: setuid failed\n");
        return 1;
    }

    /* Switch working directory to user home directory */
    if (login_shell && pw->pw_dir && *pw->pw_dir) {
        chdir(pw->pw_dir);
    }

    const char *shell = (pw->pw_shell && *pw->pw_shell) ? pw->pw_shell : "/bin/sh";
    char *sh_argv[3];
    if (login_shell) {
        sh_argv[0] = (char *)shell;
        sh_argv[1] = (char *)"-l";
        sh_argv[2] = NULL;
    } else {
        sh_argv[0] = (char *)shell;
        sh_argv[1] = NULL;
    }

    setenv("HOME", pw->pw_dir ? pw->pw_dir : "/", 1);
    setenv("USER", pw->pw_name, 1);
    setenv("LOGNAME", pw->pw_name, 1);
    setenv("SHELL", shell, 1);
    setenv("PATH", "/bin:/usr/bin:/usr/tbin:/sbin:/usr/sbin", 1);

    execve(shell, sh_argv, environ);

    fprintf(stderr, "su: failed to execute shell '%s'\n", shell);
    return 1;
}
