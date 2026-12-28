/* Bounded recovery trailer for SzpontCalc row edits.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_history.hpp"
#include <string_view>

namespace CalcDocument {

struct HistoryCodec {
    // Detect torn writes, including changes to an insertion with an empty
    // source range. The worksheet prefix remains independently readable.
    static size_t checksum(std::string_view bytes) {
        size_t hash = 14695981039346656037UL;
        for (unsigned char c : bytes) hash = (hash ^ c) * 1099511628211UL;
        return hash;
    }

    template<class Put, class WriteRow>
    static void encode(const RowHistory &h, const std::vector<size_t> &marks, Put put, WriteRow write) {
        auto indices = [&](const auto &list) {
            put(list.size());
            for (auto index : list) put(index);
        };
        indices(marks);
        put(h.changes_.size());
        put(h.cursor_);
        // Normalize positions to the retained window; no pending save jobs
        // survive a restart. Count + 1 denotes an unreachable clean point.
        put(h.clean_ ? *h.clean_ - h.offset_ : h.changes_.size() + 1);
        for (const auto &change : h.changes_) {
            put(change->first);
            put(change->selection_before);
            put(change->selection_after);
            indices(change->marks_before);
            for (auto rows : {&change->before, &change->after}) {
                put(rows->size());
                for (const auto &r : *rows) write(r);
            }
        }
    }

    template<class Sheet, class Get, class ReadRow>
    static bool decode(Sheet &sheet, Get get, ReadRow read) {
        RowHistory h;
        auto indices = [&](auto &list) {
            size_t n, index;
            if (!get(n) || n > max_rows) return false;
            for (size_t i = 0; i < n; ++i) {
                if (!get(index) || index >= max_rows || (i && index <= list.back())) return false;
                list.push_back(index);
            }
            return true;
        };
        std::vector<size_t> marks;
        size_t selection, count, clean;
        if (!get(selection) || selection >= std::max<size_t>(1, sheet.records.size()) ||
            !indices(marks) || (!marks.empty() && marks.back() >= sheet.records.size()) ||
            !get(count) || count > RowHistory::limit || !get(h.cursor_) || h.cursor_ > count ||
            !get(clean) || clean > count + 1) return false;
        if (clean <= count) h.clean_ = clean;
        else h.clean_.reset();
        for (size_t i = 0; i < count; ++i) {
            auto c = std::make_shared<RowHistory::Change>();
            if (!get(c->first) || !get(c->selection_before) || !get(c->selection_after)) return false;
            if (!indices(c->marks_before)) return false;
            for (auto rows : {&c->before, &c->after}) {
                size_t n;
                if (!get(n) || n > max_rows) return false;
                for (size_t j = 0; j < n; ++j) {
                    Record row;
                    if (!read(row)) return false;
                    rows->push_back(std::move(row));
                }
            }
            h.bytes_ += c->bytes();
            if (h.bytes_ > RowHistory::budget) return false;
            h.changes_.push_back(std::move(c));
        }

        // Start both walks at the authoritative recovered rows. Never apply
        // even a validated prefix to the live document on a later failure.
        auto matches_base = [&](const Sheet &state, size_t pos) {
            if (h.clean_ != pos) return true;
            return sheet.base ? state.expressions() == *sheet.base : state.records.empty();
        };
        if (!matches_base(sheet, h.cursor_)) return false;
        for (bool forward : {false, true}) {
            Sheet state = sheet;
            size_t pos = h.cursor_;
            while (forward ? pos < count : pos > 0) {
                const auto &c = *h.changes_[forward ? pos : pos - 1];
                auto old_count = state.records.size();
                if ((forward ? c.selection_before : c.selection_after) >= std::max<size_t>(1, state.records.size()) ||
                    !RowHistory::apply(state, c, forward) ||
                    (forward ? c.selection_after : c.selection_before) >= std::max<size_t>(1, state.records.size()))
                    return false;
                if (!c.marks_before.empty() && c.marks_before.back() >= (forward ? old_count : state.records.size()))
                    return false;
                if (forward) ++pos; else --pos;
                if (!matches_base(state, pos)) return false;
            }
        }
        sheet.selection = selection;
        sheet.marks = std::move(marks);
        sheet.history = std::move(h);
        return true;
    }

    template<class Validate>
    static bool valid_results(const RowHistory &h, Validate valid) {
        for (const auto &c : h.changes_)
            for (auto rows : {&c->before, &c->after})
                if (!std::all_of(rows->begin(), rows->end(), valid)) return false;
        return true;
    }
};
} // namespace CalcDocument
