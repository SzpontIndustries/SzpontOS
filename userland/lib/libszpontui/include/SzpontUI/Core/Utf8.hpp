#pragma once

#include <cstddef>
#include <string_view>

namespace SzpontUI::Utf8 {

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
