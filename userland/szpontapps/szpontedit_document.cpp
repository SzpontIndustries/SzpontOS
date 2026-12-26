/*
 * SzpontOS text editor document model
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "szpontedit_document.hpp"

#include <SzpontUI/Core/FileSync.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/types.h>
#include <unistd.h>

namespace SzpontEdit {

bool same_file(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_ownership(const struct stat &a, const struct stat &b) {
    return a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}

static bool same_generation(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

static bool same_version(const file_version_t &a, const file_version_t &b) {
    return same_generation(a, b) && a.changes == b.changes;
}

static bool same_metadata(const struct stat &a, const struct stat &b) {
    return same_ownership(a, b) && a.st_mode == b.st_mode && a.st_nlink == b.st_nlink;
}

bool Inspection::operator==(const Inspection &other) const {
    return change == other.change && same_version(version, other.version);
}

static FileResult open_snapshot(const std::string &path, int &fd, struct stat &status, file_version_t &version) {
    if (lstat(path.c_str(), &status) != 0) return errno == ENOENT ? FileResult::Missing : FileResult::Unavailable;
    if (!S_ISREG(status.st_mode)) return FileResult::Unavailable;
    fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? FileResult::Changed : FileResult::Unavailable;
    if (fversion(fd, &version) != 0 || fstat(fd, &status) != 0 || !S_ISREG(status.st_mode)) {
        close(fd);
        return FileResult::Unavailable;
    }
    return FileResult::Ok;
}

Inspection Document::inspect() const {
    if (path.empty()) return {};
    int fd;
    struct stat current {};
    file_version_t observed {};
    auto state = open_snapshot(path, fd, current, observed);
    if (state == FileResult::Missing) return {DiskChange::Deleted};
    if (state != FileResult::Ok) return {DiskChange::Unavailable};
    close(fd);
    if (!same_file(identity, current) || !same_generation(version, observed))
        return {DiskChange::Replaced, observed};
    if (current.st_size != identity.st_size) return {DiskChange::Contents, observed};
    if (!same_metadata(identity, current)) return {DiskChange::Metadata, observed};
    if (version.changes != observed.changes) return {DiskChange::Contents, observed};
    return {};
}

FileResult load_file(const std::string &path, std::string &data, struct stat &status, file_version_t &version) {
    int fd;
    auto result = open_snapshot(path, fd, status, version);
    if (result != FileResult::Ok) return result;
    if (status.st_size > static_cast<off_t>(SzpontUI::max_text_bytes)) {
        close(fd);
        return FileResult::TooLarge;
    }
    data.clear();
    char buffer[8192];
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
    // Bind the saved snapshot to the bytes read through this descriptor. A
    // concurrent writer must not leave the editor believing it loaded a
    // stable version when the file changed during the read.
    file_version_t after {};
    if (result == FileResult::Ok) {
        if (fversion(fd, &after) != 0) result = FileResult::Unavailable;
        else if (!same_version(version, after) || static_cast<off_t>(data.size()) != status.st_size)
            result = FileResult::Changed;
    }
    close(fd);
    if (result != FileResult::Ok) return result;

    // A rename can leave the original descriptor stable but detach it from path.
    // Never interpret a disappearance here as an absent Save as destination.
    struct stat current {};
    if (open_snapshot(path, fd, current, after) != FileResult::Ok) return FileResult::Changed;
    close(fd);
    if (!same_version(version, after) || !same_file(status, current) ||
        !same_metadata(status, current) || status.st_size != current.st_size) return FileResult::Changed;
    return FileResult::Ok;
}

namespace {

enum class Conflict {
    None, Deleted, Unavailable, Created, Contents, Replaced, Ownership, Permissions, SpecialBits, MultipleLinks
};

Conflict replacement_conflict(const Destination &target) {
    if (target.state == FileResult::Missing) return Conflict::None;
    if (target.state != FileResult::Ok) return Conflict::Unavailable;
    // Never transfer special permissions to a new inode or silently discard them.
    if (target.expected.st_mode & (S_ISUID | S_ISGID | S_ISVTX)) return Conflict::SpecialBits;
    // rename would detach this name from the other names for the same inode.
    return target.expected.st_nlink > 1 ? Conflict::MultipleLinks : Conflict::None;
}

// A null identity means Save as observed an absent destination.
Conflict classify(const Destination &current, const std::string &before, const struct stat *identity,
                  bool sync_only = false) {
    if (current.state == FileResult::Missing) return identity ? Conflict::Deleted : Conflict::None;
    if (current.state != FileResult::Ok) return Conflict::Unavailable;
    if (!identity) return Conflict::Created;
    if (current.before != before) return Conflict::Contents;
    if (!same_file(current.expected, *identity)) return Conflict::Replaced;
    if (!same_ownership(current.expected, *identity)) return Conflict::Ownership;
    if ((current.expected.st_mode & 07777) != (identity->st_mode & 07777)) return Conflict::Permissions;
    return sync_only ? Conflict::None : replacement_conflict(current);
}

enum class Phase { OpenDocument, Destination };

bool report_conflict(Conflict conflict, Phase phase, std::string &error) {
    const bool opened = phase == Phase::OpenDocument;
    const char *reason;
    switch (conflict) {
    case Conflict::Deleted:
        error = "The file was deleted. Use Save as to recover your edits.";
        reason = "file deleted on disk";
        break;
    case Conflict::Unavailable:
        error = "The file is unavailable for saving. Use Save as to keep your edits.";
        reason = opened ? "file unavailable on disk" : "destination unavailable";
        break;
    case Conflict::Created:
        error = "The destination was created by another writer. Use Save as to keep your edits.";
        reason = "destination created";
        break;
    case Conflict::Contents:
        error = "File contents changed on disk. Use Save as to keep your edits.";
        reason = opened ? "file changed on disk" : "destination changed";
        break;
    case Conflict::Replaced:
        error = "The file was replaced on disk. Use Save as to keep your edits.";
        reason = opened ? "file replaced on disk" : "destination replaced";
        break;
    case Conflict::Ownership:
        error = "File ownership changed. Use Save as to keep your edits.";
        reason = opened ? "file ownership changed on disk" : "destination ownership changed";
        break;
    case Conflict::Permissions:
        error = "File permissions changed. Use Save as with a new name to keep your edits.";
        reason = opened ? "file permissions changed on disk" : "destination permissions changed";
        break;
    case Conflict::SpecialBits:
        error = "The file has special permission bits. Use Save as with a new name to keep your edits.";
        reason = opened ? "file has special permission bits" : "destination has special permission bits";
        break;
    case Conflict::MultipleLinks:
        error = "The file has multiple hard links. Use Save as with a new name to keep your edits.";
        reason = opened ? "file has multiple hard links" : "destination has multiple hard links";
        break;
    case Conflict::None:
        return false;
    }
    std::printf("[SzpontEdit] Save rejected: %s\n", reason);
    return true;
}

StoreResult sync_document(const std::string &path, std::string &error) {
    if (SzpontUI::sync_parent_directory(path)) return StoreResult::Saved;
    error = "File replaced; folder sync failed. Save again to retry.";
    return StoreResult::SyncPending;
}

bool report_save_error(int cause, const char *operation, std::string &error) {
    error = operation;
    switch (cause) {
    case ENOSPC:
        error += ": no space left. Free up space or use Save as elsewhere.";
        break;
    case EROFS:
        error += ": read-only filesystem. Use Save as on a writable disk.";
        break;
    case EACCES:
    case EPERM:
        error += ": permission denied. The original was kept. Use Save as elsewhere.";
        break;
    case EIO:
        error += ": I/O error. The original was kept. Use Save as on another disk.";
        break;
    default:
        error += ". The original was kept. Save again or use Save as.";
    }
    return false;
}

StoreResult store_file(const Destination &target, const std::string &contents, struct stat &saved,
                       file_version_t &published, std::string &error) {
    const auto &path = target.path;
    const auto &expected = target.expected;
    const bool exists = target.state == FileResult::Ok;
    auto slash = path.find_last_of('/');
    auto temporary = (slash == std::string::npos ? std::string{} : path.substr(0, slash + 1)) + ".szpontedit-XXXXXX";
    int fd = mkstemp(temporary.data());
    if (fd < 0) {
        const int cause = errno;
        if (cause == EACCES || cause == EPERM) {
            error = "No write permission in this folder. Use Save as in another folder.";
            std::printf("[SzpontEdit] Save rejected: temporary file permission denied\n");
        } else {
            report_save_error(cause, "File creation failed", error);
        }
        return StoreResult::Rejected;
    }
    file_version_t staged {};
    bool conflict = false;
    bool ok = fversion(fd, &staged) == 0;
    if (!ok) report_save_error(errno, "File version unavailable", error);
    for (size_t offset = 0; ok && offset < contents.size();) {
        auto size = write(fd, contents.data() + offset, contents.size() - offset);
        if (size <= 0) {
            const int cause = size < 0 ? errno : EIO;
            if (cause == EINTR) continue;
            ok = report_save_error(cause, "Write failed", error);
            break;
        }
        offset += static_cast<size_t>(size);
    }
    struct stat written {};
    auto inspect_temporary = [&]() {
        if (fstat(fd, &written) != 0) return report_save_error(errno, "File check failed", error);
        if (!exists || same_ownership(written, expected)) return true;
        error = "Saving would change file ownership. Use Save as to keep your edits.";
        std::printf("[SzpontEdit] Save rejected: temporary file ownership mismatch\n");
        return false;
    };
    const mode_t permissions = expected.st_mode & 0777;
    // Never grant the destination's group permissions to a different group.
    if (ok && exists) {
        ok = inspect_temporary();
        if (ok && fchmod(fd, permissions) != 0)
            ok = report_save_error(errno, "Setting permissions failed", error);
    }
    // Bind the version to the bytes and metadata we actually intend to publish.
    // Even a write through another descriptor during staging must not slip in.
    if (ok && fversion(fd, &staged) != 0) ok = report_save_error(errno, "File version failed", error);
    if (ok && fsync(fd) != 0) ok = report_save_error(errno, "File sync failed", error);
    if (ok) ok = inspect_temporary();
    if (ok && (written.st_size != static_cast<off_t>(contents.size()) || written.st_nlink != 1)) {
        conflict = true;
        ok = false;
    }
    char bytes[8192];
    for (size_t offset = 0; ok && offset < contents.size();) {
        auto n = pread(fd, bytes, sizeof(bytes), offset);
        if (n < 0) {
            if (errno == EINTR) continue;
            ok = report_save_error(errno, "File verification failed", error);
        } else if (!n || contents.compare(offset, n, bytes, n) != 0) {
            conflict = true;
            ok = false;
        } else offset += static_cast<size_t>(n);
    }
    if (ok && exists && (written.st_mode & 07777) != permissions) {
        error = "Temporary file permissions did not match. The original was kept. Save again to retry.";
        std::printf("[SzpontEdit] Save rejected: temporary file permissions mismatch\n");
        ok = false;
    }
    if (!ok && !conflict) fversion(fd, &staged);
    if (close(fd) != 0 && ok) ok = report_save_error(errno, "File close failed", error);
    if (ok && szpont_publish_file(temporary.c_str(), path.c_str(), exists ? 0U : RENAME_NOREPLACE,
                                  &staged, exists ? &target.version : nullptr) != 0) {
        const int cause = errno;
        conflict = cause == EAGAIN || cause == EEXIST || cause == ENOENT;
        if (!conflict) report_save_error(cause, "File replacement failed", error);
        ok = false;
    }
    if (!ok) {
        if (staged.filesystem) szpont_publish_file(temporary.c_str(), nullptr, 0, &staged, nullptr);
        if (conflict) {
            // Diagnose only after rejection; this lookup never authorizes a rename.
            auto reason = classify(Destination(path), target.before, exists ? &expected : nullptr);
            if (!report_conflict(reason, Phase::Destination, error))
                error = "File changed. Use Save as (Ctrl+Shift+S) to keep your edits.";
            return StoreResult::Conflict;
        }
        return StoreResult::Rejected;
    }
    saved = written;
    published = staged;
    return sync_document(path, error);
}

} // namespace

Destination::Destination(const std::string &name) : path(name), state(load_file(path, before, expected, version)) {}

bool Document::dirty(const std::string &text) const { return recovered || sync_pending || text != saved; }

StoreResult Document::save(const Destination &target, const std::string &text, std::string &error) {
    error.clear();
    if (target.path == path) {
        const bool sync_only = sync_pending && text == saved;
        auto conflict = classify(target, saved, &identity, sync_only);
        if (report_conflict(conflict, Phase::OpenDocument, error)) return StoreResult::Conflict;
        if (!same_version(target.version, version)) {
            error = "The file changed since you opened it. Save as a new file to keep your edits.";
            return StoreResult::Conflict;
        }
        if (sync_only) {
            auto result = sync_document(path, error);
            sync_pending = result == StoreResult::SyncPending;
            recovered = false;
            return result;
        }
    } else if (report_conflict(replacement_conflict(target), Phase::Destination, error)) {
        return StoreResult::Conflict;
    }
    auto result = store_file(target, text, identity, version, error);
    if (result == StoreResult::Saved || result == StoreResult::SyncPending) {
        path = target.path;
        saved = text;
        recovered = false;
        sync_pending = result == StoreResult::SyncPending;
    }
    return result;
}

namespace {

// Fixed LP64 record. Keep the original bytes as well as the version token:
// filesystem generation counters need not survive a reboot.
struct RecoveryHeader {
    char magic[8];
    unsigned long sequence, path_size, saved_size, text_size;
    file_version_t version;
    unsigned long device, inode, mode, uid, gid, links, sync_pending;
};
constexpr char recovery_magic[8] = {'S','Z','E','D','I','T','R','1'};

bool recovery_error(std::string &error, const char *operation, int cause = errno) {
    error = std::string("Recovery ") + operation + " failed: " + std::strerror(cause);
    return false;
}

bool read_exact(int fd, char *data, size_t size) {
    while (size) {
        auto n = read(fd, data, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        data += n;
        size -= n;
    }
    return true;
}

bool private_file(int fd) {
    struct stat st{};
    return fstat(fd, &st) == 0 && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
           !(st.st_mode & 077) && st.st_nlink == 1;
}

bool read_record(int fd, Recovery &item, unsigned long &sequence) {
    RecoveryHeader h{};
    if (!private_file(fd) || !read_exact(fd, reinterpret_cast<char *>(&h), sizeof(h)) ||
        std::memcmp(h.magic, recovery_magic, sizeof(h.magic)) || !h.sequence ||
        h.path_size > 4096 || h.saved_size > SzpontUI::max_text_bytes ||
        h.text_size > SzpontUI::max_text_bytes || h.sync_pending > 1) return false;
    auto &doc = item.document;
    doc.path.resize(h.path_size);
    doc.saved.resize(h.saved_size);
    item.text.resize(h.text_size);
    char extra;
    if (!read_exact(fd, doc.path.data(), doc.path.size()) ||
        !read_exact(fd, doc.saved.data(), doc.saved.size()) ||
        !read_exact(fd, item.text.data(), item.text.size()) || read(fd, &extra, 1) != 0 ||
        doc.path.find('\0') != std::string::npos || (!doc.path.empty() && doc.path.front() != '/') ||
        !SzpontUI::Utf8::valid(doc.saved) || !SzpontUI::Utf8::valid(item.text)) return false;
    doc.version = h.version;
    doc.identity.st_dev = h.device;
    doc.identity.st_ino = h.inode;
    doc.identity.st_mode = h.mode;
    doc.identity.st_uid = h.uid;
    doc.identity.st_gid = h.gid;
    doc.identity.st_nlink = h.links;
    doc.identity.st_size = h.saved_size;
    doc.sync_pending = h.sync_pending;
    doc.recovered = true;
    sequence = h.sequence;
    return true;
}

} // namespace

bool RecoveryStore::prepare(std::string &error) {
    const char *home = std::getenv("HOME");
    if (!home || home[0] != '/') return recovery_error(error, "home lookup", EACCES);
    directory_ = std::string(home) + "/.szpontedit-recovery";
    if (mkdir(directory_.c_str(), 0700) != 0 && errno != EEXIST)
        return recovery_error(error, "folder creation");
    struct stat st{};
    if (lstat(directory_.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
        return recovery_error(error, "folder permissions", EACCES);
    return true;
}

RecoveryStore::~RecoveryStore() {
    // Closing a session only drops its lease. Never infer discard from exit.
    if (fd_ >= 0) close(fd_);
}

bool RecoveryStore::claim(Recovery &item, std::string &error) {
    if (fd_ >= 0 || !prepare(error)) return false;
    DIR *dir = opendir(directory_.c_str());
    if (!dir) return recovery_error(error, "scan");
    while (auto *entry = readdir(dir)) {
        std::string name(entry->d_name);
        if (name.size() != 14 || name.compare(0, 8, "session-")) continue;
        auto base = directory_ + "/" + name;
        int lease = open(base.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (lease < 0) {
            if (errno != ENOENT) recovery_error(error, "session open");
            continue;
        }
        if (!private_file(lease) || flock(lease, LOCK_EX | LOCK_NB) != 0) {
            close(lease);
            continue;
        }
        // Hold the same lock through the prompt and all subsequent edits.
        bool accessible = true;
        for (auto suffix : {".0", ".1"}) {
            int in = open((base + suffix).c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (in < 0) {
                if (errno != ENOENT) accessible = recovery_error(error, "snapshot open");
                continue;
            }
            Recovery candidate;
            unsigned long sequence = 0;
            if (!read_record(in, candidate, sequence)) error = "Invalid recovery snapshot; file kept.";
            else if (sequence > sequence_) {
                sequence_ = sequence;
                item = std::move(candidate);
            }
            close(in);
        }
        if (accessible && sequence_) {
            fd_ = lease;
            file_ = base;
            break;
        }
        sequence_ = 0;
        close(lease);
    }
    closedir(dir);
    return fd_ >= 0;
}

bool RecoveryStore::publish(const Document &doc, const std::string &text, std::string &error) {
    if (fd_ < 0) {
        if (!prepare(error)) return false;
        if (!SzpontUI::sync_parent_directory(directory_)) return recovery_error(error, "home sync");
        file_ = directory_ + "/session-XXXXXX";
        fd_ = mkstemp(file_.data());
        if (fd_ < 0) return recovery_error(error, "session creation");
        if (!private_file(fd_) || flock(fd_, LOCK_EX | LOCK_NB) || fsync(fd_) ||
            !SzpontUI::sync_parent_directory(file_)) {
            recovery_error(error, "session lock or sync");
            unlink(file_.c_str());
            close(fd_);
            fd_ = -1;
            return false;
        }
    }
    // Alternate slots only after a successful directory barrier. A failed
    // barrier can be retried without replacing the last durable generation.
    auto target = file_ + (sequence_ % 2 ? ".0" : ".1");
    auto stage = file_ + ".tmp";
    if (unlink(stage.c_str()) && errno != ENOENT) return recovery_error(error, "stage cleanup");
    int out = open(stage.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) return recovery_error(error, "creation");
    const auto &id = doc.identity;
    RecoveryHeader h{{}, sequence_ + 1, doc.path.size(), doc.saved.size(), text.size(), doc.version,
                     id.st_dev, id.st_ino, id.st_mode, id.st_uid, id.st_gid, id.st_nlink, doc.sync_pending};
    std::memcpy(h.magic, recovery_magic, sizeof(h.magic));
    auto append = [&](const char *data, size_t size) {
        while (size) {
            auto n = write(out, data, size);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return recovery_error(error, "write", n ? errno : EIO);
            data += n;
            size -= n;
        }
        return true;
    };
    bool ok = private_file(out) || recovery_error(error, "permissions", EACCES);
    if (ok) ok = append(reinterpret_cast<const char *>(&h), sizeof(h)) &&
                 append(doc.path.data(), doc.path.size()) && append(doc.saved.data(), doc.saved.size()) &&
                 append(text.data(), text.size());
    if (ok && fsync(out)) ok = recovery_error(error, "file sync");
    if (close(out) && ok) ok = recovery_error(error, "close");
    if (ok && rename(stage.c_str(), target.c_str())) ok = recovery_error(error, "publication");
    if (!ok) {
        unlink(stage.c_str());
        return false;
    }
    if (!SzpontUI::sync_parent_directory(target)) return recovery_error(error, "folder sync");
    ++sequence_;
    return true;
}

bool RecoveryStore::remove(std::string &error) {
    if (fd_ < 0) return true;
    // Retire the older slot first, so interruption cannot resurrect stale edits.
    const bool odd = sequence_ % 2;
    for (auto suffix : {".tmp", odd ? ".0" : ".1", odd ? ".1" : ".0"}) {
        if (unlink((file_ + suffix).c_str()) && errno != ENOENT) return recovery_error(error, "removal");
    }
    if (!SzpontUI::sync_parent_directory(file_)) return recovery_error(error, "removal sync");
    if (unlink(file_.c_str()) && errno != ENOENT) return recovery_error(error, "session removal");
    close(fd_);
    fd_ = -1;
    sequence_ = 0;
    return true;
}

} // namespace SzpontEdit
