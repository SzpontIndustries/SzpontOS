#pragma once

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
    for (auto &window : a.windows) if (!equal(&window, find_window(b, window.id))) return false;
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
            conflict.title = l && d ? "Window history or selection changed" : "Window closed and edited";
            if (l) conflict.local.windows.push_back(*l);
            if (d) conflict.disk.windows.push_back(*d);
            conflict.both = l && d && out.windows.size() + 2 <= max_windows;
            if (!review.decide(std::move(conflict), choice)) return false;
            if (l && choice != Choice::Disk) out.windows.push_back(*l);
            if (d && choice != Choice::Local) {
                out.windows.push_back(*d);
                if (choice == Choice::Both) {
                    auto &copy = out.windows.back();
                    do copy.id = new_id(); while (visited.count(copy.id) || find_window(local, copy.id) || find_window(disk, copy.id));
                    visited.insert(copy.id);
                }
            }
        }
    }
    if (out.windows.size() > max_windows) {
        Choice choice{};
        if (!review.decide({"Combined session exceeds the window limit", local, disk, false, {}, {}}, choice)) return false;
        out = choice == Choice::Disk ? disk : local;
        return true;
    }
    auto local_active = active_id(local) == active_id(base) ? last_active : active_id(local);
    if (!combine(last_active, local_active, remote_active, active)) {
        Choice choice = Choice::Local;
        if (last_active && find_window(out, active_id(local)) && find_window(out, remote_active) &&
            !review.decide({"Choose the active window", local, disk, false, {}, {}}, choice)) return false;
        active = choice == Choice::Local ? active_id(local) : remote_active;
    }
    if (!find_window(out, active)) active = find_window(out, remote_active) ? remote_active : active_id(local);
    for (size_t i = 0; i < out.windows.size(); ++i) if (out.windows[i].id == active) out.active = i;
    return true;
}
} // namespace Szponter::Session
