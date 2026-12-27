/* SzpontOS libc - filename pattern matching */
#include <errno.h>
#include <fnmatch.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <wctype.h>

/* Filenames can contain arbitrary bytes. Keep malformed bytes distinct from
 * valid Unicode scalars, and never swallow a following wildcard or slash. */
static wint_t next_char(const char **cursor) {
    unsigned char lead = **cursor;
    if (!lead) return 0;
    if (lead < 128) {
        ++*cursor;
        return lead;
    }

    size_t width = MB_CUR_MAX;
    if (width > 1) {
        mbstate_t state = {0};
        wchar_t wc;
        int saved_errno = errno;
        size_t used = mbrtowc(&wc, *cursor, width, &state);
        if (used > 0 && used <= width) {
            *cursor += used;
            return wc;
        }
        errno = saved_errno;
    }
    ++*cursor;
    return 0x110000 + lead;
}

static wint_t fold(wint_t c, int flags) {
    return (flags & FNM_CASEFOLD) && c <= 0x10ffff ? towlower(c) : c;
}

static wint_t literal(const char **p, int flags) {
    if (**p == '\\' && !(flags & FNM_NOESCAPE)) ++*p;
    return next_char(p);
}

/* Folding the endpoints would lose punctuation in ranges such as [A-z]. */
static bool in_range(wint_t c, wint_t lo, wint_t hi, int flags) {
    if (lo <= c && c <= hi) return true;
    if (!(flags & FNM_CASEFOLD) || c > 0x10ffff) return false;
    wint_t lower = towlower(c), upper = towupper(c);
    return (lo <= lower && lower <= hi) || (lo <= upper && upper <= hi);
}

/* Return NULL for an unmatched '[' so the caller can match it literally. */
static const char *bracket(const char *p, wint_t c, int flags, bool *matched) {
    bool negate = *p == '!' || *p == '^';
    if (negate) ++p;
    bool hit = false, valid = true;
    wint_t key = fold(c, flags);
    do {
        if (!*p) return NULL;
        if (p[0] == '[' && p[1] == ':') {
            char name[16];
            size_t n = 0;
            while (n < sizeof(name) - 1 && p[2+n] >= 'a' && p[2+n] <= 'z') ++n;
            if (p[2+n] == ':' && p[3+n] == ']') {
                memcpy(name, p + 2, n);
                name[n] = 0;
                wctype_t type = wctype(name);
                if (!type) valid = false;
                else if (c <= 0x10ffff && iswctype(c, type)) hit = true;
                p += n + 4;
                continue;
            }
        }
        wint_t lo = literal(&p, flags);
        if (*p == '-' && p[1] && p[1] != ']') {
            ++p;
            wint_t hi = literal(&p, flags);
            if (in_range(c, lo, hi, flags)) hit = true;
        } else if (fold(lo, flags) == key) hit = true;
    } while (*p != ']'); /* ']' is literal in the first position. */
    *matched = valid && (hit != negate);
    return p + 1;
}

int fnmatch(const char *pattern, const char *string, int flags) {
    if (!pattern || !string) return FNM_NOMATCH;
    const char *p = pattern, *s = string, *star = NULL, *retry = NULL;
    bool pathname = flags & FNM_PATHNAME;
    for (;;) {
        if (!*p && (!*s || ((flags & FNM_LEADING_DIR) && *s == '/'))) return 0;
        bool dot = (flags & FNM_PERIOD) && *s == '.' &&
                   (s == string || (pathname && s[-1] == '/'));
        if (*p == '*' && !dot) {
            while (*p == '*') ++p;
            star = p;
            retry = s;
            continue;
        }
        if (*p && *s) {
            const char *next = s;
            wint_t c = next_char(&next);
            bool separator = pathname && c == '/';
            bool matched = false;
            if (*p == '?') {
                matched = !dot && !separator;
                ++p;
            } else if (*p == '[') {
                const char *end = bracket(p + 1, c, flags, &matched);
                if (!end) matched = c == '[';
                p = end ? end : p + 1;
                if (dot || separator) matched = false;
            } else {
                matched = fold(literal(&p, flags), flags) == fold(c, flags);
            }
            if (matched) {
                if (separator) star = NULL;
                s = next;
                continue;
            }
        }
        /* Only the latest star can need more input: earlier stars already
         * left the longest possible suffix for it. Never retry across '/'. */
        if (!star || !*retry || (pathname && *retry == '/')) return FNM_NOMATCH;
        next_char(&retry);
        s = retry;
        p = star;
    }
}

int rpl_fnmatch(const char *pattern, const char *string, int flags) {
    return fnmatch(pattern, string, flags);
}
