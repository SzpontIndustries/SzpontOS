#pragma once

#include "PinnedDocuments.hpp"
#include "XdgApp.hpp"
#include <map>

namespace SzpontDesktop {

struct PinnedDocumentRelocation {
    using Entry = PinnedDocuments::Entry;
    using List = PinnedDocuments::List;
    using Save = PinnedDocuments::Save;
    enum class State { Available, Missing, Replaced, NewVersion, ParentChanged, Outside, Unreadable, WrongType, Duplicate, Match, Different };
    struct Handler {
        std::string id, name;
        bool operator==(const Handler &other) const { return id == other.id && name == other.name; }
    };
    using Handlers = std::map<std::string, Handler>;
    struct Row {
        State state{State::Missing};
        std::string path;
        std::optional<Entry> target;
        bool selected{};
        std::string mime;
        Handler handler;
    };
    std::string from, to;
    std::vector<Row> rows;
    List reviewed;

    static bool describe(Row &row, const Entry &target, Handlers &handlers) {
        int error = 0;
        row.mime = XdgRegistry::document_type(target.label, target.file.path, error);
        if (error) return false;
        if (!row.mime.empty()) {
            auto [it, fresh] = handlers.try_emplace(row.mime);
            if (fresh) {
                XdgRegistry::Version version;
                auto app = XdgRegistry::read_only_default(row.mime, version, error);
                if (error) {
                    handlers.erase(it);
                    return false;
                }
                if (app.document_batch_size()) it->second = {app.id, app.name};
            }
            row.handler = it->second;
        }
        auto now = PinnedDocuments::inspect(target.file.path);
        return now && target.same_revision(*now);
    }

    static bool under(const std::string &path, const std::string &base) {
        return base == "/" || path == base || path.find(base + '/') == 0;
    }

    void preview(const List &pins, bool retry) {
        auto previous = std::move(rows);
        rows.clear();
        bool suggest = to.empty();
        if (suggest) from.clear();
        Handlers handlers;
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
            if (current) {
                if (pin.folder != current->folder) row.state = State::WrongType;
                else if (!pin.same_location(*current)) row.state = State::ParentChanged;
                else row.state = State::Replaced;
            }
            if (suggest) {
                if (from.empty()) from = pin.folder ? path : path.substr(0, std::max<size_t>(1, path.rfind('/')));
                while (!under(path, from)) from.resize(std::max<size_t>(1, from.rfind('/')));
                if (current && pin.replaced_by(*current)) {
                    row.path = path;
                    if (!describe(row, *current, handlers)) {
                        row.state = State::Unreadable;
                        continue;
                    }
                    row.state = State::NewVersion;
                    size_t i = rows.size() - 1;
                    row.selected = retry && i < previous.size() && i < reviewed.size() && reviewed[i] == pin &&
                                   previous[i].selected && previous[i].state == State::NewVersion &&
                                   previous[i].target->same_revision(*current) && previous[i].mime == row.mime &&
                                   previous[i].handler == row.handler;
                    row.target = std::move(current);
                }
                continue;
            }
            if (!under(path, from) || (path == from && !pin.folder)) {
                row.state = State::Outside;
                continue;
            }
            auto suffix = path.substr(from == "/" ? 0 : from.size());
            row.path = to == "/" && !suffix.empty() ? suffix : to + suffix;
            if (row.path == path) continue; // Same-path changes require version review.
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
                    row.selected = retry && i < previous.size() && i < reviewed.size() && reviewed[i] == pin &&
                                   previous[i].state == row.state && previous[i].selected &&
                                   previous[i].target && previous[i].target->matches(*target);
                    row.target = std::move(target);
                }
            } else row.state = State::Unreadable;
        }
        reviewed = pins;
    }

    size_t count() const {
        return std::count_if(rows.begin(), rows.end(), [](const Row &r) { return r.selected; });
    }

    Save apply(PinnedDocuments &profile) const {
        if (!count() || rows.size() != profile.entries.size()) return Save::Failed;
        if (reviewed != profile.entries) return Save::Conflict;
        auto next = profile.entries;
        Handlers handlers;
        for (size_t i = 0; i < rows.size(); ++i) {
            if (!rows[i].selected) continue;
            if (!rows[i].target || rows[i].target->folder != next[i].folder) return Save::Failed;
            if (rows[i].state == State::NewVersion) {
                Row check;
                if (!next[i].replaced_by(*rows[i].target) || !describe(check, *rows[i].target, handlers) ||
                    check.mime != rows[i].mime || !(check.handler == rows[i].handler)) return Save::Conflict;
            }
            next[i].file = rows[i].target->file;
        }
        // Recheck the reviewed identities after staging, while the profile is locked.
        bool stale = false;
        auto result = profile.transact(std::move(next), {}, [&](const std::string &, int) {
            for (size_t i = 0; i < rows.size(); ++i) {
                if (!rows[i].selected) continue;
                const auto &old = profile.entries[i];
                auto target = PinnedDocuments::inspect(rows[i].path);
                bool valid = target && target->matches(*rows[i].target);
                if (rows[i].state == State::NewVersion)
                    valid = valid && old.replaced_by(*target) && target->same_revision(*rows[i].target);
                else if (auto source = PinnedDocuments::inspect(old.file.path))
                    valid = valid && !source->matches(old);
                if (!valid) {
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
