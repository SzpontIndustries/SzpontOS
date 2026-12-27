/* SzpontOS find: calendar operands and local day boundaries. */
#ifndef FIND_DATES_H
#define FIND_DATES_H

static bool date_pair(const char **cursor, int *value) {
    const char *p = *cursor;
    if (p[0] < '0' || p[0] > '9' || p[1] < '0' || p[1] > '9') return false;
    *value = (p[0] - '0') * 10 + (p[1] - '0');
    *cursor += 2;
    return true;
}

/* YYYY-MM-DD[Thh:mm[:ss[.fraction]]][Z|+hh:mm|-hh:mm] */
static bool parse_date(const char *p, struct timespec *result) {
    struct tm date = {.tm_isdst = -1};
    int century, year;
    if (!date_pair(&p, &century) || !date_pair(&p, &year) || *p++ != '-' ||
        !date_pair(&p, &date.tm_mon) || *p++ != '-' || !date_pair(&p, &date.tm_mday) ||
        (!century && !year)) return false;
    date.tm_year = century * 100 + year - 1900;
    --date.tm_mon;

    long nsec = 0;
    if (*p == 'T' || *p == 't' || *p == ' ') {
        ++p;
        if (!date_pair(&p, &date.tm_hour) || *p++ != ':' || !date_pair(&p, &date.tm_min))
            return false;
        if (*p == ':') {
            ++p;
            if (!date_pair(&p, &date.tm_sec)) return false;
            if (*p == '.' || *p == ',') {
                ++p;
                if (*p < '0' || *p > '9') return false;
                long place = 100000000;
                while (*p >= '0' && *p <= '9') {
                    if (!place) return false;
                    nsec += (*p++ - '0') * place;
                    place /= 10;
                }
            }
        }
    }

    bool local = !*p;
    int offset = 0;
    if (*p == 'Z' || *p == 'z') {
        ++p;
    } else if (*p == '+' || *p == '-') {
        int sign = *p++ == '-' ? -1 : 1;
        int hours, minutes;
        if (!date_pair(&p, &hours) || hours > 23) return false;
        if (*p == ':') ++p;
        if (!date_pair(&p, &minutes) || minutes > 59) return false;
        offset = sign * (hours * 3600 + minutes * 60);
    }
    if (*p) return false;

    /* Reject normalization of invalid calendar fields and skipped local times.
     * A return value of -1 is also a valid instant just before the epoch. */
    struct tm normalized = date;
    errno = 0;
    time_t stamp = local ? mktime(&normalized) : timegm(&normalized);
    if ((stamp == (time_t)-1 && errno) || normalized.tm_year != date.tm_year ||
        normalized.tm_mon != date.tm_mon || normalized.tm_mday != date.tm_mday ||
        normalized.tm_hour != date.tm_hour || normalized.tm_min != date.tm_min ||
        normalized.tm_sec != date.tm_sec) return false;
    *result = (struct timespec){stamp - offset, nsec};
    return true;
}

/* Encode the local calendar date on a uniform scale: consecutive dates are
 * one day apart even when the actual midnights are 23 or 25 hours apart. */
static time_t local_day(time_t stamp) {
    struct tm date;
    if (!localtime_r(&stamp, &date)) fatal("-daystart", strerror(errno));
    date.tm_hour = date.tm_min = date.tm_sec = 0;
    errno = 0;
    time_t day = timegm(&date);
    if (day == (time_t)-1 && errno) fatal("-daystart", strerror(errno));
    return day;
}

#endif
