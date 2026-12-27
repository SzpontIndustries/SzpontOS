#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace Szponter::Session {

constexpr size_t max_windows = 12, max_history = 32, max_views = 128;
enum class SortBy { Name, Size, Modified, Type };
struct View {
    SortBy by{SortBy::Name};
    bool descending{}, grid{true}, hidden{};
};
struct Location {
    std::vector<std::string> history;
    size_t index{};
};
struct Workspace {
    std::vector<Location> windows;
    size_t active{};
};
using Views = std::vector<std::pair<std::string, View>>;
struct Profile {
    bool restore{true};
    Workspace workspace;
    Views views;
};

inline bool valid(const std::string &path) {
    return !path.empty() && path.front() == '/' && path.size() < 256 &&
           path.find('\0') == std::string::npos && (path == "/" || path.back() != '/');
}

inline void remember(Views &views, const std::string &path, View view) {
    auto it = std::find_if(views.begin(), views.end(), [&](const auto &v) { return v.first == path; });
    if (it != views.end()) views.erase(it);
    if (views.size() == max_views) views.erase(views.begin());
    views.emplace_back(path, view);
}

// All counts, indices and path lengths are single bytes. Length-prefixed
// paths preserve whitespace, newlines and non-UTF8 filenames verbatim.
inline bool load(int fd, Profile &out) {
    struct stat st{};
    constexpr size_t limit = 16 + max_windows * (2 + max_history * 256) + max_views * 257;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
        st.st_size < 8 || static_cast<size_t>(st.st_size) > limit) return false;
    std::string bytes(st.st_size, '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    if (bytes.compare(0, 4, "SZP1")) return false;
    size_t pos = 4;
    auto byte = [&]() -> unsigned { return pos < bytes.size() ? (unsigned char)bytes[pos++] : 256; };
    auto path = [&](std::string &value) {
        unsigned length = byte();
        if (length > bytes.size() - pos) return false;
        value.assign(bytes, pos, length);
        pos += length;
        return valid(value);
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
        std::string key;
        if (flags > 31 || !path(key)) return false;
        remember(out.views, key, {SortBy(flags & 3), bool(flags & 4), bool(flags & 8), bool(flags & 16)});
        if (out.views.size() != i + 1) return false;
    }
    return pos == bytes.size();
}

inline bool write_profile(FILE *file, const Profile &profile) {
    auto &space = profile.workspace;
    std::string bytes = "SZP1";
    auto byte = [&](size_t n) { bytes.push_back(static_cast<char>(n)); };
    auto path = [&](const std::string &value) { byte(value.size()); bytes += value; };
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

struct Changes {
    Views views;
    Workspace workspace;
    bool toggle{}, restore{};
    bool empty() const { return views.empty() && !toggle && workspace.windows.empty(); }

    bool save() const {
        using namespace SzpontUI;
        Profile draft;
        std::string error;
        auto result = ProfileIO::update_profile(name(), draft, load, [&](Profile &current) {
            // Only explicit edits are rebased onto the locked disk snapshot.
            for (auto &[key, view] : views) remember(current.views, key, view);
            if (toggle) current.restore = restore;
            if (!current.restore) current.workspace = {};
            else if (!workspace.windows.empty()) current.workspace = workspace;
            draft = std::move(current);
            return ProfileSave::Saved;
        }, [&](FILE *file) { return write_profile(file, draft); }, error);
        if (result != ProfileSave::Saved) fprintf(stderr, "szponter: %s\n", error.c_str());
        return result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
    }
};

// One outstanding I/O job. No worker ever touches a widget or the live profile.
struct Job {
    pthread_t thread{};
    std::atomic<bool> done{};
    bool started{}, saved{};
    Changes changes;
    Profile loaded;

    static void *run(void *arg) {
        auto &job = *static_cast<Job *>(arg);
        if (job.changes.empty())
            job.loaded = SzpontUI::ProfileIO::read_profile(name(), Profile{}, load);
        else job.saved = job.changes.save();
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
