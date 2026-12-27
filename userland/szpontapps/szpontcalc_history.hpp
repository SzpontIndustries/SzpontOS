/* Reversible worksheet row operations.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include <deque>

namespace CalcDocument {

// Keep only the affected range. File identity, merge base and unfinished
// input belong to the live document, never to an undo entry.
class RowHistory {
    using Rows = std::vector<Record>;
    struct Change {
        size_t first, selection_before, selection_after;
        Rows before, after;
        size_t bytes;
    };
    std::deque<Change> changes_;
    size_t cursor_{}, offset_{}, bytes_{};
    std::optional<size_t> clean_{0};

    static size_t length(const Rows &rows) {
        size_t total = 0;
        for (const auto &row : rows) total += row.bytes();
        return total;
    }

    static void apply(Snapshot &sheet, const Change &change, bool forward) {
        const auto &from = forward ? change.before : change.after;
        const auto &to = forward ? change.after : change.before;
        auto first = sheet.records.begin() + change.first;
        auto gap = sheet.records.erase(first, first + from.size());
        sheet.records.insert(gap, to.begin(), to.end());
        sheet.size = sheet.size - length(from) + length(to);
        sheet.pending_sync = false;
    }

public:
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
        clean_ = position;
        for (auto &change : changes_) {
            for (auto &row : change.before) row.corrected_line = 0;
            for (auto &row : change.after) row.corrected_line = 0;
        }
    }

    bool replace(Snapshot &sheet, size_t first, size_t count, Rows rows,
                 size_t selection_before, size_t selection_after) {
        if (first > sheet.records.size() || count > sheet.records.size() - first ||
            sheet.records.size() - count + rows.size() > max_rows) return false;
        auto start = sheet.records.begin() + first;
        Rows old(start, start + count);
        size_t removed = length(old), added = length(rows);
        if (added > max_bytes - (sheet.size - removed)) return false;

        if (clean_ && *clean_ > position()) clean_.reset();
        while (can_redo()) {
            bytes_ -= changes_.back().bytes;
            changes_.pop_back();
        }
        changes_.push_back({first, selection_before, selection_after, std::move(old), std::move(rows), removed + added});
        bytes_ += changes_.back().bytes;
        ++cursor_;
        apply(sheet, changes_.back(), true);
        while (changes_.size() > 256 || bytes_ > 4 * max_bytes) {
            bytes_ -= changes_.front().bytes;
            changes_.pop_front();
            --cursor_;
            ++offset_;
        }
        return true;
    }

    std::optional<size_t> replay(Snapshot &sheet, bool redo) {
        if (redo ? !can_redo() : !can_undo()) return {};
        const auto &change = changes_[redo ? cursor_++ : --cursor_];
        apply(sheet, change, redo);
        return redo ? change.selection_after : change.selection_before;
    }
};
} // namespace CalcDocument
