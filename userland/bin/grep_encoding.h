#ifndef GREP_ENCODING_H
#define GREP_ENCODING_H

#include <stdbool.h>
#include <stddef.h>
#include <strings.h>

typedef enum { AUTO, RAW, UTF8, UTF16LE, UTF16BE, WINDOWS1250, ISO88592 } Encoding;

static bool parse_encoding(const char *name, Encoding *encoding) {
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

static size_t encode_utf8(char *out, unsigned c) {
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

#endif
