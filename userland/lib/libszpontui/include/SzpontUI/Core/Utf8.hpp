#pragma once

#include <chrono>
#include <cstddef>
#include <cstdlib>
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

enum class WordClass { Word, Mark, Space, Break, Punctuation };

// Keep the HarfBuzz dependency inside the library, out of SDK consumers.
WordClass unicode_class(std::string_view text, size_t pos);

inline WordClass word_class(std::string_view text, size_t pos) {
    unsigned char c = text[pos];
    if (c >= 128) return unicode_class(text, pos);
    if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')
        return WordClass::Word;
    if (c == '\n' || c == '\r') return WordClass::Break;
    if (c == ' ' || c == '\t' || c == '\v' || c == '\f') return WordClass::Space;
    return WordClass::Punctuation;
}

// Editing boundaries are byte offsets. Keep next/previous code-point based
// for parsers and for replaying edits that joined two existing clusters.
bool unicode_grapheme_boundary(std::string_view text, size_t pos);

inline bool grapheme_boundary(std::string_view text, size_t pos) {
    if (!pos || pos >= text.size()) return pos <= text.size();
    if (continuation(text[pos])) return false;
    if (static_cast<unsigned char>(text[pos]) < 128 &&
        static_cast<unsigned char>(text[pos - 1]) < 128) return true;
    return unicode_grapheme_boundary(text, pos);
}

inline size_t grapheme_ceil(std::string_view text, size_t pos) {
    while (pos < text.size() && !grapheme_boundary(text, pos)) pos = next(text, pos);
    return pos;
}

inline size_t next_grapheme(std::string_view text, size_t pos) {
    return grapheme_ceil(text, next(text, pos));
}

inline size_t previous_grapheme(std::string_view text, size_t pos) {
    pos = previous(text, pos);
    while (pos && !grapheme_boundary(text, pos)) pos = previous(text, pos);
    return pos;
}

inline size_t character_step(std::string_view text, size_t pos, bool backward) {
    return backward ? previous_grapheme(text, pos) : next_grapheme(text, pos);
}

// Skip separators, then consume one word. Offsets always refer to the document,
// never to a wrapped row or a shaped glyph index.
inline size_t word_boundary(std::string_view text, size_t pos, bool backward) {
    bool in_word = false;
    while (backward ? pos > 0 : pos < text.size()) {
        size_t at = backward ? character_step(text, pos, true) : pos;
        auto kind = word_class(text, at);
        if (kind == WordClass::Word || kind == WordClass::Mark) in_word = true;
        else if (in_word) break;
        pos = backward ? at : character_step(text, at, false);
    }
    return pos;
}

struct WordSelection {
    using Clock = std::chrono::steady_clock;
    Clock::time_point last{};
    int x{}, y{};
    bool active{};
    size_t start{std::string_view::npos}, end{};

    void press(int px, int py, int tolerance) {
        auto now = Clock::now();
        active = last != Clock::time_point{} && now - last < std::chrono::milliseconds(380) &&
                 std::abs(px - x) <= tolerance && std::abs(py - y) <= tolerance;
        last = active ? Clock::time_point{} : now;
        x = px;
        y = py;
        start = std::string_view::npos;
        end = 0;
    }

    // Select the clicked run itself (including whitespace or punctuation),
    // keeping both original edges available when dragging reverses direction.
    void select(std::string_view text, size_t pos, size_t &anchor, size_t &cursor) {
        if (pos == text.size() && pos && text.back() != '\n') pos = character_step(text, pos, true);
        if (pos >= start && pos < end) {
            anchor = start;
            cursor = end;
            return;
        }
        const bool initial = start == std::string_view::npos;
        size_t left = pos, right = character_step(text, pos, false);
        if (pos < text.size()) {
            auto kind = word_class(text, pos);
            if (kind != WordClass::Break) {
                while (left && pos < start) {
                    size_t prev = character_step(text, left, true);
                    if (word_class(text, prev) != kind) break;
                    left = prev;
                }
                while (pos >= end && right < text.size() && word_class(text, right) == kind)
                    right = character_step(text, right, false);
            }
        }
        if (initial) { start = left; end = right; }
        anchor = left < start ? end : start;
        cursor = left < start ? left : right;
    }
};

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
