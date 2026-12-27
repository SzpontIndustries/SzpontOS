/* Reversible worksheet row operations.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_document.hpp"
#include <memory>
#include <deque>

namespace CalcDocument {

struct Record {
    std::string expression, result;
    size_t corrected_line{};
    size_t bytes() const { return expression.size() + result.size() + 4; }
    bool operator==(const Record &r) const {
        return expression == r.expression && result == r.result && corrected_line == r.corrected_line;
    }
};

// Keep only the affected range. File identity, merge base and unfinished
// input belong to the live document, never to an undo entry.
class RowHistory {
    using Rows = std::vector<Record>;
    struct Change {
        size_t first, selection_before, selection_after;
        Rows before, after;
        std::vector<size_t> marks_before;
        size_t bytes() const {
            // Six LP64 fields plus the two length prefixes and correction
            // field per record (instead of four worksheet separators).
            return 48 + 8 * marks_before.size() + length(before) + length(after) +
                   20 * (before.size() + after.size());
        }
    };
    // Checkpoints share immutable ranges with the UI until a save clears corrections.
    std::deque<std::shared_ptr<const Change>> changes_;
    static constexpr size_t budget = 4 * max_bytes, limit = 256;
    friend struct HistoryCodec;
    size_t cursor_{}, offset_{}, bytes_{};
    std::optional<size_t> clean_{0};

    static size_t length(const Rows &rows) {
        size_t total = 0;
        for (const auto &row : rows) total += row.bytes();
        return total;
    }

    template<class Sheet>
    static bool apply(Sheet &sheet, const Change &change, bool forward) {
        const auto &from = forward ? change.before : change.after;
        const auto &to = forward ? change.after : change.before;
        if (change.first > sheet.records.size() || from.size() > sheet.records.size() - change.first ||
            to.size() > max_rows - (sheet.records.size() - from.size())) return false;
        auto first = sheet.records.begin() + change.first;
        if (!std::equal(from.begin(), from.end(), first)) return false;
        size_t size = sheet.size - length(from) + length(to);
        if (size > max_bytes) return false;
        auto gap = sheet.records.erase(first, first + from.size());
        sheet.records.insert(gap, to.begin(), to.end());
        sheet.size = size;
        sheet.pending_sync = false;
        return true;
    }

public:
    bool empty() const { return changes_.empty(); }
    bool can_undo() const { return cursor_ != 0; }
    bool can_redo() const { return cursor_ < changes_.size(); }
    size_t position() const { return offset_ + cursor_; }
    bool dirty() const { return !clean_ || *clean_ != position(); }

    void reset(bool dirty) {
        changes_.clear();
        cursor_ = offset_ = bytes_ = 0;
        clean_ = 0;
        if (dirty) clean_.reset();
    }

    // The user can commit calculations while the worker publishes a snapshot.
    // Mark its position, not the cursor at completion, even after eviction.
    void published(size_t position, bool synced) {
        clean_.reset();
        if (!synced) return;
        if (position >= offset_ && position <= offset_ + changes_.size()) clean_ = position;
        for (auto &change : changes_) {
            auto corrected = [](const Record &r) { return r.corrected_line != 0; };
            if (!std::any_of(change->before.begin(), change->before.end(), corrected) &&
                !std::any_of(change->after.begin(), change->after.end(), corrected)) continue;
            auto copy = std::make_shared<Change>(*change);
            for (auto &row : copy->before) row.corrected_line = 0;
            for (auto &row : copy->after) row.corrected_line = 0;
            change = std::move(copy);
        }
    }

    template<class Sheet>
    bool replace(Sheet &sheet, size_t first, size_t count, Rows rows,
                 size_t selection_before, size_t selection_after) {
        if (first > sheet.records.size() || count > sheet.records.size() - first ||
            sheet.records.size() - count + rows.size() > max_rows) return false;
        auto start = sheet.records.begin() + first;
        Rows old(start, start + count);
        size_t removed = length(old), added = length(rows);
        if (added > max_bytes - (sheet.size - removed)) return false;

        auto clamp = [](size_t index, size_t count) { return count ? std::min(index, count - 1) : 0; };
        selection_before = clamp(selection_before, sheet.records.size());
        selection_after = clamp(selection_after, sheet.records.size() - count + rows.size());
        auto change = std::make_shared<Change>(Change{first, selection_before, selection_after,
                                                     std::move(old), std::move(rows), sheet.marks});
        if (!apply(sheet, *change, true)) return false;
        sheet.selection = selection_after;
        sheet.marks.clear();
        if (clean_ && *clean_ > position()) clean_.reset();
        while (can_redo()) {
            bytes_ -= changes_.back()->bytes();
            changes_.pop_back();
        }
        changes_.push_back(std::move(change));
        bytes_ += changes_.back()->bytes();
        ++cursor_;
        while (changes_.size() > limit || bytes_ > budget) {
            bytes_ -= changes_.front()->bytes();
            changes_.pop_front();
            --cursor_;
            ++offset_;
            if (clean_ && *clean_ < offset_) clean_.reset();
        }
        return true;
    }

    // A reload or merge changes the disk baseline permanently. Only rows
    // cross this boundary on replay; a path-only move needs no undo step.
    template<class Sheet>
    bool exchange(Sheet &local, Sheet &next, bool clean) {
        if (!replace(local, 0, local.records.size(), next.records, local.selection, next.selection)) return false;
        clean_.reset();
        if (clean) clean_ = position();
        next.selection = local.selection;
        next.history = std::move(*this);
        return true;
    }

    template<class Sheet>
    std::optional<size_t> replay(Sheet &sheet, bool redo) {
        if (redo ? !can_redo() : !can_undo()) return {};
        const auto &change = *changes_[redo ? cursor_ : cursor_ - 1];
        if (!apply(sheet, change, redo)) return {};
        if (redo) ++cursor_; else --cursor_;
        sheet.selection = redo ? change.selection_after : change.selection_before;
        if (redo) sheet.marks.clear();
        else sheet.marks = change.marks_before;
        return sheet.selection;
    }
};
} // namespace CalcDocument
