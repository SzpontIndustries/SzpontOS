#pragma once

#include "Locale.hpp"

#include "SessionMerge.hpp"
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace Szponter::Session {

inline bool valid(const std::string &path) {
    return !path.empty() && path.front() == '/' && path.size() < 256 &&
           path.find('\0') == std::string::npos && (path == "/" || path.back() != '/');
}

inline bool usable(const file_version_t &id) {
    return id.inode && (!id.filesystem || id.generation);
}

// Keep the same fallback representation as Scan on unversioned filesystems.
inline int identify(int fd, file_version_t &id) {
    if (!fversion(fd, &id)) return 0;
    if (errno != ENOTSUP && errno != ENOSYS) return errno;
    struct stat st{};
    if (fstat(fd, &st)) return errno;
    if (!S_ISDIR(st.st_mode)) return ENOTDIR;
    id = {0, st.st_ino, st.st_dev, 0};
    return 0;
}

inline bool inspect(const std::string &name, file_version_t &now, bool canonical_only = false) {
    const char *path = name.c_str();
    if (access(path, R_OK | X_OK)) return false;
    if (canonical_only) {
        char *canonical = realpath(path, nullptr);
        if (!canonical) return false;
        bool exact = name == canonical;
        free(canonical);
        if (!exact) return false;
    }
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    int error = identify(fd, now);
    return !close(fd) && !error && usable(now);
}

inline bool confirm(const Directory &entry, bool canonical_only = false) {
    file_version_t now{};
    return inspect(entry.path, now, canonical_only) && entry.matches(now);
}

inline void remember(Views &views, const Directory &key, View view) {
    auto it = std::find_if(views.begin(), views.end(), [&](const auto &v) {
        return v.first.path == key.path && v.first.matches(key.identity);
    });
    if (it != views.end()) {
        const auto &old = it->second;
        if (!(view.fields & Sort)) view.by = old.by;
        if (!(view.fields & Direction)) view.descending = old.descending;
        if (!(view.fields & Grid)) view.grid = old.grid;
        if (!(view.fields & Hidden)) view.hidden = old.hidden;
        view.fields |= old.fields;
        views.erase(it);
    }
    if (views.size() == max_views) views.erase(views.begin());
    views.emplace_back(key, view);
}

// All counts, indices and path lengths are single bytes. Length-prefixed
// paths preserve whitespace, newlines and non-UTF8 filenames verbatim.
inline bool decode(const std::string &bytes, Profile &out) {
    if (bytes.size() < 8 || bytes.size() > profile_limit) return false;
    bool legacy = !bytes.compare(0, 4, "SZP1");
    bool stable = !bytes.compare(0, 4, "SZP4");
    bool extended = stable || !bytes.compare(0, 4, "SZP3");
    if (!legacy && !extended && bytes.compare(0, 4, "SZP2")) return false;
    size_t pos = 4;
    auto byte = [&]() -> unsigned { return pos < bytes.size() ? (unsigned char)bytes[pos++] : 256; };
    auto path = [&](Directory &entry, bool child = false, bool unbound = false) {
        unsigned length = byte();
        if (length > bytes.size() - pos) return false;
        entry.path.assign(bytes, pos, length);
        pos += length;
        if (child) {
            if (!length || entry.path == "." || entry.path == ".." || entry.path.find('/') != std::string::npos ||
                entry.path.find('\0') != std::string::npos) return false;
        } else if (!valid(entry.path)) return false;
        if (legacy) return true;
        if (bytes.size() - pos < 24) return false;
        auto &id = entry.identity;
        for (auto field : {&id.filesystem, &id.inode, &id.generation}) {
            *field = 0;
            for (unsigned shift = 0; shift < 64; shift += 8)
                *field |= static_cast<unsigned long>(byte()) << shift;
        }
        return usable(id) || (unbound && !id.filesystem && !id.inode && !id.generation);
    };
    auto restore = byte(), count = byte(), active = byte(), views = byte();
    if (restore > 1 || count > max_windows || active >= (count ? count : 1) || views > max_views ||
        (!restore && count)) return false;
    out = {};
    out.needs_migration = !stable;
    out.restore = restore;
    out.workspace.active = active;
    out.workspace.windows.resize(count);
    std::set<unsigned long> ids;
    for (auto &window : out.workspace.windows) {
        // Independent readers of the same legacy layout must assign identical IDs.
        if (!stable) window.id = ids.size() + 1;
        else {
            if (bytes.size() - pos < 8) return false;
            for (unsigned shift = 0; shift < 64; shift += 8)
                window.id |= static_cast<unsigned long>(byte()) << shift;
        }
        if (!window.id || !ids.insert(window.id).second) return false;
        auto size = byte();
        window.index = byte();
        if (size > max_history || window.index >= size) return false;
        window.history.resize(size);
        for (auto &entry : window.history) {
            auto deferred = extended ? byte() : 0;
            if (deferred > 1 || !path(entry, false, deferred)) return false;
            entry.deferred = deferred;
            auto count = extended ? byte() : 0;
            if (count > max_selection || (count && !usable(entry.identity))) return false;
            entry.selection.resize(count);
            for (auto &child : entry.selection) if (!path(child, true)) return false;
        }
    }
    for (unsigned i = 0; i < views; ++i) {
        auto flags = byte();
        Directory key;
        if (flags > 31 || !path(key)) return false;
        remember(out.views, key, {SortBy(flags & 3), bool(flags & 4), bool(flags & 8), bool(flags & 16)});
        if (out.views.size() != i + 1) return false;
    }
    if (pos != bytes.size()) return false;
    if (legacy) {
        // SZP1 stored preferences by path. Bind only canonical, accessible
        // directories just as for the starting location of each window.
        Views bound;
        for (auto &[key, view] : out.views)
            if (inspect(key.path, key.identity, true)) remember(bound, key, view);
        out.views = std::move(bound);
        // Only the canonical starting point of SZP1 can be bound automatically.
        for (auto &window : out.workspace.windows) {
            for (auto &entry : window.history) entry.deferred = true;
            auto &start = window.history[window.index];
            file_version_t id{};
            if (inspect(start.path, id, true)) { start.identity = id; start.deferred = false; }
        }
    }
    return true;
}

inline bool load(int fd, Profile &out) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size < 8 || static_cast<size_t>(st.st_size) > profile_limit) return false;
    std::string bytes(st.st_size, '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    return decode(bytes, out);
}

inline std::string encode(const Profile &profile) {
    auto &space = profile.workspace;
    std::string bytes = "SZP4";
    auto byte = [&](size_t n) { bytes.push_back(static_cast<char>(n)); };
    auto path = [&](const Directory &entry) {
        byte(entry.path.size());
        bytes += entry.path;
        // Little-endian object identity only. Child edits advance changes.
        const auto &id = entry.identity;
        for (auto field : {id.filesystem, id.inode, id.generation})
            for (unsigned shift = 0; shift < 64; shift += 8) byte(field >> shift);
    };
    byte(profile.restore);
    byte(space.windows.size());
    byte(space.active);
    byte(profile.views.size());
    for (auto &window : space.windows) {
        for (unsigned shift = 0; shift < 64; shift += 8) byte(window.id >> shift);
        byte(window.history.size());
        byte(window.index);
        for (auto &entry : window.history) {
            byte(entry.deferred);
            path(entry);
            byte(entry.selection.size());
            for (auto &child : entry.selection) path(child);
        }
    }
    for (auto &[key, v] : profile.views) {
        byte(unsigned(v.by) | (v.descending << 2) | (v.grid << 3) | (v.hidden << 4));
        path(key);
    }
    return bytes;
}

inline std::string name() { return "szponter-" + std::to_string(geteuid()); }

struct Changes {
    Views views;
    Workspace workspace;
    bool toggle{}, restore{};
    bool empty() const { return views.empty() && !toggle && workspace.windows.empty(); }

    Profile base;
    Workspace previous;
    Review review;
    ProfileSave save(Publication &pending, Profile &published);
};

inline View lookup_view(const Views &views, const Directory &key) {
    for (auto &item : views) if (item.first == key) return item.second;
    return {};
}

inline ProfileSave Changes::save(Publication &cursor, Profile &published) {
    review.question.reset();
    SessionJournal journal(cursor, name());
    auto parent = journal.check_parent();
    if (parent != ProfileSave::Saved) return parent;
    SzpontUI::ProfileIO::ProfileFile file(name());
    auto state = file.open_locked(true);
    if (state != ProfileRead::Loaded)
        return state == ProfileRead::Conflict ? ProfileSave::Conflict : ProfileSave::Failed;
    if (!journal.pin()) return ProfileSave::Conflict;

    // Startup, timer retries and shutdown all resolve the on-disk intent
    // before merging any newer edits into the winning snapshot.
    auto validate = [](const std::string &bytes) {
        Profile check;
        return bytes.compare(0, 4, "SZP1") && decode(bytes, check);
    };
    file_version_t current{};
    auto recover_and_read = [&](Profile &out) {
        auto result = journal.recover(validate);
        if (result != ProfileSave::Saved && result != ProfileSave::PublishedUnsynced) return result;
        current = {};
        Profile snapshot;
        state = file.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &current) && load(fd, snapshot);
        });
        if (state == ProfileRead::Conflict) return ProfileSave::Conflict;
        if (state == ProfileRead::Unreadable) return ProfileSave::Failed;
        if (result == ProfileSave::Saved && !journal.settled(current)) return ProfileSave::Conflict;
        out = std::move(snapshot);
        return result;
    };
    auto result = recover_and_read(published);
    if (!empty() && result == ProfileSave::Saved) {
        // An interrupted write may already have been published by recovery.
        // In particular, never duplicate a previously accepted Keep both.
        bool own = cursor.local.filesystem && same(current, cursor.local);
        auto draft = published;
        review.begin(current);
        if (!own) {
            for (auto &[key, edit] : views) {
                auto local = edit;
                auto original = lookup_view(base.views, key);
                auto disk = lookup_view(published.views, key);
                if (local.fields & Sort) {
                    if (!combine(original.by, edit.by, disk.by, local.by)) {
                        const char *labels[] = {tr("Name", "Nazwa"), tr("Size", "Rozmiar"), tr("Modified", "Zmiana"), tr("Type", "Typ")};
                        Choice choice{};
                        if (!review.decide({tr("Sort order", "Kolejność sortowania"), {}, {}, false,
                                            std::string(labels[unsigned(edit.by)]) + " · " + key.path,
                                            std::string(labels[unsigned(disk.by)]) + " · " + key.path}, choice))
                            return ProfileSave::Conflict;
                        if (choice == Choice::Disk) local.by = disk.by;
                    }
                }
                if (!(local.fields & Sort)) local.by = disk.by;
                if (!(local.fields & Direction) || local.descending == original.descending) local.descending = disk.descending;
                if (!(local.fields & Grid) || local.grid == original.grid) local.grid = disk.grid;
                if (!(local.fields & Hidden) || local.hidden == original.hidden) local.hidden = disk.hidden;
                local.fields = All;
                if (confirm(key)) remember(draft.views, key, local);
            }
            if (toggle && restore != base.restore) draft.restore = restore;
            bool disabling = toggle && !restore && published.restore && !same_layout(base.workspace, published.workspace);
            bool disabled = base.restore && !published.restore && !workspace.windows.empty() && !same_layout(previous, workspace);
            if (disabling || disabled) {
                Choice choice{};
                if (!review.decide({tr("Restore disabled while windows changed", "Wyłączono przywracanie podczas zmiany okien"), workspace, published.workspace, false,
                                    tr("Restore disabled", "Przywracanie wyłączone"), tr("Restore disabled", "Przywracanie wyłączone")}, choice)) return ProfileSave::Conflict;
                if (choice == Choice::Local) {
                    draft.restore = !disabling;
                    draft.workspace = workspace;
                } else draft.restore = published.restore;
            } else if (!draft.restore) draft.workspace = {};
            else if (!workspace.windows.empty()) {
                if (!merge_workspace(previous, workspace, published.workspace, draft.workspace, review,
                                     active_id(base.workspace)))
                    return ProfileSave::Conflict;
            }
        }
        auto data = encode(draft);
        if (!validate(data)) return ProfileSave::Failed;
        if (published.needs_migration || data != encode(published)) {
            result = journal.prepare(current, data);
            if (result != ProfileSave::Saved) return result;
            result = recover_and_read(published);
            // Keep the dirty masks until the journal confirms this batch.
            if (result != ProfileSave::Saved) return result;
            if (!same(current, cursor.local)) return ProfileSave::Conflict;
        }
        if (!journal.settled(current)) return ProfileSave::Conflict;
        review = {};
        cursor.local = {};
    }
    if (result == ProfileSave::Saved || (empty() && result == ProfileSave::PublishedUnsynced)) {
        cursor.seen = current;
        cursor.observed = true;
    }
    return result;
}

// One outstanding I/O job. No worker ever touches a widget or the live profile.
struct Job {
    pthread_t thread{};
    std::atomic<bool> done{};
    bool started{}, reading{}, restoring{};
    ProfileSave result{ProfileSave::Failed};
    Changes changes;
    Publication publication;
    Profile loaded, original;

    static void *run(void *arg) {
        auto &job = *static_cast<Job *>(arg);
        for (int attempt = 0; attempt < 3; ++attempt) {
            job.result = job.changes.save(job.publication, job.loaded);
            if (job.result == ProfileSave::Saved || job.result == ProfileSave::Failed ||
                job.changes.review.question || (!job.reading && job.result != ProfileSave::Conflict)) break;
        }
        if (job.reading) job.original = job.loaded;
        if (job.restoring) {
            for (auto &window : job.loaded.workspace.windows)
                for (auto &entry : window.history)
                    entry.deferred = !confirm(entry);
        }
        job.done = true;
        return nullptr;
    }
    void start() {
        done = false;
        result = ProfileSave::Failed;
        started = !pthread_create(&thread, nullptr, run, this);
        if (!started) done = true;
    }
    void join() {
        if (started) pthread_join(thread, nullptr);
        started = false;
    }
    ~Job() { join(); }
};

} // namespace Szponter::Session
