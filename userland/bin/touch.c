#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int usage(void) {
    fprintf(stderr, "usage: touch [-acm] [-r file | -t [[CC]YY]MMDDhhmm[.SS]] [--] file...\n");
    return 1;
}

static int pair(const char *p) {
    return (p[0] - '0') * 10 + (p[1] - '0');
}

static bool parse_date(const char *text, time_t *result) {
    size_t n = strspn(text, "0123456789");
    if (n != 8 && n != 10 && n != 12) return false;
    int seconds = 0;
    if (text[n]) {
        if (text[n] != '.' || strspn(text + n + 1, "0123456789") != 2 || text[n + 3]) return false;
        seconds = pair(text + n + 1);
    }
    int year;
    if (n == 8) {
        time_t now = time(NULL);
        struct tm local;
        if (!localtime_r(&now, &local)) return false;
        year = local.tm_year + 1900;
    } else if (n == 10) {
        year = pair(text);
        year += year < 69 ? 2000 : 1900;
    } else {
        year = pair(text) * 100 + pair(text + 2);
        if (!year) return false;
    }
    const char *p = text + n - 8;
    struct tm date = {.tm_year = year - 1900, .tm_mon = pair(p) - 1, .tm_mday = pair(p + 2),
                      .tm_hour = pair(p + 4), .tm_min = pair(p + 6), .tm_sec = seconds, .tm_isdst = -1};
    /* mktime normalizes impossible calendar dates and local DST gaps. */
    struct tm normalized = date;
    errno = 0;
    *result = mktime(&normalized);
    return (*result != (time_t)-1 || !errno) && normalized.tm_year == date.tm_year &&
           normalized.tm_mon == date.tm_mon && normalized.tm_mday == date.tm_mday &&
           normalized.tm_hour == date.tm_hour && normalized.tm_min == date.tm_min && normalized.tm_sec == date.tm_sec;
}

static int touch(const char *path, const struct timespec times[2], bool no_create) {
    if (utimensat(AT_FDCWD, path, times, 0) == 0) return 0;
    if (errno != ENOENT) return -1;
    if (no_create) return 0;

    int fd = open(path, O_CREAT | O_WRONLY | O_NONBLOCK | O_NOCTTY, 0666);
    if (fd < 0) return -1;
    if (futimens(fd, times) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return close(fd);
}

int main(int argc, char *argv[]) {
    bool atime = false, mtime = false, no_create = false;
    const char *reference = NULL, *date = NULL;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) {
            ++i;
            break;
        }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 'a') atime = true;
            else if (*p == 'm') mtime = true;
            else if (*p == 'c') no_create = true;
            else if (*p == 'r' || *p == 't') {
                if (!p[1] && ++i == argc) return usage();
                const char *arg = p[1] ? p + 1 : argv[i];
                if (*p == 'r') reference = arg;
                else date = arg;
                break;
            } else return usage();
        }
    }
    if (i == argc || (reference && date)) return usage();
    struct timespec times[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    if (reference) {
        struct stat st;
        if (stat(reference, &st) < 0) {
            fprintf(stderr, "touch: %s: %s\n", reference, strerror(errno));
            return 1;
        }
        times[0] = st.st_atim;
        times[1] = st.st_mtim;
    } else if (date) {
        time_t stamp;
        if (!parse_date(date, &stamp)) {
            fprintf(stderr, "touch: invalid date '%s'\n", date);
            return 1;
        }
        times[0] = times[1] = (struct timespec){stamp, 0};
    }
    if (atime && !mtime) times[1].tv_nsec = UTIME_OMIT;
    if (mtime && !atime) times[0].tv_nsec = UTIME_OMIT;
    int status = 0;
    for (; i < argc; ++i) {
        if (touch(argv[i], times, no_create) < 0) {
            fprintf(stderr, "touch: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }

    return status;
}
