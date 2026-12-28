#pragma once

#include "szpontedit_document.hpp"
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

// Plain triples deliberately omit machine-local inode/version metadata so
// copying a project to another filesystem does not invalidate its manifest.
struct PositionsSize {
    size_t records{}, bytes{};
    bool add(const CollectionEntry &entry) {
        if (entry.coordinates.empty()) return false;
        for (const auto &fields : entry.coordinates) {
            bytes += entry.record.size() + 1 + fields.size();
            if (++records > 4096 || bytes > 512 * 1024) return false;
        }
        return true;
    }
};

} // namespace SzpontEdit
