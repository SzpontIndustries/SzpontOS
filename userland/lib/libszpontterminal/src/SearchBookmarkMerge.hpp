#pragma once

#include "SearchBookmarks.hpp"
#include <algorithm>

namespace SzpontTerminal::SearchBookmarks {

// Compare the query and its interpretation as a unit:
// combining regex flags from one writer with another writer's text is unsafe.
struct Merge {
    enum class Step { Publish, Conflict, CopyName, Limit } step{Step::Publish};
    Catalog base, proposal, merged;
    std::vector<std::string> conflicts;
    std::vector<bool> omitted;
    std::string target, copy_name, collision, occupant;
    size_t row{}, local_offset{}, disk_offset{};

    const Entry *local_version() const {
        return collision.empty() ? identified(proposal, conflicts.back()) : identified(merged, collision);
    }
    const Entry *disk_version() const {
        return collision.empty() ? identified(base, conflicts.back()) : identified(merged, occupant);
    }
    static std::string preview(const Entry &entry) {
        return entry.name + "  →  " + entry.query;
    }
    size_t kept() const { return std::count(omitted.begin(), omitted.end(), false); }

    void apply(const std::string &id, const Entry *value) {
        auto it = std::find_if(merged.begin(), merged.end(), [&](const Entry &e) { return e.id == id; });
        if (it == merged.end()) {
            if (value) merged.push_back(*value);
        } else if (value) *it = *value;
        else merged.erase(it);
    }

    // Different identities can converge on one name. Review this only after
    // identity conflicts: another decision may free the name entirely.
    bool name_conflict() {
        for (const auto &e : merged) {
            auto prior = identified(base, e.id);
            if (prior && prior->name == e.name) continue;
            for (const auto &other : merged) {
                if (other.id == e.id || other.name != e.name) continue;
                collision = e.id;
                occupant = other.id;
                return true;
            }
        }
        return false;
    }

    void advance() {
        local_offset = disk_offset = row = 0;
        copy_name.clear();
        collision.clear();
        occupant.clear();
        if (!conflicts.empty() || name_conflict()) step = Step::Conflict;
        else if (merged.size() > capacity) {
            omitted.assign(merged.size(), false);
            step = Step::Limit;
        } else {
            proposal = std::move(merged);
            step = Step::Publish;
        }
    }

    void rebase(Catalog latest) {
        merged = latest;
        auto compare = [&](const std::string &id, const Entry *old, const Entry *local) {
            auto disk = identified(latest, id);
            auto same = [](const Entry *a, const Entry *b) { return a && b ? *a == *b : a == b; };
            if (same(local, old) || same(local, disk)) return;
            if (same(disk, old)) {
                if (!old && local) {
                    auto other = named(latest, local->name);
                    if (other && !identified(base, other->id) && other->same_search(*local)) {
                        if (target == id) target = other->id;
                        return;
                    }
                }
                apply(id, local);
            } else if (old && local && disk &&
                       (local->name == old->name || disk->name == old->name || local->name == disk->name) &&
                       (local->same_search(*old) || disk->same_search(*old) || local->same_search(*disk))) {
                Entry combined = local->same_search(*old) ? *disk : *local;
                combined.name = local->name == old->name ? disk->name : local->name;
                apply(id, &combined);
            } else conflicts.push_back(id);
        };
        for (const auto &e : base) compare(e.id, &e, identified(proposal, e.id));
        for (const auto &e : proposal) if (!identified(base, e.id)) compare(e.id, nullptr, &e);
        // The next conditional publication must compare against this exact read,
        // including after a long interactive review or another concurrent save.
        base = std::move(latest);
        advance();
    }

    enum class Choice { Local, Disk, Both };
    bool resolve(Choice choice) {
        const auto *local = local_version();
        if (choice == Choice::Both) {
            auto name = SzpontUI::ProfileIO::trim(copy_name);
            if (!local || !disk_version() || !valid(name, name_limit) || named(merged, name)) return false;
            Entry copy = *local;
            copy.name = name;
            if (collision.empty()) {
                copy.id = new_id();
                if (copy.id.empty() || identified(merged, copy.id)) return false;
                if (target == local->id) target = copy.id;
            }
            apply(copy.id, &copy);
        } else if (!collision.empty()) {
            if (choice == Choice::Local) apply(occupant, nullptr);
            else if (auto prior = identified(base, collision)) {
                Entry restored = *local;
                restored.name = prior->name;
                apply(collision, &restored);
            } else {
                if (target == collision) target = occupant;
                apply(collision, nullptr);
            }
        } else if (choice == Choice::Local) {
            apply(conflicts.back(), local);
        }
        if (collision.empty()) conflicts.pop_back();
        advance();
        return true;
    }

    void accept_limit() {
        for (size_t i = merged.size(); i-- > 0;)
            if (omitted[i]) merged.erase(merged.begin() + i);
        advance();
    }
};

} // namespace SzpontTerminal::SearchBookmarks
