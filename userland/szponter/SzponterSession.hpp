#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace Szponter::Session {

constexpr size_t max_windows = 12, max_history = 32, max_views = 128;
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
struct Location {
    std::vector<Directory> history;
    size_t index{};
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
};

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

inline bool inspect(const std::string &name, file_version_t &now, bool legacy = false) {
    const char *path = name.c_str();
    if (access(path, R_OK | X_OK)) return false;
    if (legacy) {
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

inline bool confirm(const Directory &entry) {
    file_version_t now{};
    return inspect(entry.path, now) && entry.matches(now);
}

inline void filter(Workspace &space, bool legacy) {
    Workspace kept;
    for (size_t i = 0; i < space.windows.size(); ++i) {
        auto &window = space.windows[i];
        Location result;
        for (size_t j = 0; j < window.history.size(); ++j) {
            auto &entry = window.history[j];
            // SZP1 can supply a starting point, never a back/forward chain.
            if (legacy) {
                if (j != window.index || !inspect(entry.path, entry.identity, true)) continue;
            } else if (!confirm(entry)) continue;
            if (j <= window.index) result.index = result.history.size();
            result.history.push_back(std::move(entry));
        }
        if (result.history.empty()) continue;
        if (i <= space.active) kept.active = kept.windows.size();
        kept.windows.push_back(std::move(result));
    }
    space = std::move(kept);
}

inline void remember(Views &views, const Directory &key, View view) {
    auto it = std::find_if(views.begin(), views.end(), [&](const auto &v) { return v.first.path == key.path; });
    if (it != views.end()) {
        if (it->first.matches(key.identity)) {
            const auto &old = it->second;
            if (!(view.fields & Sort)) view.by = old.by;
            if (!(view.fields & Direction)) view.descending = old.descending;
            if (!(view.fields & Grid)) view.grid = old.grid;
            if (!(view.fields & Hidden)) view.hidden = old.hidden;
            view.fields |= old.fields;
        }
        views.erase(it);
    }
    if (views.size() == max_views) views.erase(views.begin());
    views.emplace_back(key, view);
}

// All counts, indices and path lengths are single bytes. Length-prefixed
// paths preserve whitespace, newlines and non-UTF8 filenames verbatim.
inline bool load(int fd, Profile &out) {
    struct stat st{};
    constexpr size_t limit = 8 + max_windows * (2 + max_history * 280) + max_views * 281;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size < 8 || static_cast<size_t>(st.st_size) > limit) return false;
    std::string bytes(st.st_size, '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    bool legacy = !bytes.compare(0, 4, "SZP1");
    if (!legacy && bytes.compare(0, 4, "SZP2")) return false;
    size_t pos = 4;
    auto byte = [&]() -> unsigned { return pos < bytes.size() ? (unsigned char)bytes[pos++] : 256; };
    auto path = [&](Directory &entry) {
        unsigned length = byte();
        if (length > bytes.size() - pos) return false;
        entry.path.assign(bytes, pos, length);
        pos += length;
        if (!valid(entry.path)) return false;
        if (legacy) return true;
        if (bytes.size() - pos < 24) return false;
        auto &id = entry.identity;
        for (auto field : {&id.filesystem, &id.inode, &id.generation}) {
            *field = 0;
            for (unsigned shift = 0; shift < 64; shift += 8)
                *field |= static_cast<unsigned long>(byte()) << shift;
        }
        return usable(id);
    };
    auto restore = byte(), count = byte(), active = byte(), views = byte();
    if (restore > 1 || count > max_windows || active >= (count ? count : 1) || views > max_views ||
        (!restore && count)) return false;
    out.restore = restore;
    out.workspace.active = active;
    out.workspace.windows.resize(count);
    for (auto &window : out.workspace.windows) {
        auto size = byte();
        window.index = byte();
        if (size > max_history || window.index >= size) return false;
        window.history.resize(size);
        for (auto &entry : window.history) if (!path(entry)) return false;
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
        out.views.clear();
        filter(out.workspace, true);
    }
    return true;
}

inline bool write_profile(FILE *file, const Profile &profile) {
    auto &space = profile.workspace;
    std::string bytes = "SZP2";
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
        byte(window.history.size());
        byte(window.index);
        for (auto &entry : window.history) path(entry);
    }
    for (auto &[key, v] : profile.views) {
        byte(unsigned(v.by) | (v.descending << 2) | (v.grid << 3) | (v.hidden << 4));
        path(key);
    }
    return fwrite(bytes.data(), 1, bytes.size(), file) == bytes.size();
}

inline std::string name() { return "szponter-" + std::to_string(geteuid()); }

using SzpontUI::ProfileRead;
using SzpontUI::ProfileSave;
struct Publication;

struct Changes {
    Views views;
    Workspace workspace;
    bool toggle{}, restore{};
    bool empty() const { return views.empty() && !toggle && workspace.windows.empty(); }

    void merge(Changes newer) {
        for (auto &[key, view] : newer.views) remember(views, key, view);
        if (newer.toggle) {
            toggle = true;
            restore = newer.restore;
        }
        if (toggle && !restore) workspace = {};
        else if (!newer.workspace.windows.empty()) workspace = std::move(newer.workspace);
    }

    ProfileSave save(Publication &pending, Profile &published);
};

// Capture the staged inode, not a lookup after rename which might already
// describe another instance's profile. Directory changes alone are harmless.
struct Publication {
    Directory parent;
    file_version_t version{}, base{};
    Changes frozen;
    bool uncertain{};

    bool active() const { return version.filesystem != 0; }
    bool attached() const {
        file_version_t now{};
        return parent.path == SzpontUI::ProfileIO::profile_directory() &&
               !szpont_lversion(parent.path.c_str(), &now) && parent.matches(now);
    }
    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    }
    bool capture(int fd, const std::string &path) {
        parent.path = SzpontUI::ProfileIO::profile_directory();
        return path == parent.path + "/" + name() + ".conf" &&
               !szpont_lversion(parent.path.c_str(), &parent.identity) &&
               !fversion(fd, &version) && active();
    }
    ProfileSave sync() const {
        const auto path = parent.path + "/" + name() + ".conf";
        auto installed = [&] {
            file_version_t now{};
            return attached() && !szpont_lversion(path.c_str(), &now) && same(version, now);
        };
        int fd = open(parent.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return ProfileSave::PublishedUnsynced;
        file_version_t dir{};
        bool valid = !fversion(fd, &dir) && parent.matches(dir) && installed();
        bool synced = valid && !fsync(fd);
        if (close(fd)) synced = false;
        if (!valid || !installed()) return ProfileSave::Conflict;
        return synced ? ProfileSave::Saved : ProfileSave::PublishedUnsynced;
    }
};

inline ProfileSave Changes::save(Publication &pending, Profile &published) {
    using namespace SzpontUI;
    if (pending.active() && !pending.attached()) return ProfileSave::Conflict;
    ProfileIO::ProfileFile file(name());
    auto state = file.open_locked(true);
    Profile draft;
    Publication next;
    if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &) {
        return !fversion(fd, &next.base) && load(fd, draft);
    });
    if (state == ProfileRead::Conflict) return ProfileSave::Conflict;
    if (state == ProfileRead::Unreadable) return ProfileSave::Failed;

    if (pending.active()) {
        if (!pending.attached()) return ProfileSave::Conflict;
        if (Publication::same(next.base, pending.version)) {
            pending.uncertain = false;
            if (empty()) {
                auto result = pending.sync();
                if (result == ProfileSave::Saved) {
                    published = std::move(draft);
                    pending = {};
                }
                return result;
            }
            // A newer publication also flushes the older rename. Its edits
            // are already in draft, so never apply the frozen batch twice.
        } else if (pending.uncertain && Publication::same(next.base, pending.base)) {
            pending.frozen.merge(std::move(*this));
            *this = std::move(pending.frozen);
            pending = {};
        } else {
            // Another writer superseded the publication. Never replay an old
            // restore switch or acknowledge a barrier for a different inode.
            pending = {};
            return ProfileSave::Conflict;
        }
    }

    for (auto &[key, view] : views)
        if (confirm(key)) remember(draft.views, key, view);
    if (toggle) draft.restore = restore;
    if (!draft.restore) draft.workspace = {};
    else if (!workspace.windows.empty()) draft.workspace = workspace;
    std::string error;
    auto result = file.publish([&](FILE *out) { return write_profile(out, draft); },
        [&](const std::string &path, int fd) { return next.capture(fd, path); },
        error, ProfileIO::reader(published, load));
    if (result != ProfileSave::Saved) fprintf(stderr, "szponter: %s\n", error.c_str());
    if (result == ProfileSave::Saved) {
        pending = {};
        *this = {};
    } else if (result == ProfileSave::PublishedUnsynced || result == ProfileSave::Indeterminate) {
        next.uncertain = result == ProfileSave::Indeterminate;
        next.frozen = std::move(*this);
        *this = {};
        pending = std::move(next);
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
    Profile loaded;

    ProfileSave read() {
        // A previous process may have exited after rename but before fsync.
        // Confirm the exact file we restore while its shared lock is held.
        SzpontUI::ProfileIO::ProfileFile file(name());
        auto state = file.open_locked(false);
        Publication observed;
        Profile current;
        if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &path) {
            return observed.capture(fd, path) && load(fd, current);
        });
        if (state == ProfileRead::Missing) return ProfileSave::Saved;
        if (state != ProfileRead::Loaded)
            return state == ProfileRead::Conflict ? ProfileSave::Conflict : ProfileSave::Failed;
        auto status = observed.sync();
        if (status == ProfileSave::Conflict) return status;
        loaded = std::move(current);
        if (status == ProfileSave::PublishedUnsynced) publication = std::move(observed);
        return status;
    }

    static void *run(void *arg) {
        auto &job = *static_cast<Job *>(arg);
        if (job.reading) {
            for (int attempt = 0; attempt < 3; ++attempt) {
                job.result = job.read();
                if (job.result != ProfileSave::Conflict) break;
            }
            if (job.restoring) filter(job.loaded.workspace, false);
        } else job.result = job.changes.save(job.publication, job.loaded);
        job.done = true;
        return nullptr;
    }
    void start() {
        started = !pthread_create(&thread, nullptr, run, this);
        if (!started) run(this);
    }
    void join() {
        if (started) pthread_join(thread, nullptr);
        started = false;
    }
    ~Job() { join(); }
};

} // namespace Szponter::Session
