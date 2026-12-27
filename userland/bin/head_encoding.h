#ifndef HEAD_ENCODING_H
#define HEAD_ENCODING_H

#include "grep_encoding.h"

struct decoder {
    Encoding encoding;
    size_t offset, pos, end;
    unsigned char data[4096];
    const char *error;
};

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return the source width, zero for a short read, or -1 for invalid input. */
static int decode_scalar(struct decoder *d, unsigned *scalar) {
    const unsigned char *p = d->data + d->pos;
    size_t len = d->end - d->pos;
    unsigned c = p[0];
    if (d->encoding == AUTO) {
        if (len == 1 && (c == 0xff || c == 0xfe)) return 0;
        if (c == 0xff && p[1] == 0xfe) d->encoding = UTF16LE;
        else if (c == 0xfe && p[1] == 0xff) d->encoding = UTF16BE;
        else d->encoding = UTF8;
    }
    if (d->encoding == WINDOWS1250 || d->encoding == ISO88592) {
        *scalar = legacy_scalar(d->encoding, c);
        return *scalar ? 1 : -1;
    }
    if (d->encoding == UTF16LE || d->encoding == UTF16BE) {
        if (len < 2) return 0;
        c = unit16(p, d->encoding);
        if ((!d->offset && c == 0xfffe) || (c >= 0xdc00 && c <= 0xdfff)) return -1;
        if (c >= 0xd800 && c <= 0xdbff) {
            if (len < 4) return 0;
            unsigned low = unit16(p + 2, d->encoding);
            if (low < 0xdc00 || low > 0xdfff) return -1;
            *scalar = 0x10000 + ((c - 0xd800) << 10) + (low - 0xdc00);
            return 4;
        }
        *scalar = c;
        return 2;
    }
    if (c < 128) {
        *scalar = c;
        return 1;
    }
    if (c < 0xc2 || c > 0xf4) return -1;
    int width = c < 0xe0 ? 2 : c < 0xf0 ? 3 : 4;
    c &= 0x7f >> width;
    for (int i = 1; i < width; i++) {
        if ((size_t)i >= len) return 0;
        if ((p[i] & 0xc0) != 0x80) return -1;
        c = (c << 6) | (p[i] & 63);
    }
    if ((width == 3 && c < 0x800) || (width == 4 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return -1;
    *scalar = c;
    return width;
}

#endif
