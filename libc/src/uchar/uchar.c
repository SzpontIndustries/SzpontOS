#include <uchar.h>
#include <errno.h>
#include <stdlib.h>

/* Positive counts belong to the UTF-8 decoder. Negative counts hold a
   UTF-16 code unit between calls without changing the mbstate_t ABI. */
enum { HIGH_PENDING = -1, LOW_PENDING = -2 };

size_t c16rtomb(char *s, char16_t c16, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!s) c16 = 0;
    if (ps->count == HIGH_PENDING) {
        unsigned int high = ps->value;
        *ps = (mbstate_t){0};
        if (c16 < 0xdc00 || c16 > 0xdfff) {
            errno = EILSEQ;
            return (size_t)-1;
        }
        wchar_t wc = 0x10000 + ((high - 0xd800) << 10) + (c16 - 0xdc00);
        return wcrtomb(s, wc, ps);
    }
    if (mbsinit(ps) && c16 >= 0xd800 && c16 <= 0xdbff && MB_CUR_MAX > 1) {
        *ps = (mbstate_t){HIGH_PENDING, c16};
        return 0;
    }
    return wcrtomb(s, c16, ps);
}

size_t mbrtoc16(char16_t *pc16, const char *s, size_t n, mbstate_t *ps) {
    static mbstate_t implicit;
    if (!ps) ps = &implicit;
    if (!s) pc16 = NULL;
    if (ps->count == LOW_PENDING) {
        if (pc16) *pc16 = ps->value;
        *ps = (mbstate_t){0};
        return (size_t)-3;
    }
    wchar_t wc = 0;
    size_t used = mbrtowc(&wc, s, n, ps);
    if (used == (size_t)-1 || used == (size_t)-2) return used;
    if (wc > 0xffff) {
        wc -= 0x10000;
        *ps = (mbstate_t){LOW_PENDING, 0xdc00 + (wc & 0x3ff)};
        wc = 0xd800 + (wc >> 10);
    }
    if (pc16) *pc16 = (char16_t)wc;
    return used;
}

size_t c32rtomb(char *s, char32_t c32, mbstate_t *ps) {
    static mbstate_t implicit;
    return wcrtomb(s, c32, ps ? ps : &implicit);
}

size_t mbrtoc32(char32_t *pc32, const char *s, size_t n, mbstate_t *ps) {
    static mbstate_t implicit;
    return mbrtowc(pc32, s, n, ps ? ps : &implicit);
}
