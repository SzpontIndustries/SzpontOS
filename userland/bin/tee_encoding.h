/* (C) Copyright by Szpont Industries. All rights reserved. */
#ifndef TEE_ENCODING_H
#define TEE_ENCODING_H

#include <stdio.h>
/* The shared encoding header also defines editor-only grapheme helpers. */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-function"
#include "grep_encoding.h"
#pragma GCC diagnostic pop

typedef struct {
    Encoding encoding;
    size_t offset, start;
    unsigned scalar, minimum, remaining;
} Encoder;

static void put_unit(char *dst, Encoding enc, unsigned unit) {
    unsigned low = enc == UTF16LE ? 0 : 1;
    dst[low] = unit & 255;
    dst[1 - low] = unit >> 8;
}

static size_t put_scalar(char *dst, Encoding enc, unsigned c) {
    if (enc == UTF8) return encode_utf8(dst, c);
    if (enc == UTF16LE || enc == UTF16BE) {
        if (c < 0x10000) {
            put_unit(dst, enc, c);
            return 2;
        }
        c -= 0x10000;
        put_unit(dst, enc, 0xd800 + (c >> 10));
        put_unit(dst + 2, enc, 0xdc00 + (c & 1023));
        return 4;
    }

    /* Invert cat's table, including its restrictions on ASCII controls.
     * Zero is the table's undefined marker, never a match for U+0000. */
    if (!c) return 0;
    unsigned byte = c < 128 ? c : 128;
    while (byte < 256 && legacy_scalar(enc, byte) != c) ++byte;
    if (byte == 256) return 0;
    dst[0] = byte;
    return 1;
}

/* Reserve twice the input size plus four bytes for a scalar spanning reads.
 * The first call may be at EOF: even empty UTF-16 files carry a signature. */
static bool encode_chunk(Encoder *e, const char *src, size_t len, char *dst, size_t *used) {
    *used = 0;
    if (!e->offset && (e->encoding == UTF16LE || e->encoding == UTF16BE))
        *used = put_scalar(dst, e->encoding, 0xfeff);
    if (!len && e->remaining) goto invalid;
    for (size_t i = 0; i < len; ++i, ++e->offset) {
        unsigned b = (unsigned char)src[i];
        if (!e->remaining) {
            e->start = e->offset;
            if (b >= 128) {
                if (b < 0xc2 || b > 0xf4) goto invalid;
                e->remaining = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
                e->minimum = b < 0xe0 ? 0x80 : b < 0xf0 ? 0x800 : 0x10000;
                e->scalar = b & (0x3f >> e->remaining);
                continue;
            }
            e->scalar = b;
        } else {
            if ((b & 0xc0) != 0x80) goto invalid;
            e->scalar = (e->scalar << 6) | (b & 63);
            if (--e->remaining) continue;
            if (e->scalar < e->minimum || e->scalar > 0x10ffff ||
                (e->scalar >= 0xd800 && e->scalar <= 0xdfff)) goto invalid;
        }
        if (!e->start && e->scalar == 0xfeff && e->encoding != UTF8) continue;
        size_t n = put_scalar(dst + *used, e->encoding, e->scalar);
        if (!n) {
            fprintf(stderr, "tee: stdin: unrepresentable U+%04X at byte offset %zu; not published\n",
                    e->scalar, e->start);
            return false;
        }
        *used += n;
    }
    return true;

invalid:
    fprintf(stderr, "tee: stdin: invalid UTF-8 at byte offset %zu; not published\n", e->start);
    return false;
}

#endif
