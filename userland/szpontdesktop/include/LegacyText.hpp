#pragma once

namespace SzpontDesktop::LegacyText {

// Zero denotes an undefined byte or a scalar unsuitable for a text document.
class CodePage {
    char32_t scalar[128]{};
    unsigned char reverse[0x2123]{};

    static constexpr bool printable(unsigned c) {
        return c == '\t' || c == '\n' || c == '\r' || c == '\f' ||
               (c >= 32 && (c < 127 || c >= 160));
    }

public:
    constexpr explicit CodePage(bool windows) {
        constexpr char32_t cp[] = U"€\0‚\0„…†‡\0‰Š‹ŚŤŽŹ\0‘’“”•–—\0™š›śťžź"
                                  U"\u00a0ˇ˘Ł¤Ą¦§¨©Ş«¬\u00ad®Ż°±˛ł´µ¶·¸ąş»Ľ˝ľż";
        constexpr char32_t iso[] = U"\u00a0Ą˘Ł¤ĽŚ§¨ŠŞŤŹ\u00adŽŻ°ą˛ł´ľśˇ¸šşťź˝žż";
        constexpr char32_t common[] = U"ŔÁÂĂÄĹĆÇČÉĘËĚÍÎĎĐŃŇÓÔŐÖ×ŘŮÚŰÜÝŢß"
                                      U"ŕáâăäĺćçčéęëěíîďđńňóôőö÷řůúűüýţ˙";
        static_assert(sizeof(cp) == 65 * sizeof(char32_t) && sizeof(common) == sizeof(cp) &&
                      sizeof(iso) == 33 * sizeof(char32_t));
        for (unsigned i = 0; i < 128; ++i) {
            // ISO bytes 80..9F are C1 controls, not printable Windows symbols.
            scalar[i] = i >= 64 ? common[i - 64] : windows ? cp[i] : i < 32 ? 0 : iso[i - 32];
            if (scalar[i]) reverse[scalar[i]] = i + 128;
        }
    }

    constexpr char32_t decode(unsigned char byte) const {
        if (byte < 128) return printable(byte) ? byte : 0;
        return scalar[byte - 128];
    }

    constexpr unsigned char encode(unsigned c) const {
        if (c < 128) return printable(c) ? c : 0;
        return c < sizeof(reverse) ? reverse[c] : 0;
    }
};

inline constexpr CodePage windows1250(true), iso88592(false);

} // namespace SzpontDesktop::LegacyText
