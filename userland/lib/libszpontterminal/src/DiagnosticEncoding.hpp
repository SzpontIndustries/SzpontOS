#pragma once

#include "AppendDocument.hpp"
#include <map>

namespace SzpontTerminal::DocumentOpen {

// Retain only the requested line widths, never the contents of a whole batch.
struct DiagnosticEncoding {
    static constexpr const char *ambiguous = "Ambiguous encoding: Windows-1250 or ISO-8859-2";
    std::map<size_t, size_t> columns;
    const char *name{}, *error{};
    bool approved{};

    const char *decode(std::string_view bytes, const std::atomic<bool> &cancelled) {
        namespace Wide = SzpontDesktop::Utf16;
        using namespace SzpontUI;
        AppendDocument document;
        ExportFormat format;
        if (document.inspect(bytes, format, false, cancelled)) return "Unsupported or unreadable document";
        if (document.ambiguous) return ambiguous;

        std::string converted;
        auto emit = [&](unsigned cp) {
            if (cancelled) return false;
            if (cp < 128) converted += char(cp);
            else converted += Utf8::encode(cp);
            return converted.size() <= max_text_bytes;
        };
        std::string_view text = bytes;
        if (Wide::has_bom(bytes)) {
            if (!Wide::read_text(bytes, bytes.size(), emit)) return "File too large";
            text = converted;
        } else if (format.encoding == ExportFormat::Utf8Bom) {
            text.remove_prefix(3);
            format.encoding = ExportFormat::Utf8;
        } else if (format.encoding == ExportFormat::Windows1250) {
            for (unsigned char b : bytes)
                if (!emit(SzpontDesktop::LegacyText::windows1250.decode(b))) return "File too large";
            text = converted;
        }

        // TextArea counts grapheme clusters and four-column tab stops. A
        // cursor immediately after the last cluster is a valid position.
        size_t line = 1, start = 0;
        for (auto &[requested, limit] : columns) {
            while (line < requested) {
                if (cancelled) return "Cancelled";
                auto end = text.find_first_of("\r\n", start);
                if (end == text.npos) break;
                start = end + 1;
                if (text[end] == '\r' && start < text.size() && text[start] == '\n') ++start;
                ++line;
            }
            if (line != requested) break;
            auto row = text.substr(start, text.find_first_of("\r\n", start) - start);
            limit = 1;
            for (size_t i = 0; i < row.size(); i = Utf8::next_grapheme(row, i)) {
                if (cancelled) return "Cancelled";
                limit += row[i] == '\t' ? 4 - (limit - 1) % 4 : 1;
            }
        }
        name = format.name();
        return nullptr;
    }
};

} // namespace SzpontTerminal::DocumentOpen
