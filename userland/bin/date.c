/*
 * SzpontOS - /bin/date (Display Date & Time)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <errno.h>
#include <locale.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    setlocale(LC_TIME, "");
    bool utc = false;
    bool rfc2822 = false;
    bool iso8601 = false;
    const char *format = NULL;
    const char *reference = NULL;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-u") == 0 || strcmp(argv[i], "--utc") == 0) {
            utc = true;
        } else if (strcmp(argv[i], "-R") == 0 || strcmp(argv[i], "--rfc-2822") == 0) {
            rfc2822 = true;
        } else if (strcmp(argv[i], "-I") == 0 || strcmp(argv[i], "--iso-8601") == 0) {
            iso8601 = true;
        } else if (!strcmp(argv[i], "-r") || !strcmp(argv[i], "--reference") ||
                   !strncmp(argv[i], "--reference=", 12)) {
            if (reference) {
                fprintf(stderr, "date: multiple reference files\n");
                return 1;
            }
            reference = !strncmp(argv[i], "--reference=", 12) ? argv[i] + 12 : argv[++i];
            if (!reference || !*reference) {
                fprintf(stderr, "date: --reference requires a file name\n");
                return 1;
            }
        } else if (argv[i][0] == '+') {
            format = argv[i] + 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            printf("Usage: date [OPTION]... [+FORMAT]\n");
            printf("Display the current time in the given FORMAT.\n\n");
            printf("  -u, --utc       print Coordinated Universal Time (UTC)\n");
            printf("  -r, --reference=FILE  display FILE's modification time\n");
            printf("  -R, --rfc-2822  output date and time in RFC 2822 format\n");
            printf("  -I, --iso-8601  output date/time in ISO 8601 format\n");
            printf("  -h, --help      display this help and exit\n");
            return 0;
        } else {
            fprintf(stderr, "date: unexpected argument: %s\n", argv[i]);
            return 1;
        }
    }

    time_t when;
    if (reference) {
        struct stat st;
        if (stat(reference, &st) < 0) {
            fprintf(stderr, "date: %s: %s\n", reference, strerror(errno));
            return 1;
        }
        when = st.st_mtime;
    } else {
        struct timespec ts;
        if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
            perror("date: clock_gettime");
            return 1;
        }
        when = ts.tv_sec;
    }

    struct tm tm_buf;
    if (!(utc ? gmtime_r(&when, &tm_buf) : localtime_r(&when, &tm_buf))) {
        fprintf(stderr, "date: cannot convert timestamp\n");
        return 1;
    }
    if (!format) {
        if (rfc2822) {
            setlocale(LC_TIME, "C"); /* RFC 2822 requires English abbreviations. */
            format = "%a, %d %b %Y %T %z";
        } else if (iso8601) {
            format = tm_buf.tm_gmtoff ? "%FT%T%:z" : "%FT%TZ";
        } else {
            format = "%c %z %Z";
        }
    }
    for (size_t size = 256; size <= 1024 * 1024; size *= 2) {
        char *out = malloc(size);
        if (!out) break;
        if (!*format || strftime(out, size, format, &tm_buf)) {
            int failed = puts(*format ? out : "") < 0 || fflush(stdout) != 0;
            free(out);
            if (failed) perror("date: stdout");
            return failed;
        }
        free(out);
    }
    fprintf(stderr, "date: cannot format date\n");
    return 1;
}
