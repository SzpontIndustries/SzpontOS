#ifndef SESSION_SETTINGS_H
#define SESSION_SETTINGS_H
#include <locale.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Owned execve entries survive clearenv() and never alias a parent's environment. */
typedef struct {
    char lang[32], zone[32], layout[32];
} session_settings_t;

static inline void session_setting(session_settings_t *s, const char *key, const char *value) {
    if (!value) return;
    if (!strcmp(key, "LANG") && (!strcmp(value, "C.UTF-8") || !strcmp(value, "pl_PL.UTF-8") ||
                                 !strcmp(value, "en_US.UTF-8")))
        snprintf(s->lang, sizeof(s->lang), "LANG=%s", value);
    else if (!strcmp(key, "TZ") && (!strcmp(value, "UTC") || !strcmp(value, "Europe/Warsaw") ||
                                    !strcmp(value, ":/etc/localtime")))
        snprintf(s->zone, sizeof(s->zone), "TZ=%s", value);
    else if (!strcmp(key, "XKB_DEFAULT_LAYOUT") && (!strcmp(value, "us") || !strcmp(value, "pl")))
        snprintf(s->layout, sizeof(s->layout), "XKB_DEFAULT_LAYOUT=%s", value);
}

static inline session_settings_t session_settings(int inherit) {
    session_settings_t s = {"", "", ""};
    if (inherit) {
        session_setting(&s, "LANG", getenv("LANG"));
        session_setting(&s, "TZ", getenv("TZ"));
        session_setting(&s, "XKB_DEFAULT_LAYOUT", getenv("XKB_DEFAULT_LAYOUT"));
        if (*s.lang && *s.zone && *s.layout) return s;
    }
    session_settings_t defaults = {"LANG=C.UTF-8", "TZ=:/etc/localtime", "XKB_DEFAULT_LAYOUT=us"};
    FILE *file = fopen("/etc/environment", "r");
    if (file) {
        char line[128];
        int c;
        do {
            size_t n = 0;
            while ((c = fgetc(file)) != EOF && c != '\n') {
                /* Reject the whole record on overflow or embedded NUL. */
                if (!c) n = sizeof(line);
                else if (n < sizeof(line)) line[n++] = (char)c;
            }
            if (n >= sizeof(line) || ferror(file)) continue;
            if (n && line[n - 1] == '\r') --n;
            line[n] = 0;
            char *value = strchr(line, '=');
            if (!value) continue;
            *value++ = 0;
            session_setting(&defaults, line, value);
        } while (c != EOF);
        fclose(file);
    }
    if (!*s.lang) strcpy(s.lang, defaults.lang);
    if (!*s.zone) strcpy(s.zone, defaults.zone);
    if (!*s.layout) strcpy(s.layout, defaults.layout);
    return s;
}

static inline int export_session_settings(const session_settings_t *s) {
    if (setenv("LANG", s->lang + sizeof("LANG=") - 1, 1) ||
        setenv("TZ", s->zone + sizeof("TZ=") - 1, 1) ||
        setenv("XKB_DEFAULT_LAYOUT", s->layout + sizeof("XKB_DEFAULT_LAYOUT=") - 1, 1)) return -1;
    return 0;
}

static inline int load_session_settings(void) {
    session_settings_t s = session_settings(1);
    if (export_session_settings(&s) || unsetenv("LC_ALL") || unsetenv("LC_TIME")) return -1;
    if (!setlocale(LC_ALL, "") && !setlocale(LC_ALL, getenv("LANG"))) return -1;
    tzset();
    return 0;
}
#endif
