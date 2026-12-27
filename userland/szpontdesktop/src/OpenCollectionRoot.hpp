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

public:
    OpenCollectionRoot() = default;
    OpenCollectionRoot(const OpenCollectionRoot &) = delete;
    OpenCollectionRoot &operator=(const OpenCollectionRoot &) = delete;
    ~OpenCollectionRoot() { if (fd >= 0) close(fd); }

    bool prepare(const char *name) {
        requested = name;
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
        return realpath(requested.c_str(), resolved) && absolute == resolved &&
               !szpont_lversion(resolved, &named) && DocumentLaunch::same_object(identity, named);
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
};
} // namespace SzpontDesktop
