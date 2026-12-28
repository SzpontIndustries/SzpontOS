#pragma once

#include "szpontedit_document.hpp"
#include "../szpontdesktop/include/DocumentLaunch.hpp"
#include <SzpontUI/Core/Utf8.hpp>

namespace SzpontEdit {

// TextArea::set_cursor takes visual columns in decoded, LF-normalized text.
// Walk sorted offsets once, including tabs and multi-codepoint graphemes.
inline std::string resolve_positions(CollectionEntry &entry, const CollectionExport::Positions &selection,
                                     const ExportProgress &progress) {
    entry.coordinates.clear();
    if (selection.revision != entry.revision || selection.base != entry.document)
        return "Stale selection. Repeat search or reopen bookmarks.";
    if (entry.unsaved) return "Save and recalculate, or remove this document";
    const auto &text = entry.document->baseline.text;
    size_t cursor = 0, line = 1, column = 0;
    for (auto offset : selection.offsets) {
        if (offset > text.size()) return "Position outside document";
        while (cursor < offset) {
            if (progress.state == ExportProgress::Cancelled) return "Export cancelled";
            if (text[cursor] == '\n') { ++line; column = 0; }
            else column += text[cursor] == '\t' ? 4 - column % 4 : 1;
            cursor = SzpontUI::Utf8::next_grapheme(text, cursor);
        }
        if (cursor != offset) return "Position inside a grapheme. Refine the search.";
        entry.coordinates.push_back(std::to_string(line) + '\0' + std::to_string(column + 1) + '\0');
    }
    return {};
}

// The reader distinguishes signed and unsigned Unicode by inspecting the BOM.
inline std::string position_metadata(Encoding encoding, const file_version_t &version) {
    if (encoding == Encoding::Utf8Bom) encoding = Encoding::Utf8;
    if (raw_utf16(encoding)) encoding = little_utf16(encoding) ? Encoding::Utf16LE : Encoding::Utf16BE;
    std::string field = encoding_name(encoding);
    if (!version.filesystem || !SzpontDesktop::DocumentLaunch::position_encoding(field)) return {};
    field += ':';
    for (auto word : {version.filesystem, version.inode, version.generation, version.changes})
        SzpontDesktop::DocumentLaunch::append_word(field, word);
    field += '\0';
    return field;
}

// Measure and serialize with the same framing, including every trailing NUL.
struct PositionsSize {
    bool versioned;
    size_t records{}, bytes{};
    std::string *output;
    explicit PositionsSize(bool verified, std::string *destination = nullptr)
        : versioned(verified), output(destination) {
        if (versioned) {
            constexpr auto header = SzpontDesktop::DocumentLaunch::position_header;
            bytes = header.size();
            if (output) output->append(header);
        }
    }
    bool add(const CollectionEntry &entry) {
        if (entry.coordinates.empty() || entry.record.empty() || entry.unsaved || !entry.problem.empty() ||
            versioned != !entry.metadata.empty()) return false;
        for (const auto &fields : entry.coordinates) {
            bytes += entry.record.size() + 1 + fields.size() + entry.metadata.size();
            if (++records > 4096 || bytes > 512 * 1024) return false;
            if (output) {
                output->append(entry.record).push_back('\0');
                output->append(fields).append(entry.metadata);
            }
        }
        return true;
    }
};

} // namespace SzpontEdit
