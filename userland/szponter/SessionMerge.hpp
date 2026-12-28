#pragma once

#include "Locale.hpp"

#include "SessionJournal.hpp"
#include <algorithm>
#include <atomic>
#include <optional>
#include <set>
#include <unistd.h>
#include <vector>

namespace Szponter::Session {

enum class SortBy { Name, Size, Modified, Type };
enum Field : unsigned { Sort = 1, Direction = 2, Grid = 4, Hidden = 8, All = 15 };
struct View {
    SortBy by{SortBy::Name};
    bool descending{}, grid{true}, hidden{};
    unsigned fields{All}; // Transient dirty mask; disk entries are complete snapshots.
};
struct Directory {
    std::string path;
    file_version_t identity{};

    bool matches(const file_version_t &other) const {
        return identity.filesystem == other.filesystem && identity.inode == other.inode &&
               identity.generation == other.generation;
    }
};
struct Entry : Directory {
    bool deferred{};
    std::vector<Directory> selection{}; // Child names and object identities, cursor first.
    Entry() = default;
    Entry(std::string name, file_version_t id) : Directory{std::move(name), id} {}
};
struct Location {
    std::vector<Entry> history;
    size_t index{};
    unsigned long id{};
    bool pending() const {
        return std::any_of(history.begin(), history.end(), [](const auto &e) { return e.deferred; });
    }
};
struct Workspace {
    std::vector<Location> windows;
    size_t active{};
};
using Views = std::vector<std::pair<Directory, View>>;
struct Profile {
    bool restore{true};
    Workspace workspace;
    Views views;
    bool needs_migration{};
};

inline unsigned long new_id() {
    unsigned long id{};
    if (getentropy(&id, sizeof(id))) {
        static std::atomic<unsigned long> serial{};
        id = (static_cast<unsigned long>(getpid()) << 32) | ++serial;
    }
    return id | (1UL << 63); // low IDs are reserved for migrated windows
}

inline const Location *find_window(const Workspace &space, unsigned long id) {
    for (auto &window : space.windows) if (window.id == id) return &window;
    return nullptr;
}

inline bool operator==(const Directory &a, const Directory &b) {
    return a.path == b.path && a.matches(b.identity);
}
inline bool operator==(const Entry &a, const Entry &b) {
    return static_cast<const Directory &>(a) == b && a.deferred == b.deferred && a.selection == b.selection;
}
inline bool equal(const Location *a, const Location *b) {
    return a == b || (a && b && a->index == b->index && a->history == b->history);
}

template<class T>
inline bool combine(const T &base, const T &local, const T &disk, T &result) {
    if (local == base) result = disk;
    else if (disk == base || disk == local) result = local;
    else return false;
    return true;
}

// Navigation can extend or truncate a branch while the other instance
// repairs a retained entry or changes its selection. Never attach children
// to a different object, or drop an edited entry from a discarded branch.
inline bool combine_history(const Location &base, const Location &local, const Location &disk, Location &out) {
    size_t count{};
    if (!combine(base.history.size(), local.history.size(), disk.history.size(), count) ||
        !combine(base.index, local.index, disk.index, out.index) || out.index >= count) return false;
    // A new branch can replace the current entry without changing its index.
    // Do not silently move the cursor away from either navigation in that case.
    auto moved = [&](const Location &side) {
        return side.index != base.index ||
               !(static_cast<const Directory &>(side.history[side.index]) == base.history[base.index]);
    };
    if (local.index != disk.index && moved(local) && moved(disk)) return false;
    out.id = local.id;
    for (size_t i = 0; i < std::max(count, base.history.size()); ++i) {
        bool l = i < local.history.size(), d = i < disk.history.size();
        if (i >= count) {
            if ((l && !(local.history[i] == base.history[i])) || (d && !(disk.history[i] == base.history[i]))) return false;
        } else if (i >= base.history.size()) {
            if (l && d && !(local.history[i] == disk.history[i])) return false;
            out.history.push_back(l ? local.history[i] : disk.history[i]);
        } else {
            auto &b = base.history[i], &a = local.history[i], &r = disk.history[i];
            Entry e;
            if (!combine<Directory>(b, a, r, e) || !combine(b.selection, a.selection, r.selection, e.selection) ||
                (!e.selection.empty() && ((!e.matches(a.identity) && e.selection == a.selection) ||
                                          (!e.matches(r.identity) && e.selection == r.selection)))) return false;
            if (!e.matches(b.identity) || e.path != b.path)
                e.deferred = static_cast<const Directory &>(e) == a ? a.deferred : r.deferred;
            else combine(b.deferred, a.deferred, r.deferred, e.deferred);
            out.history.push_back(std::move(e));
        }
    }
    return true;
}

enum class Choice { Local, Disk, Both };
struct Conflict {
    std::string title;
    Workspace local, disk;
    bool both{};
    std::string local_detail, disk_detail;
};

// Answers refer to one immutable local batch and one exact disk revision.
struct Review {
    file_version_t revision{};
    std::vector<Choice> answers;
    std::optional<Conflict> question;
    size_t step{};

    void begin(file_version_t current) {
        if (!same(current, revision)) answers.clear();
        revision = current;
        step = 0;
        question.reset();
    }
    bool decide(Conflict conflict, Choice &choice) {
        if (step < answers.size()) {
            choice = answers[step++];
            return true;
        }
        question = std::move(conflict);
        return false;
    }
};

inline unsigned long active_id(const Workspace &space) {
    return space.windows.empty() ? 0 : space.windows[space.active].id;
}

inline bool same_layout(const Workspace &a, const Workspace &b) {
    if (active_id(a) != active_id(b) || a.windows.size() != b.windows.size()) return false;
    for (size_t i = 0; i < a.windows.size(); ++i)
        if (a.windows[i].id != b.windows[i].id || !equal(&a.windows[i], &b.windows[i])) return false;
    return true;
}

// Merge relative order rather than absolute indices: insertions and closures
// shift indices but do not move any surviving pair. Disk order breaks ties
// between unrelated insertions. A cycle means the moves cannot coexist.
inline bool merge_order(const Workspace &base, const Workspace &local, const Workspace &disk,
                        Workspace &out, Review &review) {
    using Id = unsigned long;
    auto position = [](const Workspace &space, Id id) {
        for (size_t i = 0; i < space.windows.size(); ++i)
            if (space.windows[i].id == id) return int(i);
        return -1;
    };
    const auto n = out.windows.size();
    std::vector<std::set<size_t>> before(n);
    bool incompatible = false;
    for (size_t i = 0; i < n; ++i) for (size_t j = i + 1; j < n; ++j) {
        auto relation = [&](const Workspace &space) {
            int a = position(space, out.windows[i].id), b = position(space, out.windows[j].id);
            return a < 0 || b < 0 ? 0 : a < b ? 1 : -1;
        };
        int l = relation(local), d = relation(disk), order = l ? l : d;
        if (l && d && !combine(relation(base), l, d, order)) incompatible = true;
        if (order > 0) before[j].insert(i);
        if (order < 0) before[i].insert(j);
    }
    std::vector<size_t> indices;
    while (!incompatible && indices.size() < n) {
        size_t next = 0;
        while (next < n && !before[next].empty()) ++next;
        if (next == n) break;
        indices.push_back(next);
        for (auto &deps : before) deps.erase(next);
        before[next].insert(n);
    }
    if (indices.size() != n) {
        Choice choice{};
        if (!review.decide({tr("Window order", "Kolejność okien"), local, disk, false, {}, {}}, choice)) return false;
        indices.clear();
        auto &preferred = choice == Choice::Local ? local : disk;
        for (auto &window : preferred.windows) {
            int i = position(out, window.id);
            if (i >= 0) indices.push_back(i);
        }
        for (size_t i = 0; i < n; ++i)
            if (position(preferred, out.windows[i].id) < 0) indices.push_back(i);
    }
    std::vector<Location> sorted;
    for (auto i : indices) sorted.push_back(std::move(out.windows[i]));
    out.windows = std::move(sorted);
    return true;
}

// The last captured widget state is the common ancestor for window edits.
// After accepting a peer's layout the live widgets may still differ from it:
// unchanged windows must follow disk, not replay stale widget snapshots.
inline bool merge_workspace(const Workspace &base, const Workspace &local, const Workspace &disk,
                            Workspace &out, Review &review, unsigned long last_active) {
    out = {};
    std::set<unsigned long> visited;
    unsigned long active{}, remote_active = active_id(disk);
    std::vector<std::pair<unsigned long, Location>> copies;
    for (auto source : {&disk, &local}) for (auto &window : source->windows) {
        auto id = window.id;
        if (!visited.insert(id).second) continue;
        auto b = find_window(base, id), l = find_window(local, id), d = find_window(disk, id);
        Location merged;
        if (equal(l, b) || equal(l, d)) {
            if (d) out.windows.push_back(*d);
        } else if (equal(d, b)) {
            if (l) out.windows.push_back(*l);
        } else if (b && l && d && combine_history(*b, *l, *d, merged)) {
            out.windows.push_back(std::move(merged));
        } else {
            Choice choice{};
            Conflict conflict{};
            conflict.title = l && d ? tr("Window history or selection changed", "Zmieniono historię okna lub zaznaczenie") : tr("Window closed and edited", "Okno zamknięte i zmienione");
            if (l) conflict.local.windows.push_back(*l);
            if (d) conflict.disk.windows.push_back(*d);
            conflict.both = l && d && out.windows.size() + copies.size() + 2 <= max_windows;
            if (!review.decide(std::move(conflict), choice)) return false;
            if (l && choice != Choice::Disk) out.windows.push_back(*l);
            if (d && choice != Choice::Local) {
                if (choice == Choice::Both) {
                    copies.emplace_back(id, *d);
                    auto &copy = copies.back().second;
                    do copy.id = new_id(); while (visited.count(copy.id) || find_window(local, copy.id) || find_window(disk, copy.id));
                    visited.insert(copy.id);
                    if (remote_active == id) remote_active = copy.id;
                } else out.windows.push_back(*d);
            }
        }
    }
    if (out.windows.size() + copies.size() > max_windows) {
        Choice choice{};
        if (!review.decide({tr("Combined session exceeds the window limit", "Scalona sesja przekracza limit okien"), local, disk, false, {}, {}}, choice)) return false;
        out = choice == Choice::Disk ? disk : local;
        return true;
    }
    if (!merge_order(base, local, disk, out, review)) return false;
    for (auto &[id, copy] : copies) {
        auto it = std::find_if(out.windows.begin(), out.windows.end(), [id](const auto &w) { return w.id == id; });
        out.windows.insert(it + 1, std::move(copy));
    }
    auto local_active = active_id(local) == active_id(base) ? last_active : active_id(local);
    if (!combine(last_active, local_active, remote_active, active)) {
        Choice choice = Choice::Local;
        if (last_active && find_window(base, local_active) && find_window(base, remote_active) &&
            find_window(out, local_active) && find_window(out, remote_active) &&
            !review.decide({tr("Choose the active window", "Wybierz aktywne okno"), local, disk, false, {}, {}}, choice)) return false;
        active = choice == Choice::Local ? active_id(local) : remote_active;
    }
    if (!find_window(out, active)) active = find_window(out, remote_active) ? remote_active : active_id(local);
    for (size_t i = 0; i < out.windows.size(); ++i) if (out.windows[i].id == active) out.active = i;
    return true;
}
} // namespace Szponter::Session
