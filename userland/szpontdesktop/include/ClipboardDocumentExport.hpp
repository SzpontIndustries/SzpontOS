#pragma once

#include "ClipboardExportRecovery.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <algorithm>
#include <atomic>
#include <climits>
#include <fcntl.h>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

struct ClipboardDocumentExport {
    enum class Result { Saved, Unsynced, Conflict, NoSpace, Denied, Cancelled, CleanupFailed, JournalFailed, Failed };
    using Profile = SzpontUI::ProfileIO::ProfileFile;
    ClipboardExportRecovery journal;
    unsigned long nonce{};
    bool recovered{};
    const size_t id;
    const std::string bytes;
    const bool png;
    SzpontUI::FilePicker::SaveTarget target;
    bool committed{}, running{};
    file_version_t published{}, parent{};
    pthread_t thread{};
    std::atomic<bool> cancel{}, done{};
    Result result{Result::Failed};

    ClipboardDocumentExport(size_t serial, std::string content, bool image)
        : id(serial), bytes(std::move(content)), png(image) {}

    static std::unique_ptr<ClipboardDocumentExport> recover(bool &failed) try {
        ClipboardExportRecovery record;
        ClipboardExportRecovery::Copy copy;
        auto state = record.load(copy);
        failed = state != SzpontUI::ProfileRead::Missing;
        if (state != SzpontUI::ProfileRead::Loaded) return {};
        auto job = std::make_unique<ClipboardDocumentExport>(copy.id, std::move(copy.bytes), copy.png);
        job->journal = std::move(record);
        job->target = std::move(copy.target);
        job->parent = job->target.parent;
        job->published = copy.staged;
        job->recovered = true;
        // A missing staging name is ambiguous: rename may have succeeded
        // and the destination may since have been deleted. Never replay it.
        if (copy.staged.filesystem) {
            auto matches = [&](const std::string &path) {
                file_version_t v{};
                return !szpont_lversion(path.c_str(), &v) && DocumentLaunch::same_object(v, copy.staged) &&
                       v.changes == copy.staged.changes;
            };
            auto temp = job->target.path.substr(0, job->target.path.rfind('/') + 1) +
                        ".sz-clip-" + std::to_string(copy.nonce);
            job->committed = copy.committed || matches(job->target.path);
            if (job->committed) job->result = Result::Unsynced;
            else if (!matches(temp)) job->result = Result::Conflict;
            else job->pending_stage_ = std::move(temp);
        }
        if (!job->committed && job->target.conflict()) job->result = Result::Conflict;
        failed = false;
        return job;
    } catch (const std::bad_alloc &) { failed = true; return {}; }

    bool discard() try {
        if (!journal.installed()) return true;
        Profile file(journal.name());
        return journal.lock(file) && clear_stage() && journal.erase(file);
    } catch (const std::bad_alloc &) { return false; }

    bool start() {
        done = cancel = false;
        running = pthread_create(&thread, nullptr, run, this) == 0;
        return running;
    }

    static void *run(void *data) {
        auto &job = *static_cast<ClipboardDocumentExport *>(data);
        try { job.result = job.execute(); }
        catch (const std::bad_alloc &) { job.result = job.committed ? Result::Unsynced : Result::Failed; }
        job.done = true;
        return nullptr;
    }

private:
    std::string pending_stage_;

    bool clear_stage() {
        if (pending_stage_.empty()) return true;
        if (szpont_publish_file(pending_stage_.c_str(), nullptr, 0, &published, nullptr) && errno != ENOENT)
            return false;
        pending_stage_.clear();
        return true;
    }

    Result execute() {
        Profile file(journal.name());
        if (!journal.lock(file)) return Result::JournalFailed;
        if (!clear_stage()) return Result::CleanupFailed;
        if (!committed) {
            published = parent = {};
            if (getentropy(&nonce, sizeof(nonce)) || !journal.store(file, id, png, bytes, target, nonce))
                return Result::JournalFailed;
        }
        auto status = committed ? retry_sync() : save(file);
        if (status == Result::Saved && !journal.erase(file)) return Result::JournalFailed;
        return status;
    }

    static Result error() {
        switch (errno) {
        case ENOSPC: return Result::NoSpace;
        case EACCES: case EPERM: case EROFS: return Result::Denied;
        case EEXIST: case EAGAIN: case ENOENT: return Result::Conflict;
        default: return Result::Failed;
        }
    }

    static bool sync(int fd) {
        while (fsync(fd)) if (errno != EINTR) return false;
        return true;
    }

    // The staged file was fsynced before rename. Only the directory barrier
    // remains; never recreate a missing or subsequently edited publication.
    Result retry_sync() {
        auto slash = target.path.rfind('/');
        auto folder = target.path.substr(0, slash ? slash : 1);
        int dir = open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return Result::Unsynced;
        file_version_t current{};
        auto matches = [&] {
            file_version_t file{}, named{};
            return !fversion(dir, &current) && DocumentLaunch::same_object(current, parent) &&
                   !szpont_lversion(folder.c_str(), &named) && DocumentLaunch::same_object(named, parent) &&
                   !szpont_lversion(target.path.c_str(), &file) && DocumentLaunch::same_object(file, published) &&
                   file.changes == published.changes;
        };
        bool saved = matches() && !cancel && sync(dir) && matches();
        if (close(dir) || !saved) return Result::Unsynced;
        parent = current;
        return Result::Saved;
    }

    Result write_bytes(int fd) const {
        for (size_t pos = 0; pos < bytes.size();) {
            if (cancel) return Result::Cancelled;
            auto n = write(fd, bytes.data() + pos, std::min<size_t>(16384, bytes.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return error();
            if (!n) return Result::Failed;
            pos += n;
        }
        return sync(fd) ? Result::Saved : error();
    }

    Result publish(int dir, const char *temp, Profile &file) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (!epoch || fversion(dir, &parent) || !DocumentLaunch::same_object(parent, target.parent))
                return Result::Conflict;
            if (cancel) return Result::Cancelled;
            // The guarded rename is the commit point. Never adopt a newer
            // destination version, even when retrying an unrelated tree race.
            if (!szpont_publish_sibling(temp, target.path.c_str(), &published,
                    target.version ? &*target.version : nullptr, &parent, epoch)) {
                committed = true;
                // The staged checkpoint also covers a failed post-rename
                // journal update (for example, if the volume filled up).
                journal.store(file, id, png, bytes, target, nonce, published, true);
                file_version_t after{};
                if (!sync(dir) || fversion(dir, &after)) return Result::Unsynced;
                parent = after;
                return Result::Saved;
            }
            if (errno != EAGAIN) return error();
            if (epoch == szpont_tree_epoch()) break;
        }
        return Result::Conflict;
    }

    Result stage(int dir, const char *name, const char *temp, Profile &file) {
        if (fversion(dir, &parent) || !DocumentLaunch::same_object(parent, target.parent)) return Result::Conflict;
        if (cancel) return Result::Cancelled;
        int fd = openat(dir, name, O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
        if (fd < 0) return error();
        auto status = write_bytes(fd);
        if (fversion(fd, &published)) status = Result::Failed;
        if (close(fd) && status == Result::Saved) status = error();
        if (status == Result::Saved && !sync(dir)) status = error();
        if (status == Result::Saved) {
            if (!journal.store(file, id, png, bytes, target, nonce, published)) status = Result::JournalFailed;
            else {
                status = publish(dir, temp, file);
                if (!committed && !journal.store(file, id, png, bytes, target, nonce)) status = Result::JournalFailed;
            }
        }
        if (status != Result::Saved && status != Result::Unsynced) {
            if (!published.filesystem || szpont_publish_file(temp, nullptr, 0, &published, nullptr) || !sync(dir))
                return Result::CleanupFailed;
        }
        return status;
    }

    Result save(Profile &file) {
        const auto &path = target.path;
        if (bytes.empty() || (!png && (bytes.find('\0') != bytes.npos || !SzpontUI::Utf8::valid(bytes))) ||
            path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.find('\0') != path.npos)
            return Result::Failed;
        if (target.conflict()) return Result::Conflict;
        struct stat st{};
        if (target.version) {
            if (lstat(path.c_str(), &st) || !S_ISREG(st.st_mode)) return Result::Conflict;
            if (access(path.c_str(), W_OK)) return error();
        }
        auto slash = path.rfind('/');
        auto folder = path.substr(0, slash ? slash : 1);
        auto name = ".sz-clip-" + std::to_string(nonce);
        auto temp = path.substr(0, slash + 1) + name;
        if (temp == path || temp.size() >= PATH_MAX) return Result::Failed;
        int dir = open(folder.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return error();
        Result status;
        try { status = stage(dir, name.c_str(), temp.c_str(), file); }
        catch (...) { close(dir); throw; }
        if (close(dir) && status == Result::Saved) return Result::Unsynced;
        return status;
    }
};

} // namespace SzpontDesktop
