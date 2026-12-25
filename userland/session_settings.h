#ifndef SESSION_SETTINGS_H
#define SESSION_SETTINGS_H
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* Import only regional settings, never credentials, PATH or loader options. */
static inline void load_session_settings(void) {
    FILE *file = fopen("/etc/environment", "r");
    if (file) {
        char line[128];
        while (fgets(line, sizeof(line), file)) {
            char *value = strchr(line, '=');
            if (!value) continue;
            *value++ = 0;
            if (strcmp(line, "LANG") && strcmp(line, "TZ") && strcmp(line, "XKB_DEFAULT_LAYOUT")) continue;
            value[strcspn(value, "\r\n")] = 0;
            if (*value && !strstr(value, "..") && *value != '/' &&
                !value[strspn(value, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-./+")])
                setenv(line, value, 0);
        }
        fclose(file);
    }
    setenv("LANG", "C.UTF-8", 0);
    setenv("TZ", ":/etc/localtime", 0);
    setenv("XKB_DEFAULT_LAYOUT", "us", 0);
    tzset();
}
#endif
