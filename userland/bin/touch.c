#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static int usage(void) {
    fprintf(stderr, "usage: touch [-acmh] [--dry-run] [-d date | -r file | -t [[CC]YY]MMDDhhmm[.SS]] [--] file...\n"
                    "       touch [-amh] [--dry-run] --reference-root=DIR --target-root=DIR relative-file...\n"
                    "  --files0-from=FILE    replace operands with NUL-terminated names (- for stdin)\n"
                    "  --dry-run             show planned timestamps without applying changes\n"
                    "  Root pairs require existing documents; no absolute paths, . or .. components.\n"
                    "  -d, --date DATE       YYYY-MM-DD[Thh:mm[:ss[.fraction]][Z|+hh:mm|-hh:mm]]\n"
                    "  -h, --no-dereference  update the link itself; never create a file\n");
    return 1;
}

static int pair(const char *p) {
    return (p[0] - '0') * 10 + (p[1] - '0');
}

static bool convert_date(struct tm date, bool local, int offset, time_t *result) {
    /* Both conversions normalize impossible dates; mktime also shifts DST gaps. */
    struct tm normalized = date;
    errno = 0;
    time_t stamp = local ? mktime(&normalized) : timegm(&normalized);
    if ((stamp == (time_t)-1 && errno) || normalized.tm_year != date.tm_year ||
        normalized.tm_mon != date.tm_mon || normalized.tm_mday != date.tm_mday ||
        normalized.tm_hour != date.tm_hour || normalized.tm_min != date.tm_min ||
        normalized.tm_sec != date.tm_sec) return false;
    return !__builtin_sub_overflow(stamp, offset, result);
}

static bool read_pair(const char **cursor, int *value) {
    const char *p = *cursor;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return false;
    *value = pair(p);
    *cursor += 2;
    return true;
}

static bool parse_iso(const char *p, struct timespec *result) {
    struct tm date = {.tm_isdst = -1};
    int century, year;
    if (!read_pair(&p, &century) || !read_pair(&p, &year) || *p++ != '-' ||
        !read_pair(&p, &date.tm_mon) || *p++ != '-' || !read_pair(&p, &date.tm_mday)) return false;
    if (!century && !year) return false;
    date.tm_year = century * 100 + year - 1900;
    --date.tm_mon;
    result->tv_nsec = 0;
    if (!*p) return convert_date(date, true, 0, &result->tv_sec);

    if (*p != 'T' && *p != 't' && *p != ' ') return false;
    ++p;
    if (!read_pair(&p, &date.tm_hour) || *p++ != ':' || !read_pair(&p, &date.tm_min)) return false;
    if (*p == ':') {
        ++p;
        if (!read_pair(&p, &date.tm_sec)) return false;
        if (*p == '.' || *p == ',') {
            ++p;
            if (*p < '0' || *p > '9') return false;
            long place = 100000000;
            while (*p >= '0' && *p <= '9') {
                if (!place) return false;
                result->tv_nsec += (*p++ - '0') * place;
                place /= 10;
            }
        }
    }
    if (!*p) return convert_date(date, true, 0, &result->tv_sec);

    int offset = 0;
    if (*p == 'Z' || *p == 'z') {
        ++p;
    } else if (*p == '+' || *p == '-') {
        int sign = *p++ == '-' ? -1 : 1;
        int hours, minutes = 0;
        if (!read_pair(&p, &hours) || hours > 23) return false;
        if (*p) {
            if (*p == ':') ++p;
            if (!read_pair(&p, &minutes) || minutes > 59) return false;
        }
        offset = sign * (hours * 3600 + minutes * 60);
    } else return false;
    return !*p && convert_date(date, false, offset, &result->tv_sec);
}

static bool parse_compact(const char *text, time_t *result) {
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
        if (now == (time_t)-1 || !localtime_r(&now, &local)) return false;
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
    return convert_date(date, true, 0, result);
}

static int touch(const char *path, const struct timespec times[2], bool no_create, bool no_follow) {
    if (utimensat(AT_FDCWD, path, times, no_follow ? AT_SYMLINK_NOFOLLOW : 0) == 0) return 0;
    if (errno != ENOENT) return -1;
    if (no_create) return 0;
    if (no_follow) return -1;

    /* Never retry by name if another entry appeared after ENOENT. */
    int fd = open(path, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_NONBLOCK | O_NOCTTY, 0666);
    if (fd < 0) return -1;
    if (futimens(fd, times) < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return close(fd);
}

#include "touch_collection.h"

int main(int argc, char *argv[]) {
    bool atime = false, mtime = false, no_create = false, no_follow = false;
    const char *reference = NULL, *compact = NULL, *iso = NULL;
    const char *list = NULL, *source = NULL, *target = NULL;
    bool dry = false;
    int i = 1;
    for (; i < argc && argv[i][0] == '-' && argv[i][1]; ++i) {
        if (!strcmp(argv[i], "--")) {
            ++i;
            break;
        }
        if (!strcmp(argv[i], "--dry-run")) {
            dry = true;
            continue;
        }
        if (!strncmp(argv[i], "--files0-from=", 14)) {
            if (list || !argv[i][14]) return usage();
            list = argv[i] + 14;
            continue;
        }
        if (!strncmp(argv[i], "--reference-root=", 17)) {
            if (source || !argv[i][17]) return usage();
            source = argv[i] + 17;
            continue;
        }
        if (!strncmp(argv[i], "--target-root=", 14)) {
            if (target || !argv[i][14]) return usage();
            target = argv[i] + 14;
            continue;
        }
        if (!strcmp(argv[i], "--no-dereference")) {
            no_follow = true;
            continue;
        }
        if (!strcmp(argv[i], "--date")) {
            if (++i == argc) return usage();
            iso = argv[i];
            continue;
        }
        if (!strncmp(argv[i], "--date=", 7)) {
            iso = argv[i] + 7;
            continue;
        }
        for (const char *p = argv[i] + 1; *p; ++p) {
            if (*p == 'a') atime = true;
            else if (*p == 'm') mtime = true;
            else if (*p == 'c') no_create = true;
            else if (*p == 'h') no_follow = true;
            else if (*p == 'r' || *p == 't' || *p == 'd') {
                if (!p[1] && ++i == argc) return usage();
                const char *arg = p[1] ? p + 1 : argv[i];
                if (*p == 'r') reference = arg;
                else if (*p == 't') compact = arg;
                else iso = arg;
                break;
            } else return usage();
        }
    }
    if ((list ? i != argc : i == argc) || !!source != !!target ||
        (source && (reference || compact || iso)) || (reference && (compact || iso)) || (compact && iso)) return usage();
    struct timespec times[2] = {{0, UTIME_NOW}, {0, UTIME_NOW}};
    if (reference) {
        struct stat st;
        if ((no_follow ? lstat(reference, &st) : stat(reference, &st)) < 0) {
            fprintf(stderr, "touch: %s: %s\n", reference, strerror(errno));
            return 1;
        }
        times[0] = st.st_atim;
        times[1] = st.st_mtim;
    } else if (iso || compact) {
        struct timespec stamp = {0};
        if (!(iso ? parse_iso(iso, &stamp) : parse_compact(compact, &stamp.tv_sec))) {
            fprintf(stderr, "touch: invalid date '%s'\n", iso ? iso : compact);
            return 1;
        }
        times[0] = times[1] = stamp;
    }
    if (atime && !mtime) times[1].tv_nsec = UTIME_OMIT;
    if (mtime && !atime) times[0].tv_nsec = UTIME_OMIT;
    if (list || source || dry)
        return collection(list, argc - i, argv + i, source, target, reference, times, no_create, no_follow, dry);
    int status = 0;
    for (; i < argc; ++i) {
        if (touch(argv[i], times, no_create, no_follow) < 0) {
            fprintf(stderr, "touch: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }

    return status;
}
