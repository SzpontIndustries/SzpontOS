#include <time.h>
#include <sys/time.h>
#include <sys/stat.h>
#include <sys/timeb.h>
#include <utime.h>
#include <sys/sysinfo.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
#include <langinfo.h>
#include <pthread.h>
#include <stdlib.h>

#include <sys/syscall.h>
#include <errno.h>

time_t time(time_t *tloc) {
    return (time_t)__syscall1(SYS_time, (int64_t)tloc);
}

int gettimeofday(struct timeval *tv, struct timezone *tz) {
    return (int)__syscall2(SYS_gettimeofday, (int64_t)tv, (int64_t)tz);
}

clock_t clock(void) {
    struct timespec ts;
    if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0) {
        return (clock_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000);
    }
    struct timeval tv;
    gettimeofday(&tv, NULL);
    return (clock_t)(tv.tv_sec * 1000 + tv.tv_usec / 1000);
}

int clock_gettime(clockid_t clk_id, struct timespec *tp) {
    return (int)__syscall2(SYS_clock_gettime, (int64_t)clk_id, (int64_t)tp);
}

int clock_settime(clockid_t clk_id, const struct timespec *tp) {
    return (int)__syscall2(SYS_clock_settime, (int64_t)clk_id, (int64_t)tp);
}

int clock_getres(clockid_t clk_id, struct timespec *res) {
    return (int)__syscall2(SYS_clock_getres, (int64_t)clk_id, (int64_t)res);
}

int nanosleep(const struct timespec *req, struct timespec *rem) {
    return (int)__syscall2(SYS_nanosleep, (int64_t)req, (int64_t)rem);
}

int clock_nanosleep(clockid_t clock_id, int flags, const struct timespec *request, struct timespec *remain) {
    int64_t ret = __syscall4(SYS_clock_nanosleep, (int64_t)clock_id, (int64_t)flags, (int64_t)request, (int64_t)remain);
    if (ret < 0) {
        return (int)-ret;
    }
    return 0;
}

int ftime(struct timeb *tp) {
    if (!tp)
        return -1;
    struct timeval tv;
    gettimeofday(&tv, NULL);
    tp->time = tv.tv_sec;
    tp->millitm = tv.tv_usec / 1000;
    tp->timezone = 0;
    tp->dstflag = 0;
    return 0;
}

int setitimer(int which, const struct itimerval *new_value, struct itimerval *old_value) {
    (void)which;
    (void)old_value;
    if (new_value) {
        alarm((unsigned int)new_value->it_value.tv_sec);
    }
    return 0;
}

int getitimer(int which, struct itimerval *curr_value) {
    (void)which;
    if (curr_value) {
        memset(curr_value, 0, sizeof(struct itimerval));
    }
    return 0;
}

/* Let the kernel copy and convert the legacy layouts so faults yield EFAULT. */
static int set_file_times(int number, const char *filename, const void *times) {
    int64_t rc = __syscall2(number, (int64_t)filename, (int64_t)times);
    if (rc >= 0) return 0;
    errno = (int)-rc;
    return -1;
}

int utimes(const char *filename, const struct timeval times[2]) {
    return set_file_times(SYS_utimes, filename, times);
}

int utime(const char *filename, const struct utimbuf *times) {
    return set_file_times(SYS_utime, filename, times);
}

static struct tm g_tm;

static long floor_div(long x, long divisor) {
    return x / divisor - (x % divisor < 0);
}

static int leap_year(long y) {
    return y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
}

static long jan1(long year) {
    long y = year - 1;
    return 365 * y + floor_div(y, 4) - floor_div(y, 100) + floor_div(y, 400) - 719162;
}

static int month_start(long year, int month) {
    static const int start[] = {0,31,59,90,120,151,181,212,243,273,304,334,365};
    return start[month] + (month > 1 && leap_year(year));
}

static time_t wall_seconds(const struct tm *tm) {
    long carry = floor_div(tm->tm_mon, 12);
    long y = (long)tm->tm_year + 1900 + carry;
    int month = tm->tm_mon - carry * 12;
    long days = jan1(y) + month_start(y, month) + tm->tm_mday - 1;
    return ((days * 24 + tm->tm_hour) * 60 + tm->tm_min) * 60 + tm->tm_sec;
}

struct tm *gmtime_r(const time_t *timep, struct tm *result) {
    if (!timep || !result)
        return NULL;
    time_t t = *timep;

    long days = floor_div(t, 86400);
    int seconds = (t % 86400 + 86400) % 86400;
    result->tm_sec = seconds % 60;
    result->tm_min = seconds / 60 % 60;
    result->tm_hour = seconds / 3600;
    result->tm_wday = ((days + 4) % 7 + 7) % 7;
    long year = 1970 + floor_div(days * 400, 146097);
    while (days < jan1(year)) --year;
    while (days >= jan1(year + 1)) ++year;
    if (year - 1900 < INT_MIN || year - 1900 > INT_MAX) {
        errno = EOVERFLOW;
        return NULL;
    }
    days -= jan1(year);

    result->tm_year = year - 1900;
    result->tm_yday = days;

    int leap = leap_year(year);
    int month_days[] = {31, 28 + leap, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
    int month = 0;
    while (month < 12 && days >= month_days[month]) {
        days -= month_days[month];
        month++;
    }

    result->tm_mon = month;
    result->tm_mday = days + 1;
    result->tm_isdst = 0;
    result->tm_gmtoff = 0;
    result->tm_zone = "UTC";

    return result;
}

struct tm *gmtime(const time_t *timep) {
    return gmtime_r(timep, &g_tm);
}

typedef struct { int offset, dst; const char *name; } zone_type_t;
typedef struct {
    int month, week, day, julian, seconds;
} zone_rule_t;
typedef struct {
    const unsigned char *times, *indices, *types;
    const char *names;
    unsigned count, width;
    char abbr[2][32];
    int offset[2];
    zone_rule_t start, end;
} zone_t;

/* The TZif footer uses POSIX signs (seconds west), unlike ttinfo. */
static int zone_number(const char **cursor, int max, int *out) {
    const char *p = *cursor;
    int n = 0;
    while (*p >= '0' && *p <= '9') {
        n = n * 10 + *p++ - '0';
        if (n > max) return 0;
    }
    if (p == *cursor) return 0;
    *cursor = p;
    *out = n;
    return 1;
}

static int zone_hms(const char **cursor, int max, int *out) {
    const char *p = *cursor;
    int sign = *p == '-' ? -1 : 1, h, m = 0, s = 0;
    if (*p == '-' || *p == '+') ++p;
    if (!zone_number(&p, max, &h)) return 0;
    if (*p == ':') {
        ++p;
        if (!zone_number(&p, 59, &m)) return 0;
        if (*p == ':') {
            ++p;
            if (!zone_number(&p, 59, &s)) return 0;
        }
    }
    *cursor = p;
    *out = sign * (h * 3600 + m * 60 + s);
    return 1;
}

static int zone_abbr(const char **cursor, char *out) {
    const char *p = *cursor;
    int quoted = *p == '<';
    if (quoted) ++p;
    const char *start = p;
    while ((*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
           (quoted && ((*p >= '0' && *p <= '9') || *p == '+' || *p == '-'))) ++p;
    if (p - start < 3 || p - start >= 32 || (quoted && *p != '>')) return 0;
    memcpy(out, start, p - start);
    *cursor = p + quoted;
    return 1;
}

static int zone_rule(const char **cursor, zone_rule_t *r) {
    const char *p = *cursor;
    if (*p++ != ',') return 0;
    if (*p == 'M') {
        ++p;
        if (!zone_number(&p, 12, &r->month) || !r->month || *p++ != '.' ||
            !zone_number(&p, 5, &r->week) || !r->week || *p++ != '.' ||
            !zone_number(&p, 6, &r->day)) return 0;
    } else {
        r->julian = *p == 'J';
        if (r->julian) ++p;
        if (!zone_number(&p, 365, &r->day) || r->day < r->julian) return 0;
    }
    r->seconds = 7200;
    if (*p == '/') {
        ++p;
        if (!zone_hms(&p, 167, &r->seconds)) return 0;
    }
    *cursor = p;
    return 1;
}

static int zone_footer(zone_t *z, const unsigned char *data, size_t n) {
    char text[256];
    if (n < 2 || n - 2 >= sizeof(text) || data[0] != '\n' || data[n-1] != '\n' ||
        memchr(data + 1, 0, n - 2)) return 0;
    if (n == 2) return 1;
    memcpy(text, data + 1, n - 2);
    text[n-2] = 0;
    const char *p = text;
    if (!zone_abbr(&p, z->abbr[0]) || !zone_hms(&p, 24, &z->offset[0])) return 0;
    z->offset[0] = -z->offset[0];
    if (!*p) return 1;
    if (!zone_abbr(&p, z->abbr[1])) return 0;
    z->offset[1] = z->offset[0] + 3600;
    if (*p != ',') {
        if (!zone_hms(&p, 24, &z->offset[1])) return 0;
        z->offset[1] = -z->offset[1];
    }
    return zone_rule(&p, &z->start) && zone_rule(&p, &z->end) && !*p;
}

static time_t rule_time(long year, const zone_rule_t *r, int previous_offset) {
    long day = jan1(year);
    if (r->month) {
        int start = month_start(year, r->month - 1);
        int next = month_start(year, r->month);
        int weekday = ((day + start + 4) % 7 + 7) % 7;
        int date = start + (r->day - weekday + 7) % 7 + 7 * (r->week - 1);
        day += date >= next ? date - 7 : date;
    } else {
        day += r->day - r->julian + (r->julian && r->day >= 60 && leap_year(year));
    }
    return day * 86400 + r->seconds - previous_offset;
}

static pthread_mutex_t zone_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char zone_data[16384 + 1];
static char zone_path[256];
static zone_t zone;

static uint32_t be32(const unsigned char *p) {
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static time_t transition(const zone_t *z, unsigned i) {
    const unsigned char *p = z->times + i * z->width;
    if (z->width == 4) return (int32_t)be32(p);
    return (time_t)((uint64_t)be32(p) << 32 | be32(p + 4));
}

/* TZif v2+ embeds a compatibility block before the signed 64-bit timeline. */
static zone_t parse_zone(const unsigned char *p, size_t size) {
    zone_t invalid = {0};
    for (unsigned width = 4; width <= 8; width += 4) {
        if (size < 44 || memcmp(p, "TZif", 4) || (p[4] && (p[4] < '2' || p[4] > '4'))) return invalid;
        unsigned count = be32(p + 32), types = be32(p + 36), chars = be32(p + 40);
        uint64_t length = 44ULL + be32(p + 20) + be32(p + 24) + (width + 4ULL) * be32(p + 28) +
                          (width + 1ULL) * count + 6ULL * types + chars;
        if (length > size || !types || types > 256 || !chars) return invalid;
        if (width == 4 && p[4]) {
            p += length;
            size -= length;
            continue;
        }
        zone_t z = {.times = p + 44, .count = count, .width = width};
        z.indices = z.times + width * count;
        z.types = z.indices + count;
        z.names = (const char *)(z.types + 6 * types);
        if (z.names[chars - 1]) return invalid;
        for (unsigned i = 0; i < count; ++i)
            if (z.indices[i] >= types || (i && transition(&z, i) <= transition(&z, i - 1))) return invalid;
        for (unsigned i = 0; i < types; ++i) {
            const unsigned char *type = z.types + i * 6;
            int offset = (int32_t)be32(type);
            if (offset < -89999 || offset > 93599 || type[4] > 1 || type[5] >= chars) return invalid;
        }
        if (width == 8 && (!p[4] || !zone_footer(&z, p + length, size - length))) return invalid;
        if (width == 4 && length != size) return invalid;
        return z;
    }
    return invalid;
}

static int open_zone(char *path) {
    if (!strcmp(path, "/etc/localtime")) return open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    int fd = open("/usr/share/zoneinfo", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    char *part = path + sizeof("/usr/share/zoneinfo/") - 1;
    while (fd >= 0) {
        char *slash = strchr(part, '/');
        if (slash) *slash = 0;
        int next = *part ? openat(fd, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | (slash ? O_DIRECTORY : 0)) : -1;
        close(fd);
        if (!slash) return next;
        part = slash + 1;
        fd = next;
    }
    return -1;
}

static void load_zone(int force) {
    const char *name = getenv("TZ");
    if (name && *name == ':') ++name;
    char path[sizeof(zone_path)];
    if (!name || !strcmp(name, "/etc/localtime")) strcpy(path, "/etc/localtime");
    else if (!*name || !strcmp(name, "UTC") || !strcmp(name, "UTC0") || !strcmp(name, "GMT") ||
             *name == '/' || strspn(name, "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-/") != strlen(name) ||
             strlen(name) >= sizeof(path) - sizeof("/usr/share/zoneinfo/"))
        strcpy(path, "UTC");
    else snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", name);
    if (!force && !strcmp(zone_path, path)) return;
    strcpy(zone_path, path);
    zone = (zone_t){0};
    if (*path != '/') return;
    int fd = open_zone(path);
    if (fd < 0) return;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) { close(fd); return; }
    size_t used = 0;
    while (used < sizeof(zone_data)) {
        ssize_t n = read(fd, zone_data + used, sizeof(zone_data) - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            if (!n) zone = parse_zone(zone_data, used);
            break;
        }
        used += n;
    }
    close(fd);
}

void tzset(void) {
    int saved = errno;
    pthread_mutex_lock(&zone_lock);
    load_zone(1);
    pthread_mutex_unlock(&zone_lock);
    errno = saved;
}

static zone_type_t zone_at(time_t t) {
    if (!zone.types) return (zone_type_t){0};
    unsigned lo = 0, hi = zone.count;
    while (lo < hi) {
        unsigned mid = (lo + hi) / 2;
        if (transition(&zone, mid) <= t) lo = mid + 1;
        else hi = mid;
    }
    if (*zone.abbr[0] && (!zone.count || t > transition(&zone, zone.count - 1))) {
        int dst = 0;
        if (*zone.abbr[1]) {
            struct tm utc;
            if (!gmtime_r(&t, &utc)) return (zone_type_t){0};
            long year = (long)utc.tm_year + 1900;
            /* Signed and extended transition hours can cross a year boundary.
             * Take the most recent event, including southern summer seasons. */
            time_t last = INT64_MIN;
            for (long y = year - 1; y <= year + 1; ++y) {
                time_t start = rule_time(y, &zone.start, zone.offset[0]);
                time_t end = rule_time(y, &zone.end, zone.offset[1]);
                if (start <= t && start > last) { last = start; dst = 1; }
                if (end <= t && end > last) { last = end; dst = 0; }
            }
        }
        return (zone_type_t){zone.offset[dst], dst, zone.abbr[dst]};
    }
    const unsigned char *type = zone.types + 6 * (lo ? zone.indices[lo - 1] : 0);
    return (zone_type_t){(int32_t)be32(type), type[4], zone.names + type[5]};
}

/* Called under zone_lock. Copies of struct tm may outlive a TZif reload. */
static const char *zone_name(const char *name) {
    struct entry { struct entry *next; char text[]; };
    static struct entry *names;
    if (!name) return "UTC";
    for (struct entry *p = names; p; p = p->next)
        if (!strcmp(p->text, name)) return p->text;
    struct entry *p = malloc(sizeof(*p) + strlen(name) + 1);
    if (!p) return NULL;
    strcpy(p->text, name);
    p->next = names;
    names = p;
    return p->text;
}

static struct tm *to_local(time_t t, struct tm *result) {
    zone_type_t type = zone_at(t);
    if (__builtin_add_overflow(t, type.offset, &t)) { errno = EOVERFLOW; return NULL; }
    if (!gmtime_r(&t, result)) return NULL;
    result->tm_isdst = type.dst;
    result->tm_gmtoff = type.offset;
    result->tm_zone = zone_name(type.name);
    if (!result->tm_zone) { errno = ENOMEM; return NULL; }
    return result;
}

struct tm *localtime_r(const time_t *timep, struct tm *result) {
    if (!timep || !result) return NULL;
    int saved = errno;
    pthread_mutex_lock(&zone_lock);
    load_zone(0);
    struct tm *out = to_local(*timep, result);
    pthread_mutex_unlock(&zone_lock);
    if (out) errno = saved;
    return out;
}

struct tm *localtime(const time_t *timep) {
    return localtime_r(timep, &g_tm);
}

static char g_asctime_buf[32];

char *asctime_r(const struct tm *tm, char *buf) {
    if (!tm || !buf)
        return NULL;
    static const char wdays[] = "SunMonTueWedThuFriSat";
    static const char months[] = "JanFebMarAprMayJunJulAugSepOctNovDec";

    char wday_str[4] = {wdays[(tm->tm_wday % 7) * 3], wdays[(tm->tm_wday % 7) * 3 + 1],
                        wdays[(tm->tm_wday % 7) * 3 + 2], '\0'};
    char mon_str[4] = {months[(tm->tm_mon % 12) * 3], months[(tm->tm_mon % 12) * 3 + 1],
                       months[(tm->tm_mon % 12) * 3 + 2], '\0'};

    snprintf(buf, 32, "%s %s %2d %02d:%02d:%02d %04d\n", wday_str, mon_str, tm->tm_mday, tm->tm_hour, tm->tm_min,
             tm->tm_sec, 1900 + tm->tm_year);
    return buf;
}

char *asctime(const struct tm *tm) {
    return asctime_r(tm, g_asctime_buf);
}

char *ctime_r(const time_t *timep, char *buf) {
    struct tm t;
    return asctime_r(localtime_r(timep, &t), buf);
}

char *ctime(const time_t *timep) {
    return ctime_r(timep, g_asctime_buf);
}

time_t timegm(struct tm *tm) {
    if (!tm) return -1;
    time_t t = wall_seconds(tm);
    return gmtime_r(&t, tm) ? t : -1;
}

time_t mktime(struct tm *tm) {
    if (!tm) return -1;
    time_t wall = wall_seconds(tm);
    int saved = errno;
    pthread_mutex_lock(&zone_lock);
    load_zone(0);
    /* Test both sides of a transition. Prefer the requested side of a fold;
     * in a spring gap use the old offset to normalize forwards by default. */
    zone_type_t before = zone_at(wall - 86400), after = zone_at(wall + 86400);
    time_t a = wall - before.offset, b = wall - after.offset;
    int valid_a = zone_at(a).offset == before.offset, valid_b = zone_at(b).offset == after.offset;
    int use_b = valid_a != valid_b ? valid_b : tm->tm_isdst >= 0 && after.dst == !!tm->tm_isdst;
    time_t t = use_b ? b : a;
    struct tm *out = to_local(t, tm);
    pthread_mutex_unlock(&zone_lock);
    if (!out) return -1;
    errno = saved;
    return t;
}

/* The Thursday of an ISO week determines its week-based year. */
static int iso_week(const struct tm *tm, long *year) {
    long thursday = (long)tm->tm_yday + 3 - (tm->tm_wday + 6) % 7;
    if (thursday < 0) {
        --*year;
        thursday += 365 + leap_year(*year);
    } else if (thursday >= 365 + leap_year(*year)) {
        thursday -= 365 + leap_year(*year);
        ++*year;
    }
    return thursday / 7 + 1;
}

struct time_output { char *next; size_t left; };

static int format_time(struct time_output *out, const char *fmt, const struct tm *tm) {
    while (*fmt) {
        if (*fmt != '%') {
            if (!out->left) return 0;
            *out->next++ = *fmt++;
            --out->left;
            continue;
        }
        const char *start = fmt++;
        char modifier = 0;
        if (*fmt == 'E' || *fmt == 'O' || (*fmt == ':' && fmt[1] == 'z')) modifier = *fmt++;
        char code = *fmt;
        if (code) ++fmt;
        char buf[48];
        const char *text = NULL, *sub = NULL;
        long year = (long)tm->tm_year + 1900, number = 0;
        int width = 2;
        switch (code) {
        case '%': text = "%"; break;
        case 'n': text = "\n"; break;
        case 't': text = "\t"; break;
        case 'a': case 'A':
            if ((unsigned)tm->tm_wday > 6) return 0;
            text = nl_langinfo((code == 'a' ? ABDAY_1 : DAY_1) + tm->tm_wday);
            break;
        case 'b': case 'h': case 'B':
            if ((unsigned)tm->tm_mon > 11) return 0;
            text = nl_langinfo((code != 'B' ? ABMON_1 : modifier == 'O' ? ALTMON_1 : MON_1) + tm->tm_mon);
            break;
        case 'c': sub = nl_langinfo(D_T_FMT); break;
        case 'x': sub = nl_langinfo(D_FMT); break;
        case 'X': sub = nl_langinfo(T_FMT); break;
        case 'r': sub = nl_langinfo(T_FMT_AMPM); break;
        case 'D': sub = "%m/%d/%y"; break;
        case 'F': sub = "%Y-%m-%d"; break;
        case 'R': sub = "%H:%M"; break;
        case 'T': sub = "%H:%M:%S"; break;
        case 'p': text = nl_langinfo(tm->tm_hour < 12 ? AM_STR : PM_STR); break;
        case 'C': number = floor_div(year, 100); break;
        case 'Y': number = year; width = 4; break;
        case 'y': number = (year % 100 + 100) % 100; break;
        case 'm': number = (long)tm->tm_mon + 1; break;
        case 'd': case 'e': number = tm->tm_mday; break;
        case 'H': case 'k': number = tm->tm_hour; break;
        case 'I': case 'l': number = tm->tm_hour % 12 ? tm->tm_hour % 12 : 12; break;
        case 'M': number = tm->tm_min; break;
        case 'S': number = tm->tm_sec; break;
        case 'j': number = (long)tm->tm_yday + 1; width = 3; break;
        case 'u': number = tm->tm_wday ? tm->tm_wday : 7; width = 1; break;
        case 'w': number = tm->tm_wday; width = 1; break;
        case 'U': number = ((long)tm->tm_yday + 7 - tm->tm_wday) / 7; break;
        case 'W': number = ((long)tm->tm_yday + 7 - (tm->tm_wday + 6) % 7) / 7; break;
        case 'G': case 'g': case 'V':
            number = iso_week(tm, &year);
            if (code == 'G') { number = year; width = 4; }
            if (code == 'g') number = (year % 100 + 100) % 100;
            break;
        case 's': case 'z': case 'Z': {
            struct tm local;
            const struct tm *z = tm;
            if (!tm->tm_zone) {
                local = *tm;
                mktime(&local);
                if (!local.tm_zone) return 0;
                z = &local;
            }
            if (code == 's') {
                number = wall_seconds(z) - z->tm_gmtoff;
                width = 1;
            } else if (code == 'Z') text = z->tm_zone;
            else {
                long minutes = z->tm_gmtoff / 60;
                if (minutes < 0) minutes = -minutes;
                snprintf(buf, sizeof(buf), "%c%02ld%s%02ld", z->tm_gmtoff < 0 ? '-' : '+',
                         minutes / 60, modifier == ':' ? ":" : "", minutes % 60);
                text = buf;
            }
            break;
        }
        default:
            memcpy(buf, start, fmt - start);
            buf[fmt - start] = 0;
            text = buf;
        }
        if (sub) {
            if (!format_time(out, sub, tm)) return 0;
            continue;
        }
        if (!text) {
            int spaces = code == 'e' || code == 'k' || code == 'l';
            snprintf(buf, sizeof(buf), spaces ? "%*ld" : "%0*ld", width, number);
            text = buf;
        }
        size_t len = strlen(text);
        if (len > out->left) return 0;
        memcpy(out->next, text, len);
        out->next += len;
        out->left -= len;
    }
    return 1;
}

size_t strftime(char *s, size_t max, const char *format, const struct tm *tm) {
    if (!s || !format || !tm || !max) return 0;
    struct time_output out = {s, max - 1};
    if (!format_time(&out, format, tm)) {
        s[0] = 0;
        return 0;
    }
    *out.next = 0;
    return out.next - s;
}

double difftime(time_t time1, time_t time0) {
    return (double)(time1 - time0);
}
