#pragma once

#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontView {

class PortableCollection {
    int directory_ = -1;
    std::string requested_, root_, prefix_;
    file_version_t identity_{};

    static bool same(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

public:
    static constexpr char changed[] = "Base directory changed or unavailable; choose it again";
    PortableCollection() = default;
    PortableCollection(const PortableCollection &) = delete;
    PortableCollection &operator=(const PortableCollection &) = delete;
    ~PortableCollection() { if (directory_ >= 0) close(directory_); }

    bool pin(const std::string &name, const file_version_t *choice = nullptr) {
        char resolved[PATH_MAX];
        if (directory_ >= 0 || name.empty() || !realpath(name.c_str(), resolved)) return false;
        requested_ = name;
        root_ = resolved;
        prefix_ = root_ == "/" ? root_ : root_ + '/';
        directory_ = open(resolved, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        return directory_ >= 0 && !fversion(directory_, &identity_) &&
               (!choice || same(identity_, *choice)) && current();
    }

    // A list staged inside this folder changes its contents, not its identity.
    bool current() const {
        char resolved[PATH_MAX];
        file_version_t named{};
        return realpath(requested_.c_str(), resolved) && root_ == resolved &&
               !szpont_lversion(resolved, &named) && same(identity_, named);
    }

    const std::string &root() const { return root_; }

    bool unchanged() const {
        file_version_t now{};
        return current() && !fversion(directory_, &now) && now.changes == identity_.changes;
    }

    // Recovery also requires the user-supplied directory spelling to be link-free.
    bool direct_directory() const {
        if (directory_ < 0) return false;
        auto path = requested_;
        constexpr int flags = O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
        int dir = open(path.front() == '/' ? "/" : ".", flags);
        for (size_t at = 0; dir >= 0 && at < path.size();) {
            auto end = path.find('/', at);
            if (end != path.npos) path[end] = '\0';
            if (at != end) {
                int next = openat(dir, path.c_str() + at, flags);
                close(dir);
                dir = next;
            }
            if (end == path.npos) break;
            at = end + 1;
        }
        if (dir < 0) return false;
        file_version_t named{};
        bool valid = !fversion(dir, &named) && same(identity_, named);
        close(dir);
        return valid;
    }

    bool resolve(const std::string &record, std::string &path) const {
        path = prefix_;
        for (size_t at = 0;;) {
            auto end = record.find('/', at);
            auto part = record.substr(at, end - at);
            if (part.empty() || part == ".." || part.size() > NAME_MAX) return false;
            if (part != ".") path += part;
            if (path.size() >= PATH_MAX) return false;
            if (end == record.npos) return part != ".";
            if (part != ".") path += '/';
            at = end + 1;
        }
    }

    std::string relative(const std::string &path) const {
        if (path.compare(0, prefix_.size(), prefix_)) return {};
        auto record = path.substr(prefix_.size());
        std::string normalized;
        return resolve(record, normalized) && normalized == path ? record : std::string{};
    }

    // Each lookup is one component from a held directory. Never follow links,
    // including a link introduced between the review and the actual read.
    int open_image(const std::string &path) const {
        auto record = relative(path);
        if (record.empty() || !current()) return -1;
        int dir = directory_;
        for (size_t at = 0;;) {
            auto end = record.find('/', at);
            bool last = end == record.npos;
            if (!last) record[end] = '\0';
            const char *part = record.c_str() + at;
            struct stat st{};
            int fd = -1;
            if (!fstatat(dir, part, &st, AT_SYMLINK_NOFOLLOW) &&
                (last ? S_ISREG(st.st_mode) : S_ISDIR(st.st_mode)))
                fd = openat(dir, part, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY |
                                       (last ? 0 : O_DIRECTORY));
            if (dir != directory_) close(dir);
            if (fd < 0) return -1;
            if (last) {
                file_version_t opened{}, named{};
                if (current() && !fversion(fd, &opened) && !szpont_lversion(path.c_str(), &named) &&
                    same(opened, named) && opened.changes == named.changes) return fd;
                close(fd);
                return -1;
            }
            dir = fd;
            at = end + 1;
        }
    }

    bool matches(const std::string &path, const file_version_t &expected) const {
        int fd = open_image(path);
        if (fd < 0) return false;
        file_version_t file{};
        bool valid = !fversion(fd, &file) && same(file, expected) && file.changes == expected.changes;
        close(fd);
        return valid;
    }
};

} // namespace SzpontView
