/* SzpontCalc worksheet relocation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "szpontcalc_watch.hpp"

namespace CalcDocument {

struct Locations {
    std::vector<Target> matches;
    std::string status;
};

// Only inspect metadata in the original directory. Multiple hard links are
// separate choices; a partial search must never imply a unique match.
inline Locations locate(const Target &source) {
    Locations result;
    auto path = folder(source.path);
    file_version_t parent{};
    if (!source.version || szpont_lversion(path.c_str(), &parent) || !same(parent, source.parent))
        return {{}, Msg::original_folder_missing_or_replaced()};
    auto dir = opendir(path.c_str());
    if (!dir) return {{}, Msg::cannot_search_original_folder()};
    if (path != "/") path += '/';
    result.status = Msg::search_limit_reached_use_locate();
    for (size_t i = 0; i < 512 && result.matches.size() < 16; ++i) {
        errno = 0;
        auto entry = readdir(dir);
        if (!entry) {
            result.status = errno ? Msg::folder_search_incomplete() : result.matches.empty() ?
                Msg::original_not_found_in_this() : Msg::select_the_new_name();
            break;
        }
        std::string name = entry->d_name;
        if (name == "." || name == ".." || !SzpontUI::Utf8::valid(name)) continue;
        auto candidate = path + name;
        file_version_t version{};
        if (candidate == source.path || szpont_lversion(candidate.c_str(), &version) ||
            !same(version, *source.version)) continue;
        result.matches.push_back({std::move(candidate), parent, version});
    }
    closedir(dir);
    return result;
}

enum class Relation { Original, Modified, Copy, Unrelated };

inline Relation classify(const Snapshot &local, const Snapshot &disk, bool corrected) {
    if (same(*local.target.version, *disk.target.version))
        return local.target.version->changes == disk.target.version->changes &&
               (!local.base || local.base == disk.base) ? Relation::Original : Relation::Modified;
    // A matching name or a few common calculations do not establish identity.
    if (local.base && local.base == disk.base && !corrected) return Relation::Copy;
    return Relation::Unrelated;
}

enum class MoveState { Ready, Changed, Unavailable, Ambiguous, Foreign, Occupied, Damaged };

struct ProjectMove {
    Target from{}, to{}, draft{};
    MoveState state = MoveState::Unavailable;
    bool selected{}, pinned{};
    std::string detail;

    bool eligible() const { return state == MoveState::Ready || state == MoveState::Changed; }

    Target binding() const {
        // Keep the original counter even when the user accepts a changed file.
        // Save must still compare that version against the draft's base.
        return {to.path, to.parent, from.version};
    }
};

inline bool plain_path(const std::string &path) {
    if (path.empty() || path.front() != '/' || path.size() > 4096 ||
        path.find('\0') != path.npos || !SzpontUI::Utf8::valid(path)) return false;
    auto full = path + '/';
    return full.find("//") == path.npos && full.find("/./") == path.npos && full.find("/../") == path.npos;
}

// Inspect only the exact relative path. A directory link at any depth can
// otherwise silently redirect part of a project outside the chosen root.
inline MoveState inspect_move(ProjectMove &move) {
    const auto &path = move.to.path;
    if (!plain_path(path) || !plain_path(move.from.path) || path == move.from.path || !move.from.version)
        return MoveState::Unavailable;
    struct stat st{};
    for (size_t end = path.find('/', 1); ; end = path.find('/', end + 1)) {
        if (lstat(path.substr(0, end).c_str(), &st)) return MoveState::Unavailable;
        if (S_ISLNK(st.st_mode)) return MoveState::Ambiguous;
        if (end == path.npos) break;
        if (!S_ISDIR(st.st_mode)) return MoveState::Unavailable;
    }
    auto disk = observe(path);
    if (disk.error) return MoveState::Unavailable;
    if (disk.links != 1) return MoveState::Ambiguous;
    if (!same(disk.file, *move.from.version)) return MoveState::Foreign;
    if (move.to.version && !disk.matches(move.to)) return MoveState::Unavailable;
    move.to = {path, disk.parent, disk.file};
    return disk.file.changes == move.from.version->changes ? MoveState::Ready : MoveState::Changed;
}

// Built on the ordered I/O executor. Only small binding records cross back to
// the window; each private snapshot is leased and released independently.
struct ProjectPlan {
    static constexpr size_t limit = 256;
    std::vector<ProjectMove> moves;
    size_t skipped{};

    template<class Registry>
    void build(const Registry &recent, const std::string &old_root, const std::string &new_root,
               const file_version_t &approved) {
        auto prefix = old_root + '/';
        auto add = [&](ProjectMove move) {
            if (move.from.path.compare(0, prefix.size(), prefix)) return;
            if (moves.size() == limit) { ++skipped; return; }
            move.to.path = (new_root == "/" ? "" : new_root) + move.from.path.substr(old_root.size());
            move.state = inspect_move(move);
            if (!move.draft.version) {
                for (const auto &entry : recent.entries)
                    if (entry.target.path == move.to.path) move.state = MoveState::Occupied;
            }
            move.selected = move.state == MoveState::Ready;
            moves.push_back(std::move(move));
        };
        for (const auto &entry : recent.entries) {
            ProjectMove move;
            move.from = entry.target;
            move.pinned = entry.pinned;
            add(std::move(move));
        }
        std::vector<Target> files;
        if (!Draft::scan(files)) ++skipped;
        for (const auto &file : files) {
            Draft lease;
            Snapshot snapshot;
            if (!lease.acquire(file, snapshot)) { ++skipped; continue; }
            ProjectMove move;
            move.from = snapshot.target;
            move.draft = file;
            move.detail = Msg::row_count(snapshot.records.size()) + " · " + file.path.substr(file.path.rfind('/') + 1);
            if (snapshot.review) move.detail = Msg::merge_detail() + move.detail;
            if (snapshot.history_lost) move.detail += Msg::damaged_undo_history_detail();
            add(std::move(move));
        }
        file_version_t root{};
        if (szpont_lversion(new_root.c_str(), &root) || !same(root, approved)) moves.clear();
    }
};
} // namespace CalcDocument
