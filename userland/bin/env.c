/*
 * SzpontOS — env (Print or run in modified environment)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <SzpontSession/session_settings.h>

extern char **environ;

static void usage(void) {
    fprintf(stderr, "Usage: env [-i] [--session] [-u name] [name=value ...] [command [args ...]]\n");
    fprintf(stderr, "Set or display environment variables.\n\n");
    fprintf(stderr, "Options:\n");
    fprintf(stderr, "  -i, --ignore-environment  Start with an empty environment\n");
    fprintf(stderr, "      --session             Load committed LANG, TZ and XKB_DEFAULT_LAYOUT;\n");
    fprintf(stderr, "                            clear inherited locale overrides\n");
    fprintf(stderr, "  -u, --unset=NAME          Remove variable from the environment\n");
    fprintf(stderr, "  -h, --help                Display this help\n");
    fprintf(stderr, "Order regardless of flag position: -i, --session, -u, then assignments (last wins).\n");
    fprintf(stderr, "Profile lookup uses the original HOME and SZPONT_SYSTEM_ONLY.\n");
    exit(1);
}

static int read_locked_profile(const char *home, int dir, session_settings_t *settings) {
    /* A writer can leave a reversible session.conf after losing its lock.
     * Check the journal and the profile within one directory revision. */
    file_version_t before, after;
    struct stat journal;
    if (fversion(dir, &before)) return errno;
    if (!fstatat(dir, ".settings.journal", &journal, AT_SYMLINK_NOFOLLOW)) return EBUSY;
    if (errno != ENOENT) return errno;

    session_update_t profile;
    if (session_begin_profile(home, dir, &profile, settings) ||
        session_check_profile(&profile, &profile.base) || fversion(dir, &after))
        return errno == ENOENT ? EAGAIN : errno;
    if (!session_same_version(&before, &profile.parent) || !session_same_version(&before, &after))
        return EAGAIN;
    if (!profile.base.filesystem) *settings = session_system_settings();
    return 0;
}

static int snapshot_session(session_settings_t *settings) {
    if (session_system_only()) {
        *settings = session_system_settings();
        return 0;
    }
    if (getuid() != geteuid() || getgid() != getegid()) return EACCES;
    const char *home = getenv("HOME");
    for (int attempt = 0; ; ++attempt) {
        int dir = session_lock_profile(home, LOCK_SH);
        int error = errno;
        if (dir >= 0) {
            error = read_locked_profile(home, dir, settings);
            if (close(dir)) return errno;
        } else if (error == ENOENT) {
            /* A new account may lack .config, but HOME must be accessible. */
            struct stat st;
            if (lstat(home, &st)) return errno;
            if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return EACCES;
            *settings = session_system_settings();
            return 0;
        }
        if (error != EAGAIN && error != EBUSY && error != EINTR) return error;
        if (attempt == 4) return EBUSY;
        if (usleep(25000) && errno != EINTR) return errno;
    }
}

int main(int argc, char *argv[]) {
    int i = 1;
    int empty = 0, session = 0, unsets = 0;

    /* Save unset names in consumed argument slots; leave environ intact until lookup. */
    while (i < argc) {
        if (strcmp(argv[i], "-i") == 0 || strcmp(argv[i], "--ignore-environment") == 0 || strcmp(argv[i], "-") == 0) {
            empty = 1;
            i++;
        } else if (strcmp(argv[i], "--session") == 0) {
            session = 1;
            i++;
        } else if (strcmp(argv[i], "-u") == 0) {
            i++;
            if (i >= argc) {
                usage();
            }
            argv[++unsets] = argv[i];
            i++;
        } else if (strncmp(argv[i], "--unset=", 8) == 0) {
            argv[++unsets] = argv[i] + 8;
            i++;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage();
        } else {
            break;
        }
    }

    session_settings_t settings;
    if (session) {
        int error = snapshot_session(&settings);
        if (error) {
            fprintf(stderr, "env: cannot read session profile: %s\n", strerror(error));
            return 125;
        }
    }
    if ((empty && clearenv()) || (session && export_session_settings(&settings))) {
        perror("env: cannot prepare environment");
        return 125;
    }
    for (int n = 1; n <= unsets; ++n) {
        if (unsetenv(argv[n]) && session) {
            perror("env: cannot unset variable");
            return 125;
        }
    }

    /* Parse NAME=VALUE definitions */
    while (i < argc) {
        char *eq = strchr(argv[i], '=');
        if (eq && eq != argv[i]) {
            *eq = '\0';
            int result = setenv(argv[i], eq + 1, 1);
            *eq = '=';
            if (result && session) {
                perror("env: cannot set variable");
                return 125;
            }
            i++;
        } else {
            break;
        }
    }

    /* If no command is specified, print environment */
    if (i >= argc) {
        if (environ) {
            for (char **ep = environ; *ep; ep++) {
                printf("%s\n", *ep);
            }
        }
        return 0;
    }

    /* Execute command */
    execvp(argv[i], &argv[i]);
    fprintf(stderr, "env: failed to execute '%s': %s\n", argv[i], strerror(errno));
    return (errno == ENOENT) ? 127 : 126;
}
