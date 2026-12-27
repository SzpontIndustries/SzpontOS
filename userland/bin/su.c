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
#include <errno.h>
#include <stdbool.h>

#include <SzpontAccounts/terminal_auth.h>
#include <SzpontSession/settings_recovery.h>

static int login_environment(const char *home) {
    if (!home || home[0] != '/') {
        fprintf(stderr, "su: missing or invalid home directory\n");
        return -1;
    }
    if (chdir(home) || access(home, X_OK)) {
        fprintf(stderr, "su: cannot enter home directory '%s': %s\n", home, strerror(errno));
        return -1;
    }

    /* Only the terminal type belongs to the existing PTY. Copy it before clearenv. */
    char term[128] = "xterm-256color";
    const char *type = getenv("TERM");
    if (type && *type && strnlen(type, sizeof(term)) < sizeof(term) &&
        type[strspn(type, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_+.-")] == '\0' &&
        type[0] != '.')
        strcpy(term, type);

    if (clearenv() || setenv("TERM", term, 1) ||
        setenv("COLORTERM", "truecolor", 1) || setenv("ENV", "/etc/shrc", 1) ||
        setenv("XDG_SESSION_TYPE", "tty", 1)) {
        perror("su: login environment");
        return -1;
    }
    return 0;
}

static int login_profile(const char *home, bool interactive) {
    for (;;) {
        const char *reason;
        switch (settings_login(home, SETTINGS_CONSOLE)) {
        case SETTINGS_OK: return 0;
        case SETTINGS_BUSY: reason = "Settings save in progress"; break;
        case SETTINGS_CONFLICT: reason = "Conflicting account profile changes"; break;
        case SETTINGS_INVALID: reason = "Damaged settings journal"; break;
        case SETTINGS_BAD_PROFILE: reason = "Invalid or unsafe session.conf"; break;
        case SETTINGS_OWNER: reason = "Unsafe profile ownership or permissions"; break;
        case SETTINGS_IO: reason = "Account profile I/O error"; break;
        default:
            perror("su: cannot activate account settings");
            return -1;
        }
        fprintf(stderr, "su: %s.\n", reason);
        /* Unlike login, su has no private runtime for a temporary profile. */
        if (!interactive || !isatty(STDIN_FILENO) || !isatty(STDERR_FILENO)) return -1;
        char choice[2];
        if (!terminal_line("[r]etry or [c]ancel (default): ", choice, sizeof(choice), false) ||
            (choice[0] != 'r' && choice[0] != 'R')) return -1;
    }
}

int main(int argc, char *argv[]) {
    uid_t real_uid = getuid();
    uid_t eff_uid = geteuid();

    const char *target_user = "root";
    bool login_shell = false;
    char *command = NULL;

    int idx = 1;
    while (idx < argc) {
        if (strcmp(argv[idx], "-") == 0 || strcmp(argv[idx], "-l") == 0 || strcmp(argv[idx], "--login") == 0) {
            login_shell = true;
            idx++;
        } else if (!strcmp(argv[idx], "-c") || !strcmp(argv[idx], "--command")) {
            if (command || ++idx == argc) {
                fprintf(stderr, "su: -c requires a single command\n");
                return 1;
            }
            command = argv[idx++];
        } else {
            if (!strcmp(argv[idx], "--")) idx++;
            else if (argv[idx][0] == '-') {
                fprintf(stderr, "su: unknown option '%s'\n", argv[idx]);
                return 1;
            }
            if (idx < argc) target_user = argv[idx++];
            break;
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
    if (lock < 0) {
        perror("su: account lock");
        return 1;
    }
    if (!pw || initgroups(pw->pw_name, pw->pw_gid)) {
        if (!pw) fprintf(stderr, "su: unknown user '%s'\n", target_user);
        else perror("su: initgroups");
        close(lock);
        return 1;
    }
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

    if (getuid() != pw->pw_uid || geteuid() != pw->pw_uid ||
        getgid() != pw->pw_gid || getegid() != pw->pw_gid) {
        fprintf(stderr, "su: failed to switch credentials\n");
        return 1;
    }

    if (login_shell && login_environment(pw->pw_dir)) return 1;
    const char *home = (pw->pw_dir && *pw->pw_dir) ? pw->pw_dir : "/";
    const char *shell = (pw->pw_shell && *pw->pw_shell) ? pw->pw_shell : "/bin/sh";
    if (setenv("HOME", home, 1) || setenv("USER", pw->pw_name, 1) ||
        setenv("LOGNAME", pw->pw_name, 1) || setenv("SHELL", shell, 1) ||
        setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 1)) {
        perror("su: shell environment");
        return 1;
    }
    /* settings_login clears inherited XDG_CONFIG_HOME and SZPONT_SYSTEM_ONLY.
     * Arguments after the account may include the shell's own -c or a script. */
    if (login_shell) {
        if (login_profile(home, !command && idx == argc)) return 1;
    } else if (settings_login(pw->pw_dir, SETTINGS_BEST_EFFORT)) {
        perror("su: cannot activate account settings");
        return 1;
    }

    /* Reuse consumed argument slots, preserving the shell's remaining arguments and NULL. */
    char **sh_argv = argv + idx;
    if (command) {
        *--sh_argv = command;
        *--sh_argv = "-c";
    }
    *--sh_argv = (char *)shell;
    if (login_shell) {
        const char *base = strrchr(shell, '/');
        base = base ? base + 1 : shell;
        char *name = malloc(strlen(base) + 2);
        if (!name) {
            perror("su: login shell name");
            return 1;
        }
        name[0] = '-';
        strcpy(name + 1, base);
        sh_argv[0] = name;
    }

    execve(shell, sh_argv, environ);
    int error = errno;
    fprintf(stderr, "su: cannot execute shell '%s': %s\n", shell, strerror(error));
    return error == ENOENT ? 127 : 126;
}
