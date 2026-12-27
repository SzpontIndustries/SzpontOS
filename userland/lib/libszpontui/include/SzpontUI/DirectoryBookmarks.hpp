#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace SzpontUI::DirectoryBookmarks {

inline bool valid_bookmark(const std::string &path) {
    return !path.empty() && path.front() == '/' && path.size() < 256 &&
           path.find_first_of("\r\n\0", 0, 3) == std::string::npos;
}

inline bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

enum class State { Unverified, Available, Missing, Replaced };
struct Entry {
    std::string path;
    file_version_t identity{};
    State state{State::Unverified};

    bool operator==(const Entry &other) const {
        return path == other.path && same(identity, other.identity) && state == other.state;
    }
    bool operator==(const std::string &name) const { return path == name; }
    std::string title() const {
        auto name = path == "/" ? path : path.substr(path.find_last_of('/') + 1);
        if (state == State::Unverified) return "Unverified: " + name;
        if (state == State::Missing) return "Unavailable: " + name;
        if (state == State::Replaced) return "Changed: " + name;
        return "★ " + name;
    }
};
using Bookmarks = std::vector<Entry>;
inline constexpr size_t limit = 128;

// SZB1: count, then three LP64 object fields and a length-prefixed path.
// A zero triple preserves an unconfirmed legacy row across unrelated edits.
inline bool load(int fd, Bookmarks &out) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_size < 0 ||
        static_cast<size_t>(st.st_size) > 5 + limit * (24 + 256)) return false;
    std::string data(st.st_size, '\0');
    for (size_t pos = 0; pos < data.size();) {
        auto n = read(fd, data.data() + pos, data.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    bool legacy = data.empty() || data.front() == '/';
    if (!legacy && (data.size() < 5 || data.compare(0, 4, "SZB1"))) return false;
    size_t pos = legacy ? 0 : 5;
    while (pos < data.size()) {
        Entry entry;
        if (legacy) {
            auto end = data.find('\n', pos);
            if (end == data.npos) return false;
            entry.path = data.substr(pos, end - pos);
            pos = end + 1;
        } else {
            unsigned long id[3];
            if (data.size() - pos < sizeof(id) + 1) return false;
            std::memcpy(id, data.data() + pos, sizeof(id));
            pos += sizeof(id);
            if ((id[0] || id[1] || id[2]) && !(id[0] && id[1] && id[2])) return false;
            entry.identity = {id[0], id[1], id[2], 0};
            size_t len = static_cast<unsigned char>(data[pos++]);
            if (len > data.size() - pos) return false;
            entry.path = data.substr(pos, len);
            pos += len;
        }
        if (!valid_bookmark(entry.path) || out.size() == limit ||
            std::find(out.begin(), out.end(), entry.path) != out.end()) return false;
        out.push_back(std::move(entry));
    }
    return legacy || out.size() == static_cast<unsigned char>(data[4]);
}

inline bool write_profile(FILE *stream, const Bookmarks &entries) {
    if (fwrite("SZB1", 4, 1, stream) != 1 || fputc(entries.size(), stream) == EOF) return false;
    for (const auto &entry : entries) {
        const auto &v = entry.identity;
        unsigned long id[]{v.filesystem, v.inode, v.generation};
        if (fwrite(id, sizeof(id), 1, stream) != 1 || fputc(entry.path.size(), stream) == EOF ||
            fwrite(entry.path.data(), entry.path.size(), 1, stream) != 1) return false;
    }
    return true;
}

inline State inspect(const std::string &path, const file_version_t &expected) {
    if (!expected.filesystem || !expected.inode || !expected.generation) return State::Unverified;
    if (access(path.c_str(), R_OK | X_OK)) return State::Missing;
    int fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return State::Missing;
    file_version_t now{};
    int rc = fversion(fd, &now);
    if (close(fd) || rc) return State::Missing;
    return same(expected, now) ? State::Available : State::Replaced;
}

struct Job {
    enum class Operation { Load, Add, Rebind, Remove } operation{Operation::Load};
    uid_t account{geteuid()};
    std::string path, error;
    file_version_t previous{}, displayed{};
    Bookmarks entries;
    bool loaded{};

    void execute() {
        if (account != geteuid()) { error = "Bookmark account changed."; return; }
        auto name = "bookmarks-" + std::to_string(account);
        if (operation == Operation::Load) {
            ProfileRead state;
            entries = ProfileIO::read_profile<Bookmarks>(name, {}, load, &state);
            loaded = state == ProfileRead::Loaded || state == ProfileRead::Missing;
            if (!loaded) error = "Cannot read bookmarks.";
        } else {
            if (!valid_bookmark(path)) { error = "Invalid bookmark path."; return; }
            // Merge one intent into the locked snapshot. A stale delete or
            // rebind must not overwrite a newer binding for this same path.
            auto result = ProfileIO::update_profile(name, entries, load, [&](Bookmarks &current) {
                auto it = std::find(current.begin(), current.end(), path);
                if (operation == Operation::Add ? it != current.end() :
                    (it == current.end() || !same(it->identity, previous))) {
                    error = "Bookmark changed. Refresh and try again.";
                    return ProfileSave::Conflict;
                }
                if (operation == Operation::Remove) current.erase(it);
                else if (inspect(path, displayed) != State::Available) {
                    error = "Cannot verify folder identity. Reopen the folder.";
                    return ProfileSave::Failed;
                } else if (operation == Operation::Rebind) it->identity = displayed;
                else if (current.size() == limit) {
                    error = "Bookmark list full.";
                    return ProfileSave::Failed;
                } else current.push_back({path, displayed});
                entries = std::move(current);
                return ProfileSave::Saved;
            }, [&](FILE *stream) { return write_profile(stream, entries); }, error);
            loaded = result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
        }
        if (loaded) for (auto &entry : entries) entry.state = inspect(entry.path, entry.identity);
    }
};

} // namespace SzpontUI::DirectoryBookmarks
