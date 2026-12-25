#pragma once

#include <cstddef>
#include <string>
#include <string_view>

namespace SzpontUI::Utf8 {

inline std::string encode(unsigned cp) {
    if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff)) cp = 0xfffd;
    if (cp < 0x80) return std::string(1, static_cast<char>(cp));
    std::string out;
    if (cp < 0x800) out += static_cast<char>(0xc0 | (cp >> 6));
    else {
        if (cp < 0x10000) out += static_cast<char>(0xe0 | (cp >> 12));
        else {
            out += static_cast<char>(0xf0 | (cp >> 18));
            out += static_cast<char>(0x80 | ((cp >> 12) & 63));
        }
        out += static_cast<char>(0x80 | ((cp >> 6) & 63));
    }
    out += static_cast<char>(0x80 | (cp & 63));
    return out;
}

inline bool continuation(unsigned char value) { return (value & 0xc0) == 0x80; }

inline size_t next(std::string_view text, size_t position) {
    if (position < text.size()) {
        ++position;
        while (position < text.size() && continuation(text[position])) ++position;
    }
    return position;
}

inline size_t previous(std::string_view text, size_t position) {
    if (position) {
        --position;
        while (position && continuation(text[position])) --position;
    }
    return position;
}

inline bool valid(std::string_view text) {
    for (size_t i = 0; i < text.size();) {
        auto lead = static_cast<unsigned char>(text[i++]);
        if (lead < 0x80) {
            if (!lead) return false;
            continue;
        }
        int count;
        unsigned int value;
        if (lead >= 0xc2 && lead <= 0xdf) {
            count = 1;
            value = lead & 31;
        } else if (lead >= 0xe0 && lead <= 0xef) {
            count = 2;
            value = lead & 15;
        } else if (lead >= 0xf0 && lead <= 0xf4) {
            count = 3;
            value = lead & 7;
        } else {
            return false;
        }
        if (i + count > text.size()) return false;
        for (int j = 0; j < count; ++j) {
            auto byte = static_cast<unsigned char>(text[i++]);
            if (!continuation(byte)) return false;
            value = (value << 6) | (byte & 63);
        }
        if ((count == 2 && value < 0x800) || (count == 3 && value < 0x10000) ||
            (value >= 0xd800 && value <= 0xdfff) || value > 0x10ffff) return false;
    }
    return true;
}

} // namespace SzpontUI::Utf8
