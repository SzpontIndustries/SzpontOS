#pragma once

#include "szpontedit_document.hpp"
#include <list>
#include <utility>

namespace SzpontEdit {

// Each edge owns just its inactive endpoint. The live endpoint stays in the
// editor, so the native undo stack between two edges is never duplicated.
class BufferHistory {
    using Area = SzpontUI::TextArea;
    struct Native {
        size_t undo{}, redo{}, payload{}, peak_lines{}, peak_text{};

        size_t charge(const Buffer &buffer, const Area &area) const {
            // TextArea keeps vector capacity after shrinking a document. Allow
            // for line and wrap indices, bookmark snapshots and edit records.
            const size_t lines = std::max(peak_lines, buffer.endings.size() + 1);
            const size_t bytes = std::max(peak_text, buffer.text.size());
            return 192 * 1024 + buffer.text.capacity() + buffer.endings.capacity() +
                   area.text().capacity() + area.matches().capacity() * sizeof(Area::Match) +
                   2 * sizeof(size_t) * (lines + bytes + 1) + payload;
        }
    } live_;

    struct Edge {
        uint64_t serial{};
        size_t charge{};
        Buffer buffer;
        Bookmarks marks;
        std::shared_ptr<Area> area;
        Native native;
        Area::ViewState view{};
    };
    std::list<Edge> past_, future_;

public:
    // Shared by all windows on the UI thread. Only detached areas count
    // against this budget; the open documents have their own native limits.
    struct Budget {
        static constexpr size_t limit = 128 * 1024 * 1024;
        uint64_t serial{};
        std::vector<BufferHistory *> histories;
    };

    explicit BufferHistory(Budget &budget) : budget_(budget) { budget_.histories.push_back(this); }
    BufferHistory(const BufferHistory &) = delete;
    BufferHistory &operator=(const BufferHistory &) = delete;
    ~BufferHistory() {
        auto &all = budget_.histories;
        all.erase(std::find(all.begin(), all.end(), this));
    }

    void clear() {
        past_.clear();
        future_.clear();
        live_ = {};
    }

    void observe(const Buffer &buffer) {
        live_.peak_lines = std::max(live_.peak_lines, buffer.endings.size() + 1);
        live_.peak_text = std::max(live_.peak_text, buffer.text.size());
    }

    void edit(const Area::Change &change) {
        if (change.direction == Area::Direction::Commit) {
            future_.clear();
            live_.redo = 0;
            ++live_.undo;
            // Conservative high-water estimate across branches. TextArea
            // limits the stack to three documents or one oversized splice.
            const auto bytes = change.removed.size() + change.inserted.size() +
                               change.metadata.before.size() + change.metadata.after.size();
            live_.payload = std::min(live_.payload + bytes, std::max({3 * Area::max_bytes, bytes, live_.payload}));
        } else if (change.direction == Area::Direction::Undo) {
            --live_.undo;
            ++live_.redo;
        } else {
            ++live_.undo;
            --live_.redo;
        }
    }

    bool native_pending(bool redo) const { return redo ? live_.redo : live_.undo; }
    bool can_cross(bool redo) const { return !(redo ? future_ : past_).empty() && !native_pending(redo); }

    // A native undo can run out before reaching the boundary when TextArea
    // evicts old edits. Don't jump across that gap or keep unreachable areas.
    void exhausted() {
        past_.clear();
        live_.undo = 0;
    }

    bool at(bool redo, uint64_t serial) const {
        return can_cross(redo) && (redo ? future_ : past_).back().serial == serial;
    }

    // Allocate a new node outside both stacks. Existing boundaries are only
    // borrowed during preparation; even the native redo tail stays intact.
    struct Step {
        std::list<Edge> fresh;
        Bookmarks mapped;
        Area::ViewState outgoing{}, incoming{};
        size_t charge{}, inverse_charge{};
        bool redo{};

        void create(Buffer next, std::shared_ptr<Area> area, Area::ViewState view = {}) {
            auto &edge = fresh.emplace_back();
            edge.buffer = std::move(next);
            edge.area = std::move(area);
            edge.view = view;
        }
    };

    const Buffer &prepare(Step &step, bool redo, const Buffer &buffer, const Bookmarks &marks, Area &area) {
        auto &edge = (step.fresh.empty() ? (redo ? future_ : past_) : step.fresh).back();
        step.redo = redo;
        step.outgoing = area.view_state();
        step.incoming = edge.view;
        step.charge = live_.charge(buffer, area);
        step.inverse_charge = edge.native.charge(edge.buffer, *edge.area);
        step.mapped.prepare(buffer.text, edge.buffer.text, marks, edge.marks);
        return edge.buffer;
    }

    void commit(Step &step, Buffer &buffer, Bookmarks &marks, std::shared_ptr<Area> &area, uint64_t serial = 0) noexcept {
        if (!step.fresh.empty()) {
            future_.clear();
            live_.redo = 0;
            future_.splice(future_.end(), step.fresh);
            if (!serial) serial = ++budget_.serial;
        }
        auto &from = step.redo ? future_ : past_;
        auto &to = step.redo ? past_ : future_;
        auto &edge = from.back();
        if (serial) edge.serial = serial;
        edge.view = step.outgoing;
        edge.charge = step.charge;
        marks.exchange(edge.marks, step.mapped);
        std::swap(buffer, edge.buffer);
        std::swap(live_, edge.native);
        area.swap(edge.area);
        to.splice(to.end(), from, std::prev(from.end()));
    }

private:
    Budget &budget_;

    size_t bytes() const {
        size_t total = 0;
        for (const auto &edge : past_) total += edge.charge;
        for (const auto &edge : future_) total += edge.charge;
        return total;
    }

    // Only trim from the outside: never join non-adjacent revisions.
    bool past_first() const {
        return future_.empty() || (!past_.empty() && past_.front().serial < future_.front().serial);
    }
    uint64_t oldest() const {
        const auto &stack = past_first() ? past_ : future_;
        return stack.empty() ? UINT64_MAX : stack.front().serial;
    }
    void evict() { (past_first() ? past_ : future_).pop_front(); }

public:
    void trim() noexcept {
        for (;;) {
            size_t total = 0;
            auto *victim = this;
            for (auto *history : budget_.histories) {
                total += history->bytes();
                if (history->oldest() < victim->oldest()) victim = history;
            }
            if (total <= Budget::limit) return;
            victim->evict();
        }
    }
};

} // namespace SzpontEdit
