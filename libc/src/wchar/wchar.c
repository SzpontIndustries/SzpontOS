/*
 * SzpontOS - Wide Character and Multibyte Functions
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <wchar.h>
#include <wctype.h>
#include <ctype.h>
#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <limits.h>

static int scalar(unsigned int c) {
    return c <= 0x10ffff && !(c >= 0xd800 && c <= 0xdfff);
}

static size_t invalid_sequence(mbstate_t *ps) {
    *ps = (mbstate_t){0};
    errno = EILSEQ;
    return (size_t)-1;
}

int mbsinit(const mbstate_t *ps) {
    return !ps || !ps->count;
}

size_t mbrtowc(wchar_t *pwc, const char *s, size_t n, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!s) {
        pwc = NULL;
        s = "";
        n = 1;
    }
    if (!n) return (size_t)-2;

    /* count is the number of missing bytes; value holds the payload so far. */
    size_t used = 0;
    int left = ps->count;
    unsigned int value = ps->value;
    if (!left) {
        unsigned char lead = s[used++];
        if (lead < 0x80) {
            if (pwc) *pwc = lead;
            return lead != 0;
        }
        if (lead < 0xc2 || lead > 0xf4) return invalid_sequence(ps);
        left = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
        value = lead & (0x3f >> left);
    }
    if (MB_CUR_MAX == 1 || left < 1 || left > 3) return invalid_sequence(ps);
    while (left) {
        if (used == n) {
            *ps = (mbstate_t){left, value};
            return (size_t)-2;
        }
        unsigned char c = s[used++];
        /* Reject impossible prefixes immediately. After two bytes of a
           four-byte sequence value is >= 16, distinct from E0 and ED. */
        if (c < 0x80 || c > 0xbf ||
            (left == 2 && value == 0 && c < 0xa0) ||
            (left == 2 && value == 13 && c >= 0xa0) ||
            (left == 3 && value == 0 && c < 0x90) ||
            (left == 3 && value == 4 && c >= 0x90))
            return invalid_sequence(ps);
        value = (value << 6) | (c & 0x3f);
        --left;
    }
    *ps = (mbstate_t){0};
    if (pwc) *pwc = value;
    return used;
}

size_t mbrlen(const char *s, size_t n, mbstate_t *ps) {
    static mbstate_t implicit;
    return mbrtowc(NULL, s, n, ps ? ps : &implicit);
}

size_t wcrtomb(char *s, wchar_t wc, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!s) {
        *ps = (mbstate_t){0};
        return 1;
    }
    if (!mbsinit(ps)) return invalid_sequence(ps);
    if (wc < 0x80) {
        *s = (char)wc;
        return 1;
    }
    if (MB_CUR_MAX == 1 || !scalar(wc)) return invalid_sequence(ps);
    size_t len = wc < 0x800 ? 2 : wc < 0x10000 ? 3 : 4;
    for (size_t i = len - 1; i; --i) {
        s[i] = (char)(0x80 | (wc & 0x3f));
        wc >>= 6;
    }
    s[0] = (char)((len == 2 ? 0xc0 : len == 3 ? 0xe0 : 0xf0) | wc);
    return len;
}

size_t mbsnrtowcs(wchar_t *dest, const char **src, size_t nms, size_t len, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!src || !*src) return 0;
    mbstate_t copy = *ps;
    if (!dest) ps = &copy;
    const char *s = *src;
    size_t count = 0;
    while (nms && (!dest || count < len)) {
        size_t n = mbrtowc(dest ? dest + count : NULL, s, nms, ps);
        if (n == (size_t)-1) {
            count = (size_t)-1;
            break;
        }
        if (n == (size_t)-2) {
            s += nms;
            break;
        }
        if (!n) {
            s = NULL;
            break;
        }
        s += n;
        nms -= n;
        ++count;
    }
    if (dest) *src = s;
    return count;
}

size_t wcsnrtombs(char *dest, const wchar_t **src, size_t nwc, size_t len, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!src || !*src) return 0;
    mbstate_t copy = *ps;
    if (!dest) ps = &copy;
    const wchar_t *s = *src;
    size_t count = 0;
    while (nwc && (!dest || count < len)) {
        char buf[MB_LEN_MAX];
        size_t n = wcrtomb(buf, *s, ps);
        if (n == (size_t)-1) {
            count = (size_t)-1;
            break;
        }
        if (dest) {
            if (n > len - count) break;
            memcpy(dest + count, buf, n);
        }
        if (!*s) {
            s = NULL;
            break;
        }
        count += n;
        ++s;
        --nwc;
    }
    if (dest) *src = s;
    return count;
}

size_t mbsrtowcs(wchar_t *dest, const char **src, size_t len, mbstate_t *ps) {
    static mbstate_t implicit;
    return mbsnrtowcs(dest, src, SIZE_MAX, len, ps ? ps : &implicit);
}

size_t wcsrtombs(char *dest, const wchar_t **src, size_t len, mbstate_t *ps) {
    static mbstate_t implicit;
    return wcsnrtombs(dest, src, SIZE_MAX, len, ps ? ps : &implicit);
}

int mbtowc(wchar_t *pwc, const char *s, size_t n) {
    mbstate_t state = {0};
    size_t used = mbrtowc(pwc, s, n, &state);
    if (used == (size_t)-2) {
        errno = EILSEQ;
        return -1;
    }
    return (int)used;
}

int mblen(const char *s, size_t n) {
    return mbtowc(NULL, s, n);
}

int wctomb(char *s, wchar_t wc) {
    mbstate_t state = {0};
    return s ? (int)wcrtomb(s, wc, &state) : 0;
}

size_t mbstowcs(wchar_t *dest, const char *src, size_t n) {
    mbstate_t state = {0};
    return mbsrtowcs(dest, &src, n, &state);
}

size_t wcstombs(char *dest, const wchar_t *src, size_t n) {
    mbstate_t state = {0};
    return wcsrtombs(dest, &src, n, &state);
}

/* The low two bits encode columns + 1, with zero reserved for nonprintables.
   Ranges partition Unicode: each starts immediately after the previous end. */
enum { U_WIDTH = 3, U_CONTROL = 4, U_ALPHA = 8, U_LOWER = 16, U_UPPER = 32 };
struct unicode_range {
    unsigned int last;
    unsigned short flags, mapping;
};
struct case_delta {
    int upper, lower;
};
#include "unicode.inc"

static struct unicode_range unicode_lookup(wint_t wc) {
    if (!scalar(wc) || (wc >= 128 && MB_CUR_MAX == 1))
        return (struct unicode_range){0};
    size_t lo = 0, hi = sizeof(unicode_ranges) / sizeof(unicode_ranges[0]) - 1;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        if (unicode_ranges[mid].last < wc)
            lo = mid + 1;
        else
            hi = mid;
    }
    return unicode_ranges[lo];
}

int wcwidth(wchar_t c) {
    if (!c) return 0;
    if (c < 128) return c >= 32 && c < 127 ? 1 : -1;
    return (unicode_lookup(c).flags & U_WIDTH) - 1;
}

int wcswidth(const wchar_t *pwcs, size_t n) {
    int width = 0;
    for (size_t i = 0; i < n && pwcs[i]; i++) {
        int w = wcwidth(pwcs[i]);
        if (w < 0)
            return -1;
        if (width > INT_MAX - w) {
            errno = EOVERFLOW;
            return -1;
        }
        width += w;
    }
    return width;
}

size_t wcslen(const wchar_t *s) {
    size_t len = 0;
    while (s && s[len])
        len++;
    return len;
}

wchar_t *wcscpy(wchar_t *dest, const wchar_t *src) {
    wchar_t *d = dest;
    while ((*d++ = *src++))
        ;
    return dest;
}

wchar_t *wcsncpy(wchar_t *dest, const wchar_t *src, size_t n) {
    size_t i;
    for (i = 0; i < n && src[i]; i++)
        dest[i] = src[i];
    for (; i < n; i++)
        dest[i] = 0;
    return dest;
}

wchar_t *wcscat(wchar_t *dest, const wchar_t *src) {
    wchar_t *d = dest;
    while (*d)
        d++;
    while ((*d++ = *src++))
        ;
    return dest;
}

wchar_t *wcsncat(wchar_t *dest, const wchar_t *src, size_t n) {
    wchar_t *d = dest;
    while (*d)
        d++;
    size_t i = 0;
    while (i < n && *src) {
        *d++ = *src++;
        i++;
    }
    *d = 0;
    return dest;
}

int wcscmp(const wchar_t *s1, const wchar_t *s2) {
    while (*s1 && (*s1 == *s2)) {
        s1++;
        s2++;
    }
    return *(const wint_t *)s1 - *(const wint_t *)s2;
}

int wcsncmp(const wchar_t *s1, const wchar_t *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i])
            return (int)(s1[i] - s2[i]);
        if (!s1[i])
            break;
    }
    return 0;
}

int wcscoll(const wchar_t *s1, const wchar_t *s2) {
    return wcscmp(s1, s2);
}

wchar_t *wcschr(const wchar_t *s, wchar_t c) {
    while (*s) {
        if (*s == c)
            return (wchar_t *)s;
        s++;
    }
    return (c == 0) ? (wchar_t *)s : NULL;
}

wchar_t *wcsrchr(const wchar_t *s, wchar_t c) {
    const wchar_t *last = NULL;
    while (*s) {
        if (*s == c)
            last = s;
        s++;
    }
    return (c == 0) ? (wchar_t *)s : (wchar_t *)last;
}

wchar_t *wcspbrk(const wchar_t *s, const wchar_t *accept) {
    while (*s) {
        if (wcschr(accept, *s))
            return (wchar_t *)s;
        s++;
    }
    return NULL;
}

wchar_t *wcsstr(const wchar_t *haystack, const wchar_t *needle) {
    if (!*needle)
        return (wchar_t *)haystack;
    for (; *haystack; haystack++) {
        if (*haystack == *needle) {
            const wchar_t *h = haystack, *n = needle;
            while (*h && *n && *h == *n) {
                h++;
                n++;
            }
            if (!*n)
                return (wchar_t *)haystack;
        }
    }
    return NULL;
}

int iswalnum(wint_t wc) {
    return iswalpha(wc) || iswdigit(wc);
}
int iswalpha(wint_t wc) {
    if (wc < 128) return isalpha((int)wc);
    return (unicode_lookup(wc).flags & U_ALPHA) != 0;
}
int iswblank(wint_t wc) {
    if (wc < 128) return wc == ' ' || wc == '\t';
    return MB_CUR_MAX > 1 && (wc == 0x1680 || (wc >= 0x2000 && wc <= 0x200a && wc != 0x2007) ||
                              wc == 0x205f || wc == 0x3000);
}
int iswcntrl(wint_t wc) {
    if (wc < 128) return wc < 32 || wc == 127;
    return (unicode_lookup(wc).flags & U_CONTROL) != 0;
}
int iswdigit(wint_t wc) {
    return (wc >= '0' && wc <= '9');
}
int iswgraph(wint_t wc) {
    return iswprint(wc) && !iswspace(wc);
}
int iswlower(wint_t wc) {
    if (wc < 128) return wc >= 'a' && wc <= 'z';
    return (unicode_lookup(wc).flags & U_LOWER) != 0;
}
int iswprint(wint_t wc) {
    if (wc < 128) return wc >= 32 && wc < 127;
    return (unicode_lookup(wc).flags & U_WIDTH) != 0;
}
int iswpunct(wint_t wc) {
    return iswgraph(wc) && !iswalnum(wc);
}
int iswspace(wint_t wc) {
    if (wc < 128) return isspace((int)wc);
    return iswblank(wc) || (MB_CUR_MAX > 1 && (wc == 0x2028 || wc == 0x2029));
}
int iswupper(wint_t wc) {
    if (wc < 128) return wc >= 'A' && wc <= 'Z';
    return (unicode_lookup(wc).flags & U_UPPER) != 0;
}
int iswxdigit(wint_t wc) {
    return (wc < 128) ? isxdigit((int)wc) : 0;
}

wint_t towlower(wint_t wc) {
    if (wc < 128) return (wc >= 'A' && wc <= 'Z') ? wc + ('a' - 'A') : wc;
    return wc + case_deltas[unicode_lookup(wc).mapping].lower;
}
wint_t towupper(wint_t wc) {
    if (wc < 128) return (wc >= 'a' && wc <= 'z') ? wc - ('a' - 'A') : wc;
    return wc + case_deltas[unicode_lookup(wc).mapping].upper;
}

wctype_t wctype(const char *property) {
    if (!strcmp(property, "alnum"))
        return 1;
    if (!strcmp(property, "alpha"))
        return 2;
    if (!strcmp(property, "blank"))
        return 3;
    if (!strcmp(property, "cntrl"))
        return 4;
    if (!strcmp(property, "digit"))
        return 5;
    if (!strcmp(property, "graph"))
        return 6;
    if (!strcmp(property, "lower"))
        return 7;
    if (!strcmp(property, "print"))
        return 8;
    if (!strcmp(property, "punct"))
        return 9;
    if (!strcmp(property, "space"))
        return 10;
    if (!strcmp(property, "upper"))
        return 11;
    if (!strcmp(property, "xdigit"))
        return 12;
    return 0;
}

int iswctype(wint_t wc, wctype_t desc) {
    switch (desc) {
    case 1:
        return iswalnum(wc);
    case 2:
        return iswalpha(wc);
    case 3:
        return iswblank(wc);
    case 4:
        return iswcntrl(wc);
    case 5:
        return iswdigit(wc);
    case 6:
        return iswgraph(wc);
    case 7:
        return iswlower(wc);
    case 8:
        return iswprint(wc);
    case 9:
        return iswpunct(wc);
    case 10:
        return iswspace(wc);
    case 11:
        return iswupper(wc);
    case 12:
        return iswxdigit(wc);
    default:
        return 0;
    }
}

wctrans_t wctrans(const char *property) {
    if (!property) return 0;
    if (!strcmp(property, "tolower")) return (wctrans_t)1;
    if (!strcmp(property, "toupper")) return (wctrans_t)2;
    return 0;
}

wint_t towctrans(wint_t wc, wctrans_t desc) {
    if ((uintptr_t)desc == 1) return towlower(wc);
    if ((uintptr_t)desc == 2) return towupper(wc);
    return wc;
}

wchar_t *wmemcpy(wchar_t *dest, const wchar_t *src, size_t n) {
    return (wchar_t *)memcpy(dest, src, n * sizeof(wchar_t));
}

wchar_t *wmemmove(wchar_t *dest, const wchar_t *src, size_t n) {
    return (wchar_t *)memmove(dest, src, n * sizeof(wchar_t));
}

wchar_t *wmemset(wchar_t *s, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        s[i] = c;
    }
    return s;
}

int wmemcmp(const wchar_t *s1, const wchar_t *s2, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s1[i] != s2[i]) {
            return (s1[i] > s2[i]) ? 1 : -1;
        }
    }
    return 0;
}

wchar_t *wmemchr(const wchar_t *s, wchar_t c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        if (s[i] == c)
            return (wchar_t *)(s + i);
    }
    return NULL;
}

long long wcstoll(const wchar_t *nptr, wchar_t **endptr, int base) {
    const wchar_t *s = nptr;
    while (iswspace(*s)) s++;
    int sign = 1;
    if (*s == L'-') {
        sign = -1;
        s++;
    } else if (*s == L'+') {
        s++;
    }
    if (base == 0) {
        if (*s == L'0') {
            if (s[1] == L'x' || s[1] == L'X') {
                base = 16;
                s += 2;
            } else {
                base = 8;
                s++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        s += 2;
    }
    long long acc = 0;
    const wchar_t *start = s;
    while (*s) {
        int val = -1;
        if (*s >= L'0' && *s <= L'9') val = *s - L'0';
        else if (*s >= L'a' && *s <= L'z') val = *s - L'a' + 10;
        else if (*s >= L'A' && *s <= L'Z') val = *s - L'A' + 10;
        if (val < 0 || val >= base) break;
        acc = acc * base + val;
        s++;
    }
    if (endptr) *endptr = (wchar_t *)((s == start) ? nptr : s);
    return sign * acc;
}

unsigned long long wcstoull(const wchar_t *nptr, wchar_t **endptr, int base) {
    const wchar_t *s = nptr;
    while (iswspace(*s)) s++;
    if (*s == L'+') s++;
    if (base == 0) {
        if (*s == L'0') {
            if (s[1] == L'x' || s[1] == L'X') {
                base = 16;
                s += 2;
            } else {
                base = 8;
                s++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && s[0] == L'0' && (s[1] == L'x' || s[1] == L'X')) {
        s += 2;
    }
    unsigned long long acc = 0;
    const wchar_t *start = s;
    while (*s) {
        int val = -1;
        if (*s >= L'0' && *s <= L'9') val = *s - L'0';
        else if (*s >= L'a' && *s <= L'z') val = *s - L'a' + 10;
        else if (*s >= L'A' && *s <= L'Z') val = *s - L'A' + 10;
        if (val < 0 || val >= base) break;
        acc = acc * base + val;
        s++;
    }
    if (endptr) *endptr = (wchar_t *)((s == start) ? nptr : s);
    return acc;
}

long wcstol(const wchar_t *nptr, wchar_t **endptr, int base) {
    return (long)wcstoll(nptr, endptr, base);
}

unsigned long wcstoul(const wchar_t *nptr, wchar_t **endptr, int base) {
    return (unsigned long)wcstoull(nptr, endptr, base);
}

extern double strtod(const char *nptr, char **endptr);

double wcstod(const wchar_t *nptr, wchar_t **endptr) {
    char buf[128];
    size_t i = 0;
    const wchar_t *s = nptr;
    while (iswspace(*s)) s++;
    while (*s && i < sizeof(buf) - 1) {
        if (*s > 127) break;
        buf[i++] = (char)*s++;
    }
    buf[i] = '\0';
    char *c_end = NULL;
    double val = strtod(buf, &c_end);
    if (endptr) {
        *endptr = (wchar_t *)(nptr + (c_end ? (c_end - buf) : 0));
    }
    return val;
}

float wcstof(const wchar_t *nptr, wchar_t **endptr) {
    return (float)wcstod(nptr, endptr);
}

long double wcstold(const wchar_t *nptr, wchar_t **endptr) {
    return (long double)wcstod(nptr, endptr);
}

wint_t btowc(int c) {
    return (unsigned)c < 128 ? (wint_t)c : WEOF;
}

int wctob(wint_t c) {
    if (c == WEOF || c > 127) return EOF;
    return (int)c;
}

wint_t fgetwc(FILE *stream) {
    mbstate_t state = {0};
    for (;;) {
        int c = fgetc(stream);
        if (c == EOF) {
            if (mbsinit(&state) || ferror(stream)) return WEOF;
            errno = EILSEQ;
            stream->error = 1;
            return WEOF;
        }
        char byte = (char)c;
        wchar_t wc;
        size_t used = mbrtowc(&wc, &byte, 1, &state);
        if (used == (size_t)-2) continue;
        if (used == (size_t)-1) {
            stream->error = 1;
            return WEOF;
        }
        return wc;
    }
}

wchar_t *fgetws(wchar_t *ws, int n, FILE *stream) {
    if (!ws || n <= 0) return NULL;
    int i = 0;
    while (i < n - 1) {
        wint_t wc = fgetwc(stream);
        if (wc == WEOF) break;
        ws[i++] = (wchar_t)wc;
        if (wc == L'\n') break;
    }
    if (i == 0) return NULL;
    ws[i] = L'\0';
    return ws;
}

wint_t fputwc(wchar_t wc, FILE *stream) {
    if (!stream) return WEOF;
    char bytes[MB_LEN_MAX];
    mbstate_t state = {0};
    size_t len = wcrtomb(bytes, wc, &state);
    if (len == (size_t)-1) {
        stream->error = 1;
        return WEOF;
    }
    return fwrite(bytes, 1, len, stream) == len ? wc : WEOF;
}

int fputws(const wchar_t *ws, FILE *stream) {
    if (!ws) return -1;
    while (*ws) {
        if (fputwc(*ws++, stream) == WEOF) return -1;
    }
    return 0;
}

int fwide(FILE *stream, int mode) {
    (void)stream;
    return mode;
}

wint_t getwc(FILE *stream) {
    return fgetwc(stream);
}

wint_t getwchar(void) {
    return fgetwc(stdin);
}

wint_t putwc(wchar_t wc, FILE *stream) {
    return fputwc(wc, stream);
}

wint_t putwchar(wchar_t wc) {
    return fputwc(wc, stdout);
}

wint_t ungetwc(wint_t wc, FILE *stream) {
    if (!stream || wc == WEOF) return WEOF;
    char bytes[MB_LEN_MAX];
    mbstate_t state = {0};
    size_t len = wcrtomb(bytes, wc, &state);
    if (len > sizeof(stream->unget) - stream->has_unget) return WEOF;
    while (len) ungetc((unsigned char)bytes[--len], stream);
    return wc;
}

int fwprintf(FILE *stream, const wchar_t *format, ...) {
    (void)stream; (void)format;
    return 0;
}

int fwscanf(FILE *stream, const wchar_t *format, ...) {
    (void)stream; (void)format;
    return 0;
}

int swprintf(wchar_t *ws, size_t n, const wchar_t *format, ...) {
    (void)ws; (void)n; (void)format;
    return 0;
}

int swscanf(const wchar_t *ws, const wchar_t *format, ...) {
    (void)ws; (void)format;
    return 0;
}

int vfwprintf(FILE *stream, const wchar_t *format, va_list arg) {
    (void)stream; (void)format; (void)arg;
    return 0;
}

int vswprintf(wchar_t *ws, size_t n, const wchar_t *format, va_list arg) {
    (void)ws; (void)n; (void)format; (void)arg;
    return 0;
}

int vwprintf(const wchar_t *format, va_list arg) {
    (void)format; (void)arg;
    return 0;
}

int wprintf(const wchar_t *format, ...) {
    (void)format;
    return 0;
}

int wscanf(const wchar_t *format, ...) {
    (void)format;
    return 0;
}

size_t wcscspn(const wchar_t *s1, const wchar_t *s2) {
    size_t count = 0;
    while (*s1) {
        if (wcschr(s2, *s1)) return count;
        s1++;
        count++;
    }
    return count;
}

size_t wcsspn(const wchar_t *s1, const wchar_t *s2) {
    size_t count = 0;
    while (*s1) {
        if (!wcschr(s2, *s1)) return count;
        s1++;
        count++;
    }
    return count;
}

wchar_t *wcstok(wchar_t *ws1, const wchar_t *ws2, wchar_t **ptr) {
    if (!ws1) ws1 = *ptr;
    if (!ws1) return NULL;
    ws1 += wcsspn(ws1, ws2);
    if (!*ws1) {
        *ptr = NULL;
        return NULL;
    }
    wchar_t *token_end = ws1 + wcscspn(ws1, ws2);
    if (*token_end) {
        *token_end = L'\0';
        *ptr = token_end + 1;
    } else {
        *ptr = NULL;
    }
    return ws1;
}

size_t wcsxfrm(wchar_t *ws1, const wchar_t *ws2, size_t n) {
    size_t len = wcslen(ws2);
    if (len < n) wcscpy(ws1, ws2);
    return len;
}

size_t wcsftime(wchar_t *wcs, size_t maxsize, const wchar_t *format, const struct tm *timeptr) {
    (void)format; (void)timeptr;
    if (maxsize > 0 && wcs) *wcs = L'\0';
    return 0;
}
