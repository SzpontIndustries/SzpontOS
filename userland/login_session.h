#ifndef SZPONT_LOGIN_SESSION_H
#define SZPONT_LOGIN_SESSION_H

#include "session_settings.h"
#include <errno.h>
#include <grp.h>
#include <linux/szpont_session.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/prctl.h>
#include <unistd.h>

static inline void revoke_session(pid_t leader) {
    if (leader > 1 && prctl(PR_SZPONT_REVOKE, (unsigned long)leader, 0UL, 0UL, 0UL))
        perror("Cannot revoke session");
}

/* Called only in the process about to exec. The CLI already owns its tty;
 * the desktop must detach from the display manager's controlling terminal. */
static inline int prepare_login_session(const struct passwd *pw, bool desktop, bool live) {
    if (!pw || !pw->pw_name || !*pw->pw_name || !pw->pw_dir || *pw->pw_dir != '/' ||
        !pw->pw_shell || *pw->pw_shell != '/' || (!live && pw->pw_uid < 1000)) {
        errno = EACCES;
        return -1;
    }
    if (desktop && setsid() < 0) return -1;
    if (prctl(PR_SZPONT_LOGIN, 0UL, 0UL, 0UL, 0UL)) return -1;
    signal(SIGTTIN, SIG_DFL);
    signal(SIGTTOU, SIG_DFL);
    signal(SIGTSTP, SIG_DFL);
    signal(SIGINT, SIG_DFL);
    signal(SIGQUIT, SIG_DFL);
    if (initgroups(pw->pw_name, pw->pw_gid) || setgid(pw->pw_gid) || setuid(pw->pw_uid) ||
        chdir(pw->pw_dir) || access(pw->pw_dir, X_OK)) return -1;

    const char *keys[] = {"TERM", "DISPLAY", "MESA_LOADER_DRIVER_OVERRIDE", "CROCUS_GEN8", "WINDOWPATH"};
    char values[sizeof(keys) / sizeof(keys[0])][128];
    size_t count = desktop ? sizeof(keys) / sizeof(keys[0]) : 1;
    for (size_t i = 0; i < count; ++i) {
        const char *value = getenv(keys[i]);
        if (value && strlen(value) >= sizeof(values[i])) { errno = E2BIG; return -1; }
        strcpy(values[i], value ? value : "");
    }
    if (clearenv()) return -1;
    for (size_t i = 0; i < count; ++i)
        if (*values[i] && setenv(keys[i], values[i], 1)) return -1;
    if (setenv("USER", pw->pw_name, 1) || setenv("LOGNAME", pw->pw_name, 1) ||
        setenv("HOME", pw->pw_dir, 1) || setenv("SHELL", pw->pw_shell, 1) ||
        setenv("PATH", "/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin", 1) ||
        setenv("ENV", "/etc/shrc", 1) || setenv("TERM", "xterm-256color", 0) ||
        setenv("COLORTERM", "truecolor", 1) || setenv("XDG_SESSION_TYPE", desktop ? "x11" : "tty", 1)) return -1;
    if (desktop && (setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 1) || setenv("XDG_RUNTIME_DIR", "/tmp", 1) ||
                    (live && setenv("SZPONT_LIVE_INSTALLER", "1", 1)))) return -1;
    load_session_settings();
    return getenv("LANG") && getenv("TZ") && getenv("XKB_DEFAULT_LAYOUT") ? 0 : -1;
}
#endif
