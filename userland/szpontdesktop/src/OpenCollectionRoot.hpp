#pragma once

#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include "DocumentLaunch.hpp"

namespace SzpontDesktop {

// Keep both the user's spelling (possibly a symlink) and the directory it
// named before reading a potentially blocking manifest or prompting on tty.
class OpenCollectionRoot {
    int fd{-1};
    std::string requested, absolute;
    file_version_t identity{};
    bool strict{};

    bool direct_directory() const {
        // Check the user's spelling too, including a link before a trailing slash.
        for (size_t at = 0; at < requested.size();) {
            auto end = requested.find('/', at);
            if (end != at) {
                struct stat st{};
                if (lstat(requested.substr(0, end).c_str(), &st)) return false;
                if (S_ISLNK(st.st_mode)) { errno = ELOOP; return false; }
                if (!S_ISDIR(st.st_mode)) { errno = ENOTDIR; return false; }
            }
            if (end == requested.npos) break;
            at = end + 1;
        }
        return true;
    }

public:
    const std::string &path() const { return absolute; }
    const file_version_t &version() const { return identity; }
    OpenCollectionRoot() = default;
    OpenCollectionRoot(const OpenCollectionRoot &) = delete;
    OpenCollectionRoot &operator=(const OpenCollectionRoot &) = delete;
    ~OpenCollectionRoot() { if (fd >= 0) close(fd); }

    bool prepare(const char *name, bool relocating = false) {
        requested = name;
        strict = relocating;
        if (strict && !direct_directory()) return false;
        char resolved[PATH_MAX];
        if (!realpath(name, resolved)) return false;
        absolute = resolved;
        fd = open(resolved, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0 || fversion(fd, &identity)) return false;
        if (current()) return true;
        errno = EAGAIN;
        return false;
    }

    bool current() const {
        if (fd < 0) return true;
        char resolved[PATH_MAX];
        file_version_t named{};
        // Creating a sibling (including a retry report) is not a replacement.
        return (!strict || direct_directory()) && realpath(requested.c_str(), resolved) && absolute == resolved &&
               !szpont_lversion(resolved, &named) && DocumentLaunch::same_object(identity, named) &&
               (!strict || identity.changes == named.changes);
    }

    bool valid_record(std::string_view record) const {
        // Accept find's ./ prefix, but never normalize away a parent step.
        if (record.size() + absolute.size() + (absolute != "/") >= PATH_MAX) return false;
        for (;;) {
            auto slash = record.find('/');
            auto part = record.substr(0, slash);
            if (part.empty() || part == ".." || part.size() > NAME_MAX) return false;
            if (slash == record.npos) return part != ".";
            record.remove_prefix(slash + 1);
        }
    }

    std::string join(const std::string &record) const {
        return absolute == "/" ? absolute + record : absolute + '/' + record;
    }

    bool contains(std::string_view path) const {
        // Require a strict descendant, including after symlink resolution.
        return path.size() > absolute.size() && path.substr(0, absolute.size()) == absolute &&
               (absolute == "/" || path[absolute.size()] == '/');
    }

    // Bind saved literal records to the pinned base, not the resume process's cwd.
    bool owns_record(const std::string &record, const std::string &operand, const std::string &path) const {
        return fd >= 0 && valid_record(record) && join(record) == operand && contains(path);
    }

    // A relocated record must name the object directly. Walk from the held
    // directory, never following even an intermediate link in the new tree.
    bool snapshot(const std::string &record, std::string &path, file_version_t &parent,
                  file_version_t &file, std::string *operand = nullptr) const {
        if (fd < 0 || !valid_record(record)) { errno = EINVAL; return false; }
        if (!current()) { errno = EAGAIN; return false; }
        path = absolute;
        int dir = fd;
        for (size_t at = 0;;) {
            auto slash = record.find('/', at);
            bool last = slash == record.npos;
            auto part = record.substr(at, slash - at);
            at = slash + 1;
            if (part == ".") continue;
            if (path != "/") path += '/';
            path += part;
            struct stat st{};
            int error = 0;
            if (fstatat(dir, part.c_str(), &st, AT_SYMLINK_NOFOLLOW)) error = errno;
            else if (S_ISLNK(st.st_mode)) error = ELOOP;
            else if (!last && !S_ISDIR(st.st_mode)) error = ENOTDIR;
            else if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) error = EINVAL;
            else if (last && fversion(dir, &parent)) error = errno;
            int next = -1;
            if (!error) {
                next = openat(dir, part.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK |
                              O_NOCTTY | (last ? 0 : O_DIRECTORY));
                if (next < 0) error = errno;
            }
            if (dir != fd) close(dir);
            if (error) { errno = error; return false; }
            if (!last) { dir = next; continue; }
            if (fversion(next, &file)) error = errno;
            close(next);
            if (error) { errno = error; return false; }
            char resolved[PATH_MAX];
            file_version_t named{}, container{};
            auto cut = path.rfind('/');
            if (!current() || !realpath(path.c_str(), resolved) || path != resolved || !contains(path) ||
                szpont_lversion(path.c_str(), &named) || !DocumentLaunch::same_object(file, named) ||
                file.changes != named.changes || szpont_lversion(path.substr(0, cut ? cut : 1).c_str(), &container) ||
                !DocumentLaunch::same_object(parent, container) || parent.changes != container.changes) {
                errno = EAGAIN;
                return false;
            }
            // Keep the literal spelling (including ./) separate from the
            // canonical path used for identity checks and application launch.
            if (operand) *operand = join(record);
            return true;
        }
    }

    bool matches(const std::string &record, const std::string &path, const file_version_t &parent,
                 const file_version_t &file) const {
        std::string resolved;
        file_version_t dir{}, now{};
        return snapshot(record, resolved, dir, now) && resolved == path &&
               DocumentLaunch::same_object(parent, dir) && parent.changes == dir.changes &&
               DocumentLaunch::same_object(file, now) && file.changes == now.changes;
    }
};
} // namespace SzpontDesktop
