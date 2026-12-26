#ifndef SZPONT_TERMINAL_AUTH_H
#define SZPONT_TERMINAL_AUTH_H

#include <SzpontAccounts/account_lock.h>

#include <crypt.h>
#include <shadow.h>
#include <stdbool.h>
#include <stdio.h>
#include <termios.h>
#include <unistd.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline void erase_secret(char *s, size_t size) {
    volatile char *p = s;
    while (size--) *p++ = 0;
}

/* Avoid stdio read-ahead for secrets. Refuse to prompt unless the terminal
 * accepted no-echo mode, and drain overlong lines instead of truncating. */
static inline bool terminal_line(const char *prompt, char *out, size_t size, bool secret) {
    struct termios saved;
    if (tcgetattr(STDIN_FILENO, &saved)) return false;
    if (secret) {
        struct termios quiet = saved;
        quiet.c_lflag &= ~(ECHO | ECHOE | ECHOK | ECHONL | ISIG);
        if (tcsetattr(STDIN_FILENO, TCSANOW, &quiet)) return false;
        if (tcgetattr(STDIN_FILENO, &quiet) || (quiet.c_lflag & ECHO)) {
            tcsetattr(STDIN_FILENO, TCSANOW, &saved);
            return false;
        }
    }
    fputs(prompt, stderr);
    fflush(stderr);
    size_t n = 0;
    bool valid = true, complete = false;
    char c;
    while (read(STDIN_FILENO, &c, 1) == 1) {
        if (c == '\n' || c == '\r') { complete = true; break; }
        if (!c || n + 1 >= size) valid = false;
        else out[n++] = c;
    }
    out[n] = 0;
    if (secret) {
        if (tcsetattr(STDIN_FILENO, TCSANOW, &saved)) valid = false;
        fputc('\n', stderr);
    }
    return complete && valid;
}

/* On success the caller keeps the snapshot locked through initgroups. */
static inline int terminal_authenticate(const char *name, const char *prompt) {
    char password[128];
    int lock = terminal_line(prompt, password, sizeof(password), true) ? account_lock(LOCK_SH) : -1;
    struct spwd *sp = lock >= 0 ? getspnam(name) : NULL;
    bool ok = sp && !crypt_checkpass(password, sp->sp_pwdp);
    erase_secret(password, sizeof(password));
    if (ok) return lock;
    if (lock >= 0) close(lock);
    return -1;
}

#ifdef __cplusplus
}
#endif
#endif
