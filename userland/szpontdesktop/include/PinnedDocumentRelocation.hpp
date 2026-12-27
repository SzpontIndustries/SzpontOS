#pragma once

#include "PinnedDocuments.hpp"

namespace SzpontDesktop {

struct PinnedDocumentRelocation {
    using Entry = PinnedDocuments::Entry;
    using List = PinnedDocuments::List;
    using Save = PinnedDocuments::Save;
    enum class State { Available, Missing, Replaced, Outside, Unreadable, WrongType, Duplicate, Match, Different };
    struct Row {
        State state{State::Missing};
        std::string path;
        std::optional<Entry> target;
        bool selected{};
    };
    std::string from, to;
    std::vector<Row> rows;

    static bool under(const std::string &path, const std::string &base) {
        return base == "/" || path == base || path.find(base + '/') == 0;
    }

    void preview(const List &pins, bool retry) {
        auto previous = std::move(rows);
        rows.clear();
        bool suggest = from.empty() && to.empty();
        auto base = !suggest && to != "/" ? PinnedDocuments::inspect(to) : std::optional<Entry>{};
        bool accessible = to == "/" ? !access("/", R_OK | X_OK) : base && base->folder;
        for (const auto &pin : pins) {
            auto &row = rows.emplace_back();
            const auto &path = pin.file.path;
            auto current = PinnedDocuments::inspect(path);
            if (current && current->matches(pin)) {
                row.state = State::Available;
                continue;
            }
            if (current) row.state = State::Replaced;
            if (suggest) {
                if (from.empty()) from = pin.folder ? path : path.substr(0, std::max<size_t>(1, path.rfind('/')));
                while (!under(path, from)) from.resize(std::max<size_t>(1, from.rfind('/')));
                continue;
            }
            if (!under(path, from) || (path == from && !pin.folder)) {
                row.state = State::Outside;
                continue;
            }
            auto suffix = path.substr(from == "/" ? 0 : from.size());
            row.path = to == "/" && !suffix.empty() ? suffix : to + suffix;
            if (!accessible) row.state = base ? State::WrongType : State::Unreadable;
            else if (std::any_of(pins.begin(), pins.end(), [&](const Entry &e) {
                return &e != &pin && e.file.path == row.path;
            })) row.state = State::Duplicate;
            else if (auto target = PinnedDocuments::inspect(row.path)) {
                if (target->folder != pin.folder) row.state = State::WrongType;
                else {
                    row.state = DocumentLaunch::same_object(pin.file.version, target->file.version)
                        ? State::Match : State::Different;
                    size_t i = rows.size() - 1;
                    row.selected = retry && i < previous.size() && previous[i].selected &&
                                   previous[i].target && previous[i].target->matches(*target);
                    row.target = std::move(target);
                }
            } else row.state = State::Unreadable;
        }
    }

    size_t count() const {
        return std::count_if(rows.begin(), rows.end(), [](const Row &r) { return r.selected; });
    }

    Save apply(PinnedDocuments &profile) const {
        if (!count() || rows.size() != profile.entries.size()) return Save::Failed;
        auto next = profile.entries;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (!rows[i].selected) continue;
            if (!rows[i].target || rows[i].target->folder != next[i].folder) return Save::Failed;
            next[i].file = rows[i].target->file;
        }
        // Recheck the reviewed identities after staging, while the profile is locked.
        bool stale = false;
        auto result = profile.transact(std::move(next), {}, [&](const std::string &, int) {
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!rows[i].selected) continue;
                const auto &old = profile.entries[i];
                auto source = PinnedDocuments::inspect(old.file.path);
                auto target = PinnedDocuments::inspect(rows[i].path);
                if ((source && source->matches(old)) || !target || !target->matches(*rows[i].target)) {
                    stale = true;
                    return false;
                }
            }
            return true;
        });
        return stale ? Save::Conflict : result;
    }
};

} // namespace SzpontDesktop
