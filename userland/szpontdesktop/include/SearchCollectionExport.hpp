#pragma once

#include <SzpontUI/Widgets/Controls.hpp>
#include "DocumentLaunch.hpp"
#include <atomic>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// Owned by the launcher until join. The worker only sees the approved snapshot.
struct SearchCollectionExport {
    // SzpontEdit's tab limit and the Szponter/xdg-open stream limit.
    static constexpr size_t max_files = 512, max_bytes = 512 * 1024;
    enum class Result { Saved, Unsynced, Stale, Conflict, Failed };
    uint64_t generation{};
    std::vector<DocumentLaunch::File> files;
    SzpontUI::FilePicker::SaveTarget target;
    pthread_t thread{};
    std::atomic<bool> done{};
    Result result{Result::Failed};

    static void *run(void *arg) {
        auto &job = *static_cast<SearchCollectionExport *>(arg);
        try { job.result = job.save(); }
        catch (const std::bad_alloc &) { job.result = Result::Failed; }
        job.done = true;
        return nullptr;
    }

private:
    static bool current(const DocumentLaunch::File &file) {
        char resolved[PATH_MAX];
        struct stat st{};
        file_version_t now{};
        if (!realpath(file.path.c_str(), resolved) || file.path != resolved ||
            lstat(resolved, &st) || !S_ISREG(st.st_mode) || access(resolved, R_OK) ||
            szpont_lversion(resolved, &now) || !DocumentLaunch::same_object(now, file.version) ||
            now.changes != file.version.changes) return false;
        // Creating our own sibling can change the directory's entry count.
        auto slash = file.path.rfind('/');
        resolved[slash ? slash : 1] = 0;
        return !szpont_lversion(resolved, &now) && DocumentLaunch::same_object(now, file.parent);
    }

    static bool sync(int fd) {
        while (fsync(fd)) if (errno != EINTR) return false;
        return true;
    }

    static bool write_list(int fd, const std::string &bytes) {
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return sync(fd);
    }

    Result publish(int dir, const char *temp, const file_version_t &staged) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t held{};
            if (!epoch || fversion(dir, &held) || !DocumentLaunch::same_object(held, target.parent))
                return Result::Conflict;
            // Repeat the entire check on a namespace race, never just the rename.
            for (const auto &file : files) if (!current(file)) return Result::Stale;
            if (!szpont_publish_sibling(temp, target.path.c_str(), &staged,
                    target.version ? &*target.version : nullptr, &held, epoch))
                return sync(dir) ? Result::Saved : Result::Unsynced;
            if (errno != EAGAIN) return errno == EEXIST ? Result::Conflict : Result::Failed;
            if (epoch == szpont_tree_epoch()) break;
        }
        return Result::Conflict;
    }

    Result save() const {
        if (files.empty() || files.size() > max_files || target.path.empty() || target.path.front() != '/' ||
            target.path.find('\0') != std::string::npos) return Result::Failed;
        std::string bytes;
        for (const auto &file : files) {
            if (file.path.empty() || file.path.front() != '/' || file.path.size() >= PATH_MAX ||
                file.path.find('\0') != std::string::npos || file.path.size() >= max_bytes - bytes.size())
                return Result::Failed;
            if (file.path == target.path || (target.version && DocumentLaunch::same_object(file.version, *target.version)))
                return Result::Conflict;
            bytes.append(file.path).push_back('\0');
        }
        if (target.conflict()) return Result::Conflict;
        struct stat st{};
        if (target.version && (lstat(target.path.c_str(), &st) || !S_ISREG(st.st_mode) || access(target.path.c_str(), W_OK)))
            return Result::Failed;
        auto slash = target.path.rfind('/');
        auto folder = target.path.substr(0, slash ? slash : 1);
        auto temp = target.path.substr(0, slash + 1) + ".sz-search-XXXXXX";
        int dir = open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return Result::Failed;
        file_version_t held{}, staged{};
        Result outcome = Result::Conflict;
        if (!fversion(dir, &held) && DocumentLaunch::same_object(held, target.parent)) {
            outcome = Result::Failed;
            int fd = mkstemp(temp.data());
            if (fd >= 0) {
                bool ok = !fcntl(fd, F_SETFD, FD_CLOEXEC) && write_list(fd, bytes);
                if (fversion(fd, &staged)) ok = false;
                if (close(fd)) ok = false;
                if (ok && sync(dir)) outcome = publish(dir, temp.c_str(), staged);
                if (staged.filesystem && outcome != Result::Saved && outcome != Result::Unsynced)
                    szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
            }
        }
        if (close(dir) && outcome == Result::Saved) return Result::Unsynced;
        return outcome;
    }
};

} // namespace SzpontDesktop
