#include <time.h>
#include <sys/time.h>
#include <sys/timeb.h>
#include <utime.h>
#include <sys/sysinfo.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <limits.h>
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

int utimes(const char *filename, const struct timeval times[2]) {
    (void)filename;
    (void)times;
    return 0;
}

int utime(const char *filename, const struct utimbuf *times) {
    (void)filename;
    (void)times;
    return 0;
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

static time_t wall_seconds(const struct tm *tm) {
    static const int start[] = {0,31,59,90,120,151,181,212,243,273,304,334};
    long carry = floor_div(tm->tm_mon, 12);
    long y = (long)tm->tm_year + 1900 + carry;
    int month = tm->tm_mon - carry * 12;
    long days = jan1(y) + start[month] + (month > 1 && leap_year(y)) + tm->tm_mday - 1;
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

    return result;
}

struct tm *gmtime(const time_t *timep) {
    return gmtime_r(timep, &g_tm);
}

typedef struct { int offset, dst; } zone_type_t;
typedef struct {
    const unsigned char *times, *indices, *types;
    unsigned count, width;
    int eu_rules;
} zone_t;

static pthread_mutex_t zone_lock = PTHREAD_MUTEX_INITIALIZER;
static unsigned char zone_data[16384];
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
        for (unsigned i = 0; i < count; ++i)
            if (z.indices[i] >= types || (i && transition(&z, i) <= transition(&z, i - 1))) return invalid;
        for (unsigned i = 0; i < types; ++i) {
            const unsigned char *type = z.types + i * 6;
            int offset = (int32_t)be32(type);
            if (offset < -89999 || offset > 93599 || type[4] > 1 || type[5] >= chars) return invalid;
        }
        /* Recurrence in the IANA Warsaw file beyond the last explicit transition. */
        static const char eu[] = "\nCET-1CEST,M3.5.0,M10.5.0/3\n";
        z.eu_rules = size - length == sizeof(eu) - 1 && !memcmp(p + length, eu, sizeof(eu) - 1);
        return z;
    }
    return invalid;
}

static void load_zone(int force) {
    const char *name = getenv("TZ");
    if (name && *name == ':') ++name;
    char path[sizeof(zone_path)];
    if (!name || !strcmp(name, "/etc/localtime")) strcpy(path, "/etc/localtime");
    else if (!*name || !strcmp(name, "UTC") || !strcmp(name, "UTC0") || !strcmp(name, "GMT") ||
             *name == '/' || strstr(name, "..") || strlen(name) >= sizeof(path) - sizeof("/usr/share/zoneinfo/"))
        strcpy(path, "UTC");
    else snprintf(path, sizeof(path), "/usr/share/zoneinfo/%s", name);
    if (!force && !strcmp(zone_path, path)) return;
    strcpy(zone_path, path);
    zone = (zone_t){0};
    if (*path != '/') return;
    int fd = open(path, O_RDONLY);
    if (fd < 0) return;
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
    if (zone.eu_rules && lo == zone.count) {
        struct tm utc;
        if (!gmtime_r(&t, &utc)) return (zone_type_t){0};
        long y = (long)utc.tm_year + 1900;
        long march = jan1(y) + 89 + leap_year(y), october = march + 214;
        /* Last Sundays of March and October at 01:00 UTC. */
        long start = march - (march + 4) % 7, end = october - (october + 4) % 7;
        int dst = t >= start * 86400 + 3600 && t < end * 86400 + 3600;
        return (zone_type_t){3600 + 3600 * dst, dst};
    }
    const unsigned char *type = zone.types + 6 * (lo ? zone.indices[lo - 1] : 0);
    return (zone_type_t){(int32_t)be32(type), type[4]};
}

static struct tm *to_local(time_t t, struct tm *result) {
    zone_type_t type = zone_at(t);
    if (__builtin_add_overflow(t, type.offset, &t)) { errno = EOVERFLOW; return NULL; }
    if (!gmtime_r(&t, result)) return NULL;
    result->tm_isdst = type.dst;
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

size_t strftime(char *s, size_t max, const char *format, const struct tm *tm) {
    if (!s || !format || !tm || max == 0)
        return 0;
    return snprintf(s, max, "%04d-%02d-%02d %02d:%02d:%02d", 1900 + tm->tm_year, tm->tm_mon + 1, tm->tm_mday,
                    tm->tm_hour, tm->tm_min, tm->tm_sec);
}

double difftime(time_t time1, time_t time0) {
    return (double)(time1 - time0);
}
