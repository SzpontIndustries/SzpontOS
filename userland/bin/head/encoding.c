#include "encoding.h"
#include <limits.h>
#include <string.h>
#include <strings.h>

bool parse_encoding(const char *name, Encoding *encoding) {
    static const struct { const char *name; Encoding encoding; } names[] = {
        {"auto", AUTO}, {"utf-8", UTF8}, {"utf8", UTF8},
        {"utf-16le", UTF16LE}, {"utf16le", UTF16LE},
        {"utf-16be", UTF16BE}, {"utf16be", UTF16BE},
        {"windows-1250", WINDOWS1250}, {"cp1250", WINDOWS1250},
        {"iso-8859-2", ISO88592}, {"iso8859-2", ISO88592}, {"latin2", ISO88592}
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!strcasecmp(name, names[i].name)) {
            *encoding = names[i].encoding;
            return true;
        }
    }
    return false;
}

/* Same printable repertoire as SzpontDesktop::LegacyText::CodePage.
 * Zero marks undefined bytes and controls rejected by SzpontEdit. */
static unsigned legacy_scalar(Encoding encoding, unsigned byte) {
    static const unsigned windows[] = U"€\0‚\0„…†‡\0‰Š‹ŚŤŽŹ\0‘’“”•–—\0™š›śťžź"
                                      U"\u00a0ˇ˘Ł¤Ą¦§¨©Ş«¬\u00ad®Ż°±˛ł´µ¶·¸ąş»Ľ˝ľż";
    static const unsigned iso[] = U"\u00a0Ą˘Ł¤ĽŚ§¨ŠŞŤŹ\u00adŽŻ°ą˛ł´ľśˇ¸šşťź˝žż";
    static const unsigned common[] = U"ŔÁÂĂÄĹĆÇČÉĘËĚÍÎĎĐŃŇÓÔŐÖ×ŘŮÚŰÜÝŢß"
                                     U"ŕáâăäĺćçčéęëěíîďđńňóôőö÷řůúűüýţ˙";
    if (byte < 128) return (byte >= 32 && byte < 127) || byte == '\t' || byte == '\n' ||
                           byte == '\r' || byte == '\f' ? byte : 0;
    if (byte >= 192) return common[byte - 192];
    if (encoding == WINDOWS1250) return windows[byte - 128];
    return byte < 160 ? 0 : iso[byte - 160];
}

size_t encode_utf8(char *out, unsigned c) {
    if (c < 128) {
        out[0] = c;
        return 1;
    }
    size_t n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (size_t i = n - 1; i; --i) {
        out[i] = 0x80 | (c & 63);
        c >>= 6;
    }
    out[0] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | c;
    return n;
}

static unsigned unit16(const unsigned char *p, Encoding enc) {
    return enc == UTF16LE ? p[0] | (p[1] << 8) : (p[0] << 8) | p[1];
}

/* Return the source width, zero for a short read, or -1 for invalid input. */
int decode_scalar(struct decoder *d, unsigned *scalar) {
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

/* Keep the original bytes for lookup. Only the label is terminal text. */
const char *safe_name(const char *path) {
    static char label[4 * PATH_MAX + 4];
    static const char hex[] = "0123456789abcdef";
    struct decoder text = {.encoding = UTF8};
    text.end = strnlen(path, sizeof(text.data));
    memcpy(text.data, path, text.end);
    char *out = label;
    while (text.pos < text.end) {
        unsigned c;
        int width = decode_scalar(&text, &c);
        if (width > 0 && c >= 32 && !(c >= 127 && c <= 159) && c != '\\' &&
            !(c >= 0x2028 && c <= 0x202e) && !(c >= 0x2066 && c <= 0x2069)) {
            memcpy(out, path + text.pos, width);
            out += width;
            text.pos += width;
            continue;
        }
        unsigned b = text.data[text.pos++];
        *out++ = '\\';
        if (b == '\n') *out++ = 'n';
        else if (b == '\r') *out++ = 'r';
        else if (b == '\t') *out++ = 't';
        else if (b == '\\') *out++ = '\\';
        else {
            *out++ = 'x';
            *out++ = hex[b >> 4];
            *out++ = hex[b & 15];
        }
    }
    strcpy(out, path[text.end] ? "..." : "");
    return label;
}
