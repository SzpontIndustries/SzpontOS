#ifndef TAIL_ENCODING_H
#define TAIL_ENCODING_H

#include "grep_encoding.h"

struct decoder {
    Encoding encoding;
    bool started;
    unsigned char pending[3];
    size_t retained;
};

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return the byte width, zero for an unfinished scalar, or -1 on bad input. */
static int decode_scalar(Encoding enc, const unsigned char *p, size_t len, unsigned *out) {
    unsigned c = p[0];
    if (enc == WINDOWS1250 || enc == ISO88592) {
        *out = legacy_scalar(enc, c);
        return *out ? 1 : -1;
    }
    if (enc == UTF16LE || enc == UTF16BE) {
        if (len < 2) return 0;
        c = unit16(p, enc);
        if (c >= 0xdc00 && c <= 0xdfff) return -1;
        if (c >= 0xd800 && c < 0xdc00) {
            if (len < 4) return 0;
            unsigned low = unit16(p + 2, enc);
            if (low < 0xdc00 || low > 0xdfff) return -1;
            *out = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            return 4;
        }
        *out = c;
        return 2;
    }
    if (c < 128) {
        *out = c;
        return 1;
    }
    if (c < 0xc2 || c > 0xf4) return -1;
    size_t width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    if (len >= 2 && ((c == 0xe0 && p[1] < 0xa0) || (c == 0xed && p[1] >= 0xa0) ||
                     (c == 0xf0 && p[1] < 0x90) || (c == 0xf4 && p[1] >= 0x90))) return -1;
    c &= 0x7f >> width;
    for (size_t i = 1; i < width; i++) {
        if (i >= len) return 0;
        if ((p[i] & 0xc0) != 0x80) return -1;
        c = (c << 6) | (p[i] & 63);
    }
    *out = c;
    return (int)width;
}

/* The caller prepends the retained prefix and reserves 3 * len output bytes. */
static int decode_block(struct decoder *d, const unsigned char *p, size_t len, char *out) {
    if (d->encoding == AUTO) {
        if (len == 1 && (p[0] == 0xff || p[0] == 0xfe)) {
            d->pending[0] = p[0];
            d->retained = 1;
            return 0;
        }
        if (p[0] == 0xff && p[1] == 0xfe) d->encoding = UTF16LE;
        else if (p[0] == 0xfe && p[1] == 0xff) d->encoding = UTF16BE;
        else d->encoding = UTF8;
    }
    int used = 0;
    while (len) {
        unsigned scalar;
        int width = decode_scalar(d->encoding, p, len, &scalar);
        if (!width) break;
        if (width < 0 || (!d->started && scalar == 0xfffe &&
                          (d->encoding == UTF16LE || d->encoding == UTF16BE))) return -1;
        if (d->started || scalar != 0xfeff) used += encode_utf8(out + used, scalar);
        d->started = true;
        p += width;
        len -= width;
    }
    d->retained = len;
    for (size_t i = 0; i < len; i++) d->pending[i] = p[i];
    return used;
}

#endif
