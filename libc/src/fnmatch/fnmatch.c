/* SzpontOS libc - filename pattern matching */
#include <fnmatch.h>
#include <stdbool.h>
#include <string.h>
#include <wctype.h>

/* Filenames can contain arbitrary bytes. Keep malformed bytes distinct from
 * valid Unicode scalars, and never swallow a following wildcard or slash. */
static wint_t next_char(const char **cursor) {
    const unsigned char *s = (const unsigned char *)*cursor;
    unsigned lead = *s;
    if (!lead) return 0;
    ++*cursor;
    if (lead < 128) return lead;
    unsigned invalid = 0x110000 + lead;
    if (lead < 0xc2 || lead > 0xf4) return invalid;
    unsigned n = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    unsigned value = lead & (0x3f >> n);
    for (unsigned i = 1; i <= n; ++i) {
        if ((s[i] & 0xc0) != 0x80) return invalid;
        value = (value << 6) | (s[i] & 63);
    }
    if ((n == 2 && value < 0x800) || (n == 3 && value < 0x10000) ||
        (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff)
        return invalid;
    *cursor += n;
    return value;
}

static wint_t fold(wint_t c, int flags) {
    return (flags & FNM_CASEFOLD) && c <= 0x10ffff ? towlower(c) : c;
}

static wint_t literal(const char **p, int flags) {
    if (**p == '\\' && !(flags & FNM_NOESCAPE)) ++*p;
    return fold(next_char(p), flags);
}

/* Return NULL for an unmatched '[' so the caller can match it literally. */
static const char *bracket(const char *p, wint_t c, int flags, bool *matched) {
    bool negate = *p == '!' || *p == '^';
    if (negate) ++p;
    bool hit = false;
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
                if (type && c <= 0x10ffff && iswctype(c, type)) hit = true;
                p += n + 4;
                continue;
            }
        }
        wint_t lo = literal(&p, flags), hi = lo;
        if (*p == '-' && p[1] && p[1] != ']') {
            ++p;
            hi = literal(&p, flags);
        }
        if (lo <= key && key <= hi) hit = true;
    } while (*p != ']'); /* ']' is literal in the first position. */
    *matched = hit != negate;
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
                matched = literal(&p, flags) == fold(c, flags);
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
