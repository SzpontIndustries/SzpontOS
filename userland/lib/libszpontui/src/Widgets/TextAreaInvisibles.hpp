#pragma once

#include <SzpontUI/Core/String.hpp>

namespace SzpontUI::TextAreaInvisibles {

enum class Kind { Text, Space, Tab, LineEnd, NoBreak, UnicodeSpace, Control, Format };

inline Kind classify(uint32_t cp) {
    if (cp == ' ') return Kind::Space;
    if (cp == '\t') return Kind::Tab;
    if (cp == '\n') return Kind::LineEnd;
    if (cp < 0x20 || (cp >= 0x7f && cp <= 0x9f) || cp == 0x2028 || cp == 0x2029)
        return Kind::Control;
    if (cp == 0xa0 || cp == 0x2007 || cp == 0x202f) return Kind::NoBreak;
    if (cp == 0x1680 || (cp >= 0x2000 && cp <= 0x200a) || cp == 0x205f || cp == 0x3000)
        return Kind::UnicodeSpace;
    // Soft hyphen, default-ignorable format/variation characters, and the
    // interlinear annotation controls. Ordinary accents are visible text.
    if (cp == 0xad || cp == 0x34f || cp == 0x61c || (cp >= 0x115f && cp <= 0x1160) ||
        (cp >= 0x17b4 && cp <= 0x17b5) || (cp >= 0x180b && cp <= 0x180f) ||
        (cp >= 0x200b && cp <= 0x200f) || (cp >= 0x202a && cp <= 0x202e) ||
        (cp >= 0x2060 && cp <= 0x206f) || cp == 0x3164 || (cp >= 0xfe00 && cp <= 0xfe0f) ||
        cp == 0xfeff || cp == 0xffa0 || (cp >= 0xfff0 && cp <= 0xfffb) ||
        (cp >= 0x1bca0 && cp <= 0x1bca3) || (cp >= 0x1d173 && cp <= 0x1d17a) ||
        (cp >= 0xe0000 && cp <= 0xe0fff)) return Kind::Format;
    return Kind::Text;
}

inline bool problem(Kind kind) {
    return kind != Kind::Text && kind != Kind::Space && kind != Kind::LineEnd;
}

} // namespace SzpontUI::TextAreaInvisibles
