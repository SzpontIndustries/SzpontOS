#pragma once

#include "SearchBookmarks.hpp"
#include <algorithm>

namespace SzpontTerminal::SearchBookmarks {

// SZS1 names are unique. Compare the query and its interpretation as a unit:
// combining regex flags from one writer with another writer's text is unsafe.
struct Merge {
    enum class Step { Publish, Conflict, CopyName, Limit } step{Step::Publish};
    Catalog base, proposal, merged;
    std::vector<std::string> conflicts;
    std::vector<bool> omitted;
    std::string target, copy_name;
    size_t row{}, local_offset{}, disk_offset{};

    const std::string &key() const { return conflicts.back(); }
    size_t kept() const { return std::count(omitted.begin(), omitted.end(), false); }

    void apply(const std::string &name, const Entry *value) {
        auto it = std::find_if(merged.begin(), merged.end(), [&](const Entry &e) { return e.name == name; });
        if (it == merged.end()) {
            if (value) merged.push_back(*value);
        } else if (value) *it = *value;
        else merged.erase(it);
    }

    void advance() {
        local_offset = disk_offset = row = 0;
        copy_name.clear();
        if (!conflicts.empty()) step = Step::Conflict;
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
        auto compare = [&](const std::string &name, const Entry *old, const Entry *local) {
            auto disk = named(latest, name);
            auto same = [](const Entry *a, const Entry *b) { return a && b ? *a == *b : a == b; };
            if (same(local, old) || same(local, disk)) return;
            if (same(disk, old)) apply(name, local);
            else conflicts.push_back(name);
        };
        for (const auto &e : base) compare(e.name, &e, named(proposal, e.name));
        for (const auto &e : proposal) if (!named(base, e.name)) compare(e.name, nullptr, &e);
        // The next conditional publication must compare against this exact read,
        // including after a long interactive review or another concurrent save.
        base = std::move(latest);
        advance();
    }

    enum class Choice { Local, Disk, Both };
    bool resolve(Choice choice) {
        const auto *local = named(proposal, key());
        if (choice == Choice::Local) apply(key(), local);
        if (choice == Choice::Both) {
            auto name = SzpontUI::ProfileIO::trim(copy_name);
            if (!local || !named(base, key()) || !valid(name, name_limit) ||
                named(merged, name) || named(proposal, name)) return false;
            merged.push_back(*local);
            merged.back().name = name;
            if (target == key()) target = name;
        }
        conflicts.pop_back();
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
