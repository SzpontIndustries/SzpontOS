#pragma once

#include "DocumentLaunch.hpp"
#include <climits>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// Pin the report directory and snapshot the destination before prompts or exec.
// Never refresh the destination token, even when retrying a busy tree epoch.
class OpenRemainder {
    int dir{-1};
    std::string temp_prefix, target;
    file_version_t original{};

    static int sync_fd(int fd) {
        while (fsync(fd)) if (errno != EINTR) return errno;
        return 0;
    }

    int install(const std::string &temp, const file_version_t &staged) const {
        for (int attempt = 0; attempt < 5; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t held{};
            if (fversion(dir, &held)) return errno;
            if (!szpont_publish_sibling(temp.c_str(), target.c_str(), &staged,
                                        original.filesystem ? &original : nullptr, &held, epoch)) return 0;
            if (errno != EAGAIN) return errno;
            if (epoch == szpont_tree_epoch()) break;
        }
        return EAGAIN;
    }

public:
    OpenRemainder() = default;
    OpenRemainder(const OpenRemainder &) = delete;
    OpenRemainder &operator=(const OpenRemainder &) = delete;
    ~OpenRemainder() { if (dir >= 0) close(dir); }

    bool aliases(const file_version_t &input) const {
        return DocumentLaunch::same_object(original, input);
    }

    int prepare(const std::string &path) {
        auto slash = path.rfind('/');
        auto leaf = path.substr(slash == path.npos ? 0 : slash + 1);
        if (leaf.empty() || leaf == "." || leaf == "..") return EINVAL;
        char absolute[PATH_MAX];
        if (!realpath(slash == path.npos ? "." : path.substr(0, slash + 1).c_str(), absolute)) return errno;
        dir = open(absolute, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return errno;
        // Resolve the requested spelling again inside the guarded rename. A
        // redirected parent symlink must still refer to the pinned directory.
        target = path;
        temp_prefix = absolute;
        if (temp_prefix != "/") temp_prefix += '/';
        temp_prefix += leaf.front() == '.' ? "_xdg-open." : ".xdg-open.";
        if (szpont_lversion(target.c_str(), &original)) {
            if (errno != ENOENT) return errno;
            original = {};
            return 0;
        }
        struct stat st{};
        if (lstat(target.c_str(), &st)) return errno;
        if (!original.filesystem || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid())
            return EPERM;
        return 0;
    }

    int save(const std::string &bytes, const char *&stage) const {
        stage = "cannot stage report";
        std::string temp = temp_prefix + "XXXXXX";
        int fd = mkstemp(temp.data());
        if (fd < 0) return errno;
        int error = 0;
        for (size_t offset = 0; offset < bytes.size();) {
            ssize_t n = write(fd, bytes.data() + offset, bytes.size() - offset);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n ? errno : EIO; break; }
            offset += n;
        }
        if (!error) error = sync_fd(fd);
        file_version_t staged{};
        if (fversion(fd, &staged) && !error) error = errno;
        if (close(fd) && !error) error = errno;
        if (!error) {
            stage = "cannot publish report";
            error = install(temp, staged);
            if (error == EAGAIN || error == EEXIST) stage = "report destination changed";
        }
        if (error) {
            if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
            return error;
        }
        stage = "report published but directory sync failed";
        if (int rc = sync_fd(dir)) return rc;
        stage = "cannot verify published report";
        file_version_t named{};
        if (szpont_lversion(target.c_str(), &named)) return errno;
        return DocumentLaunch::same_object(named, staged) && named.changes == staged.changes ? 0 : EAGAIN;
    }
};
} // namespace SzpontDesktop
