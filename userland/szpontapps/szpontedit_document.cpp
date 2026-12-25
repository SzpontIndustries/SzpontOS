/*
 * SzpontOS text editor document model
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "szpontedit_document.hpp"

#include <SzpontUI/Core/FileSync.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <unistd.h>

namespace SzpontEdit {

bool same_file(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_ownership(const struct stat &a, const struct stat &b) {
    return a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}

FileResult load_file(const std::string &path, std::string &data, struct stat &status) {
    if (lstat(path.c_str(), &status) != 0) return errno == ENOENT ? FileResult::Missing : FileResult::Unavailable;
    if (!S_ISREG(status.st_mode)) return FileResult::Unavailable;
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? FileResult::Missing : FileResult::Unavailable;
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        close(fd);
        return FileResult::Unavailable;
    }
    if (status.st_size > static_cast<off_t>(SzpontUI::max_text_bytes)) {
        close(fd);
        return FileResult::TooLarge;
    }
    data.clear();
    char buffer[8192];
    FileResult result = FileResult::Ok;
    for (;;) {
        ssize_t size = read(fd, buffer, sizeof(buffer));
        if (size == 0) break;
        if (size < 0) {
            if (errno == EINTR) continue;
            result = FileResult::Unavailable;
            break;
        }
        if (data.size() + size > SzpontUI::max_text_bytes) { result = FileResult::TooLarge; break; }
        data.append(buffer, static_cast<size_t>(size));
    }
    close(fd);
    return result;
}

namespace {

StoreResult reject_deleted(std::string &error) {
    error = "The file was deleted. Use Save as to recover your edits.";
    std::printf("[SzpontEdit] Save rejected: file deleted on disk\n");
    return StoreResult::Rejected;
}

StoreResult sync_document(const std::string &path, std::string &error) {
    if (SzpontUI::sync_parent_directory(path)) return StoreResult::Saved;
    error = "File replaced; folder sync failed. Save again to retry.";
    return StoreResult::SyncPending;
}

StoreResult store_file(const std::string &path, const std::string &contents, bool exists,
                       const std::string &before, const struct stat &expected, struct stat &saved, std::string &error) {
    auto slash = path.find_last_of('/');
    auto temporary = (slash == std::string::npos ? std::string{} : path.substr(0, slash + 1)) + ".szpontedit-XXXXXX";
    int fd = mkstemp(temporary.data());
    if (fd < 0) { error = "Could not create a file in this folder."; return StoreResult::Rejected; }
    bool ok = true;
    for (size_t offset = 0; offset < contents.size();) {
        auto size = write(fd, contents.data() + offset, contents.size() - offset);
        if (size < 0 && errno == EINTR) continue;
        if (size <= 0) { ok = false; break; }
        offset += static_cast<size_t>(size);
    }
    if (ok) {
        std::string latest;
        struct stat current {};
        auto state = load_file(path, latest, current);
        if (exists && state == FileResult::Missing) {
            reject_deleted(error);
            ok = false;
        } else if ((exists && (state != FileResult::Ok || latest != before)) ||
            (!exists && state != FileResult::Missing)) {
            error = "The destination changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination changed\n");
            ok = false;
        } else if (exists && !same_file(current, expected)) {
            error = "The destination was replaced. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination replaced\n");
            ok = false;
        } else if (exists && !same_ownership(current, expected)) {
            error = "The destination ownership changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination ownership changed\n");
            ok = false;
        } else if (exists && (current.st_mode & 0777) != (expected.st_mode & 0777)) {
            error = "The destination permissions changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: destination permissions changed\n");
            ok = false;
        }
    }
    struct stat written {};
    auto inspect_temporary = [&]() {
        if (fstat(fd, &written) != 0) return false;
        if (!exists || same_ownership(written, expected)) return true;
        error = "Saving would change file ownership. Use Save as to keep your edits.";
        std::printf("[SzpontEdit] Save rejected: temporary file ownership mismatch\n");
        return false;
    };
    // Never grant the destination's group permissions to a different group.
    if (ok && exists) ok = inspect_temporary() && fchmod(fd, expected.st_mode & 0777) == 0;
    if (ok) ok = fsync(fd) == 0 && inspect_temporary();
    if (close(fd) != 0) ok = false;
    if (!ok && error.empty()) error = "Could not write the document. The original was kept.";
    if (ok && rename(temporary.c_str(), path.c_str()) != 0) {
        ok = false;
        error = "The document could not replace the destination file.";
    }
    if (!ok) {
        unlink(temporary.c_str());
        return StoreResult::Rejected;
    }
    saved = written;
    return sync_document(path, error);
}

} // namespace

Destination::Destination(const std::string &name) : path(name), state(load_file(path, before, expected)) {}

bool Document::dirty(const std::string &text) const { return sync_pending || text != saved; }

StoreResult Document::save(const Destination &target, const std::string &text, std::string &error) {
    if (target.path == path) {
        if (target.state == FileResult::Missing) return reject_deleted(error);
        if (target.state != FileResult::Ok || target.before != saved) {
            error = "The file changed on disk. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: file changed on disk\n");
            return StoreResult::Rejected;
        }
        if (!same_file(target.expected, identity)) {
            error = "The file was replaced on disk. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: file replaced on disk\n");
            return StoreResult::Rejected;
        }
        if (!same_ownership(target.expected, identity)) {
            error = "File ownership changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: file ownership changed on disk\n");
            return StoreResult::Rejected;
        }
        if ((target.expected.st_mode & 0777) != (identity.st_mode & 0777)) {
            error = "File permissions changed. Use Save as to keep your edits.";
            std::printf("[SzpontEdit] Save rejected: file permissions changed on disk\n");
            return StoreResult::Rejected;
        }
        if (sync_pending && text == saved) {
            auto result = sync_document(path, error);
            sync_pending = result == StoreResult::SyncPending;
            return result;
        }
    } else if (target.state != FileResult::Ok && target.state != FileResult::Missing) {
        error = "The destination is unavailable for saving.";
        return StoreResult::Rejected;
    }
    auto result = store_file(target.path, text, target.state == FileResult::Ok,
                             target.before, target.expected, identity, error);
    if (result != StoreResult::Rejected) {
        path = target.path;
        saved = text;
        sync_pending = result == StoreResult::SyncPending;
    }
    return result;
}

} // namespace SzpontEdit
