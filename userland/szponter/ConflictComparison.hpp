#pragma once

#include "Locale.hpp"

#include "FileOperations.hpp"
#include "LegacyText.hpp"
#include "XdgApp.hpp"
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <unistd.h>

namespace Szponter::FileOperations::ConflictComparison {

inline Document snapshot(Source file, const struct stat &metadata) {
    return {std::move(file), static_cast<unsigned long>(metadata.st_size), metadata.st_mtime};
}

// Only attempt a textual interpretation for complete editor-sized documents.
// Guessed encodings never participate in automatic skip decisions.
inline const char *decode(std::string &text, const Progress &p) {
    using namespace SzpontDesktop;
    const char *name = "UTF-8";
    std::string decoded;
    auto emit = [&](unsigned c) {
        if (p.stop || decoded.size() >= SzpontUI::max_text_bytes) return false;
        if (c < 128) decoded += char(c);
        else decoded += SzpontUI::Utf8::encode(c);
        return true;
    };
    if (Utf16::has_bom(text)) {
        name = text.front() == '\xff' ? "UTF-16LE" : "UTF-16BE";
        if (!Utf16::read_text(text, text.size(), emit)) return nullptr;
        text.swap(decoded);
    } else if (SzpontUI::Utf8::valid(text)) {
        if (text.compare(0, 3, "\xef\xbb\xbf") == 0) {
            name = "UTF-8 BOM";
            text.erase(0, 3);
        }
        for (size_t i = 0; i < text.size(); ++i) {
            unsigned char c = text[i];
            if ((c < 128 && !Utf16::text_scalar(c)) ||
                (c == 0xc2 && static_cast<unsigned char>(text[i + 1]) < 0xa0)) return nullptr;
        }
    } else {
        if (text.compare(0, 3, "\xef\xbb\xbf") == 0) return nullptr;
        // Prefer the page yielding Polish letters at ambiguous byte positions.
        auto score = [&](const LegacyText::CodePage &page) {
            int n = 0;
            constexpr std::u32string_view polish = U"ĄĆĘŁŃÓŚŹŻąćęłńóśźż";
            for (unsigned char b : text) {
                auto c = page.decode(b);
                if (!c || p.stop) return -1;
                if (b >= 128 && polish.find(c) != polish.npos) ++n;
            }
            return n;
        };
        int win = score(LegacyText::windows1250), iso = score(LegacyText::iso88592);
        if (std::max(win, iso) < 0) return nullptr;
        const auto &page = win >= iso ? LegacyText::windows1250 : LegacyText::iso88592;
        name = win >= iso ? "Windows-1250?" : "ISO-8859-2?";
        for (unsigned char b : text) if (!emit(page.decode(b))) return nullptr;
        text.swap(decoded);
    }
    size_t out = 0;
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (c == '\r') {
            if (i + 1 < text.size() && text[i + 1] == '\n') ++i;
            c = '\n';
        }
        text[out++] = c;
    }
    text.resize(out);
    return name;
}

inline void preview(Conflict &conflict, std::string_view a, std::string_view b, const Progress &p) {
    auto line = [](std::string_view &text) {
        auto end = text.find('\n');
        auto part = text.substr(0, end == text.npos ? text.size() : end + 1);
        text.remove_prefix(part.size());
        return part;
    };
    for (size_t n = 1; (!a.empty() || !b.empty()) && !p.stop; ++n) {
        auto left = line(a), right = line(b);
        if (left == right) continue;
        size_t pos = 0;
        while (pos < std::min(left.size(), right.size()) && left[pos] == right[pos]) ++pos;
        size_t start = pos > 16 ? pos - 16 : 0;
        while (start && SzpontUI::Utf8::continuation(left[start])) --start;
        auto show = [&](const Message &side, std::string_view row) {
            std::string s = std::to_string(n) + ": ";
            if (row.empty()) return side + s + "[EOF]";
            if (start) s += "…";
            size_t i = start;
            for (; i < row.size() && i < start + 96; i = SzpontUI::Utf8::next(row, i)) {
                if (row[i] == '\n') s += "↵";
                else if (row[i] == '\t') s += "→";
                else if (row[i] == '\f') s += "\\f";
                else s += row.substr(i, SzpontUI::Utf8::next(row, i) - i);
            }
            return side + (i < row.size() ? s + "…" : s);
        };
        conflict.preview.push_back(show(tr("Incoming ", "Przychodzący "), left));
        conflict.preview.push_back(show(tr("Existing ", "Istniejący "), right));
        if (conflict.preview.size() == 6) break;
    }
}

inline void compare(Progress &p, Conflict &conflict, int a, int b) {
    size_t sizes[] = {conflict.incoming.size, conflict.existing.size};
    bool equal = sizes[0] == sizes[1];
    const bool text = std::max(sizes[0], sizes[1]) <= SzpontUI::max_text_bytes;
    char blocks[2][32768];
    std::string data[2];
    auto fill = [&](int fd, char *buf, size_t len) {
        while (len && !p.stop) {
            auto n = read(fd, buf, len);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            len -= n;
            buf += n;
            p.verified_bytes += n;
        }
        return !p.stop;
    };
    while ((sizes[0] || sizes[1]) && (text || equal)) {
        size_t count[2];
        for (int i = 0; i < 2; ++i) {
            count[i] = std::min(sizes[i], sizeof(blocks[i]));
            if (!fill(i ? b : a, blocks[i], count[i])) return;
            sizes[i] -= count[i];
            if (text) data[i].append(blocks[i], count[i]);
        }
        if (equal && memcmp(blocks[0], blocks[1], count[0])) equal = false;
    }
    // Never infer equality from a reported size alone (including zero).
    if (equal || text) {
        char extra;
        for (int fd : {a, b}) {
            ssize_t n;
            do n = read(fd, &extra, 1); while (n < 0 && errno == EINTR && !p.stop);
            if (n != 0) return;
        }
    }
    conflict.content = equal ? Content::Identical : Content::Different;
    if (equal || !text || p.stop) return;
    auto from = decode(data[0], p);
    if (!from) return;
    auto to = decode(data[1], p);
    if (!to) return;
    conflict.encoding = std::string(from) + " / " + to;
    if (data[0] == data[1]) conflict.content = Content::Representation;
    else preview(conflict, data[0], data[1], p);
}

} // namespace Szponter::FileOperations::ConflictComparison
