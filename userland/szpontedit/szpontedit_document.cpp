/*
 * SzpontOS text editor document model
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "szpontedit_document.hpp"
#include "szpontedit_positions_export.hpp"
#include "../szpontdesktop/src/OpenCollectionRoot.hpp"
#include "szpontedit_locale.hpp"
#include "szpontedit_batch_journal.hpp"
#include "LegacyText.hpp"
#include "XdgApp.hpp"

#include <SzpontUI/Core/FileSync.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <algorithm>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <tuple>
#include <dirent.h>
#include <fcntl.h>
#include <limits.h>
#include <map>
#include <sys/file.h>
#include <sys/statfs.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

namespace SzpontEdit {

static unsigned long request_time() {
    timespec now{};
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return 0;
    return now.tv_sec * 1000000000UL + now.tv_nsec;
}

FileJob::FileJob(Operation op, unsigned long generation, unsigned long revision)
    : op(op), generation(generation), revision(revision), requested_at(request_time()) {}

bool same_file(const struct stat &a, const struct stat &b) {
    return a.st_dev == b.st_dev && a.st_ino == b.st_ino;
}

bool same_ownership(const struct stat &a, const struct stat &b) {
    return a.st_uid == b.st_uid && a.st_gid == b.st_gid;
}

static bool same_generation(const file_version_t &a, const file_version_t &b) {
    return a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

bool Document::same_identity(const Document &other) const {
    return version.filesystem && same_generation(version, other.version) && same_file(identity, other.identity);
}

static bool same_version(const file_version_t &a, const file_version_t &b) {
    return same_generation(a, b) && a.changes == b.changes;
}

static std::string folder(const std::string &path) {
    auto slash = path.find_last_of('/');
    return slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
}

static bool attached(const std::string &path, const file_version_t &id) {
    file_version_t current{};
    return id.filesystem && !szpont_lversion(path.c_str(), &current) && same_generation(id, current);
}

static bool same_folder_metadata(const std::string &directory, const struct stat &expected);

struct Directory {
    std::string path;
    int fd;
    file_version_t id{};

    explicit Directory(const std::string &name) : path(name),
        fd(open(name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)) {
        if (fd >= 0 && fversion(fd, &id)) id = {};
    }
    Directory(const Directory &) = delete;
    Directory &operator=(const Directory &) = delete;
    ~Directory() { if (fd >= 0) close(fd); }

    bool valid() const { return attached(path, id); }

    bool private_folder() const {
        struct stat st{};
        return !fstat(fd, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 077);
    }

    int temporary(std::string &name, const char *prefix) const {
        if (!valid()) { errno = EAGAIN; return -1; }
        for (int attempt = 0; attempt < 32; ++attempt) {
            unsigned char random[6];
            if (getentropy(random, sizeof(random))) return -1;
            std::string leaf(prefix);
            for (auto byte : random) leaf += "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789"[byte % 62];
            name = path + "/" + leaf;
            int out = openat(fd, leaf.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (out >= 0 || errno != EEXIST) return out;
        }
        errno = EEXIST;
        return -1;
    }

    // Refresh the change counter after staging, never the directory identity.
    // The filesystem checks both the counter and epoch inside its rename lock.
    bool publish(const std::string &from, const char *to, const file_version_t &source,
                 const file_version_t *destination = nullptr, const std::string *session = nullptr,
                 const file_version_t *lease = nullptr, const RecoveryStore *intent = nullptr,
                 const std::vector<Relocation> *moves = nullptr, const struct stat *guarded_parent = nullptr) const {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            // Bind the entire mapping to the same namespace epoch as rename.
            if (moves && !std::all_of(moves->begin(), moves->end(), [](const auto &m) { return m.current(); })) {
                errno = EAGAIN;
                return false;
            }
            file_version_t current{}, locked{};
            if (!valid() || fversion(fd, &current) || !same_generation(current, id) || (intent && !intent->current_intent()) ||
                (guarded_parent && (!same_folder_metadata(path, *guarded_parent) || access(path.c_str(), W_OK | X_OK))) ||
                (session && (!lease || !private_folder() || szpont_lversion(session->c_str(), &locked) ||
                             !same_version(locked, *lease)))) {
                errno = EAGAIN;
                return false;
            }
            if (!szpont_publish_sibling(from.c_str(), to, &source, destination, &current, epoch)) return true;
            if (errno != EAGAIN || epoch == szpont_tree_epoch()) return false;
        }
        return false;
    }
};

// SzpontOS uses Linux errno numbers; older SDKs omit the quota constant.
#ifdef EDQUOT
static constexpr int quota_error = EDQUOT;
#else
static constexpr int quota_error = 122;
#endif

bool SaveIssue::exhausted() const { return cause == ENOSPC || cause == quota_error; }
bool SaveIssue::protected_destination() const { return cause == EACCES || cause == EPERM || cause == EROFS; }
bool SaveIssue::attached_folder() const { return attached(directory, volume); }

void SaveIssue::account(SavePhase step, int code, size_t bytes) {
    phase = step;
    cause = code;
    needed = bytes;
    directory.clear();
    volume = {};
    const char *home = std::getenv("HOME");
    if (!home || *home != '/') return;
    directory = std::string(home) + (step == SavePhase::Recovery ? "/.szpontedit-recovery" : "/.szpontedit");
    Directory dir(directory);
    volume = dir.id;
    if (!volume.filesystem) {
        directory = home;
        volume = Directory(directory).id;
    }
}

std::string SaveIssue::capacity() const {
    Directory dir(directory);
    struct statfs fs{};
    if (!same_generation(dir.id, volume) || !dir.valid()) return msg_id("Folder changed · review destination");
    if (fstatfs(dir.fd, &fs) || (!fs.f_frsize && !fs.f_bsize) || !dir.valid()) return msg_id("Space unknown");
    if (fs.f_flags & ST_RDONLY) return msg_id("Read-only volume");
    if (!fs.f_blocks && !fs.f_files) return msg_id("No fixed disk limit");
    auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    auto blocks = needed / unit + (needed % unit != 0);
    std::string summary = std::to_string(fs.f_bavail) + msg_id(" blocks free");
    if (needed) summary += msg_id(" · need ~") + std::to_string(blocks);
    if (fs.f_files && !fs.f_ffree) summary += msg_id(" · no free inodes");
    if (cause == quota_error) summary += msg_id(" · quota unknown");
    return summary;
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

static bool same_folder_metadata(const std::string &directory, const struct stat &expected) {
    struct stat current{};
    return !S_ISDIR(expected.st_mode) || (!lstat(directory.c_str(), &current) &&
        same_file(expected, current) && current.st_mode == expected.st_mode && same_ownership(expected, current));
}

Inspection Document::inspect() const {
    if (path.empty()) return {};
    const auto directory = folder(path);
    if (!attached(directory, parent)) return {DiskChange::Folder};
    int fd;
    struct stat current {};
    file_version_t observed {};
    auto state = open_snapshot(path, fd, current, observed);
    if (state == FileResult::Missing) {
        file_version_t leaf{};
        if (!attached(directory, parent)) return {DiskChange::Folder};
        if (access(directory.c_str(), X_OK) || !szpont_lversion(path.c_str(), &leaf) || errno != ENOENT)
            return {DiskChange::Unavailable};
        if (!S_ISDIR(parent_info.identity.st_mode) || !same_folder_metadata(directory, parent_info.identity) ||
            !attached(directory, parent)) return {DiskChange::Folder};
        return {DiskChange::Deleted};
    }
    if (state != FileResult::Ok) return {DiskChange::Unavailable};
    close(fd);
    if (!same_folder_metadata(directory, parent_info.identity)) return {DiskChange::Folder};
    file_version_t latest{};
    if (!attached(directory, parent)) return {DiskChange::Folder};
    if (szpont_lversion(path.c_str(), &latest) || !same_version(observed, latest))
        return {DiskChange::Unavailable};
    if (!same_file(identity, current) || !same_generation(version, observed))
        return {DiskChange::Replaced, observed};
    if (current.st_size != identity.st_size) return {DiskChange::Contents, observed};
    if (!same_metadata(identity, current)) return {DiskChange::Metadata, observed};
    if (version.changes != observed.changes) return {DiskChange::Contents, observed};
    return {DiskChange::Unchanged, observed};
}

void ParentInfo::capture(int fd) {
    *this = {};
    if (fstat(fd, &identity)) return;
    struct statfs fs{};
    if (!fstatfs(fd, &fs)) {
        type = fs.f_type;
        static_assert(sizeof(fs.f_fsid) == sizeof(volume));
        std::memcpy(&volume, &fs.f_fsid, sizeof(volume));
    }
}

static FileResult open_bound_snapshot(const Directory &dir, const std::string &path, int &fd,
                                      struct stat &status, file_version_t &version, file_version_t &parent,
                                      const SzpontUI::FilePicker::OpenFile *picked, ParentInfo *parent_info) {
    if (picked && !same_generation(picked->parent, dir.id)) return FileResult::Changed;
    if (!dir.valid()) return FileResult::Unavailable;
    if (parent_info) parent_info->capture(dir.fd);
    parent = dir.id;
    auto result = open_snapshot(path, fd, status, version);
    if (result != FileResult::Ok) return dir.valid() ? result : FileResult::Changed;
    if (picked && (!same_version(picked->version, version) || !dir.valid())) {
        close(fd);
        return FileResult::Changed;
    }
    return FileResult::Ok;
}

FileResult load_file(const std::string &path, std::string &data, struct stat &status, file_version_t &version,
                     file_version_t &parent, const SzpontUI::FilePicker::OpenFile *picked, ParentInfo *parent_info) {
    Directory dir(folder(path));
    int fd;
    auto result = open_bound_snapshot(dir, path, fd, status, version, parent, picked, parent_info);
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
    if (!dir.valid() || !same_version(version, after) || !same_file(status, current) ||
        !same_metadata(status, current) || status.st_size != current.st_size) return FileResult::Changed;
    return FileResult::Ok;
}

namespace {

enum class Conflict {
    None, Deleted, Unavailable, Created, Contents, Replaced, Ownership, Permissions, SpecialBits, MultipleLinks
};

Conflict replacement_conflict(const struct stat &target, bool split_link = false) {
    // Never transfer special permissions to a new inode or silently discard them.
    if (target.st_mode & (S_ISUID | S_ISGID | S_ISVTX)) return Conflict::SpecialBits;
    // rename would detach this name from the other names for the same inode.
    if (split_link) return target.st_nlink > 1 ? Conflict::None : Conflict::Replaced;
    return target.st_nlink != 1 ? Conflict::MultipleLinks : Conflict::None;
}

Conflict replacement_conflict(const Destination &target) {
    if (target.state == FileResult::Missing) return Conflict::None;
    if (target.state != FileResult::Ok) return Conflict::Unavailable;
    return replacement_conflict(target.expected);
}

Conflict metadata_conflict(const struct stat &current, const struct stat &identity, bool sync_only = false) {
    if (!same_ownership(current, identity)) return Conflict::Ownership;
    if ((current.st_mode & 07777) != (identity.st_mode & 07777)) return Conflict::Permissions;
    return sync_only ? Conflict::None : replacement_conflict(current);
}

// A null identity means Save as observed an absent destination.
Conflict classify(const Destination &current, const std::string &before, const struct stat *identity,
                  bool sync_only = false) {
    if (current.state == FileResult::Missing) return identity ? Conflict::Deleted : Conflict::None;
    if (current.state != FileResult::Ok) return Conflict::Unavailable;
    if (!identity) return Conflict::Created;
    if (!same_file(current.expected, *identity)) return Conflict::Replaced;
    if (current.before != before) return Conflict::Contents;
    return metadata_conflict(current.expected, *identity, sync_only);
}

enum class Phase { OpenDocument, Destination };

bool report_conflict(Conflict conflict, Phase phase, std::string &error) {
    const bool opened = phase == Phase::OpenDocument;
    const char *reason;
    switch (conflict) {
    case Conflict::Deleted:
        error = opened ? "File deleted. Choose Recreate or save a copy." : "Destination deleted. Choose it again.";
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
        error = opened ? "Multiple hard links. Review (F7) to split this name or use Save as."
                       : "The destination has multiple hard links. Choose a new name.";
        reason = opened ? "file has multiple hard links" : "destination has multiple hard links";
        break;
    case Conflict::None:
        return false;
    }
    std::printf("[SzpontEdit] Save rejected: %s\n", reason);
    return true;
}

StoreResult sync_document(const Directory &dir, std::string &error, SaveIssue &issue) {
    issue.phase = SavePhase::FolderSync;
    issue.publication = PublicationState::SyncPending;
    issue.needed = 0;
    if (fsync(dir.fd)) issue.cause = errno;
    else if (dir.valid()) {
        issue.publication = PublicationState::Durable;
        return StoreResult::Saved;
    }
    else issue.cause = EAGAIN;
    error = "File replaced; folder sync failed. Save again to retry.";
    return StoreResult::SyncPending;
}

bool report_save_error(int cause, const char *operation, std::string &error) {
    error = msg_id(operation);
    switch (cause) {
    case quota_error:
        error += msg_id(": disk quota exceeded. Free space or save on another volume.");
        break;
    case ENOSPC:
        error += msg_id(": no space left. Free up space or use Save as elsewhere.");
        break;
    case EROFS:
        error += msg_id(": read-only filesystem. Use Save as on a writable disk.");
        break;
    case EACCES:
    case EPERM:
        error += msg_id(": permission denied. The original was kept. Use Save as elsewhere.");
        break;
    case EIO:
        error += msg_id(": I/O error. The original was kept. Use Save as on another disk.");
        break;
    default:
        error += msg_id(". The original was kept. Save again or use Save as.");
    }
    return false;
}

unsigned long boot_token();

static bool live_submission(const Publication &attempt) {
    // Ext2 reserves bit 63 for persistent UUID-derived version keys. Small
    // mount serials can repeat after reboot and only permit rescue as a copy.
    return attempt.boot && (attempt.boot == boot_token() || (attempt.target.parent.filesystem & (1UL << 63)));
}

// Never infer publication from errno or matching text alone. Bracket both
// names with the pinned directory's change counter, then recheck the leaf.
StoreResult reconcile(const Directory &dir, const Publication &attempt, std::string &error, bool *changed = nullptr) {
    const auto &target = attempt.target;
    error = "Save outcome unknown. Save again to inspect, or save a copy.";
    file_version_t start{}, end{}, leaf{};
    if (!live_submission(attempt) || !dir.valid() ||
        !same_generation(dir.id, target.parent) || fversion(dir.fd, &start))
        return StoreResult::InspectPending;
    Destination stage(attempt.temporary), disk(target.path);
    auto current = [&](const Destination &entry) {
        if (!same_generation(entry.parent, dir.id)) return false;
        if (szpont_lversion(entry.path.c_str(), &leaf)) return errno == ENOENT && entry.state == FileResult::Missing;
        return entry.state == FileResult::Ok && same_version(leaf, entry.version);
    };
    if (!current(stage) || !current(disk) ||
        fversion(dir.fd, &end) || !same_version(start, end) || !dir.valid())
        return StoreResult::InspectPending;

    auto matches = [&](const Destination &entry) {
        return entry.state == FileResult::Ok && same_version(entry.version, attempt.staged) &&
               same_file(entry.expected, attempt.written) && same_metadata(entry.expected, attempt.written) &&
               entry.before == attempt.contents;
    };
    if (stage.state == FileResult::Missing && matches(disk)) {
        error = "File published after an error. Save again to sync the folder.";
        return StoreResult::SyncPending;
    }
    if (!matches(stage)) return StoreResult::InspectPending;
    if (attempt.guarded_parent && (!same_folder_metadata(dir.path, *attempt.guarded_parent) ||
        (attempt.splits_link() && access(target.path.c_str(), W_OK)) || access(dir.path.c_str(), W_OK | X_OK))) {
        error = "Folder changed or write access denied. Retry Save or save a copy.";
        return StoreResult::InspectPending;
    }
    const bool original = disk.state == target.state && (disk.state == FileResult::Missing ||
        (disk.state == FileResult::Ok && same_version(disk.version, target.version) &&
         same_file(disk.expected, target.expected) && same_metadata(disk.expected, target.expected) &&
         disk.before == target.before));
    if (!original) {
        if (changed) *changed = true;
        error = "Destination changed during publication. Review it or save a copy.";
        return StoreResult::InspectPending;
    }
    error = "Prepared version intact. Retry Save or use Save as for a copy.";
    return StoreResult::NotPublished;
}

std::string profile_error(const char *name, RecoveryState state, int cause) {
    std::string message = msg_id(name);
    message += state == RecoveryState::Conflict ? msg_id(": changed elsewhere") :
               state == RecoveryState::InspectPending ? msg_id(": publication uncertain") :
               state == RecoveryState::SyncPending ? msg_id(": folder sync pending") : msg_id(": not saved");
    if (cause == ENOSPC) message += msg_id(" (ENOSPC: disk full)");
    if (cause == quota_error) message += msg_id(" (EDQUOT: quota exceeded)");
    if (cause == EACCES || cause == EPERM) message += msg_id(" (EACCES: permission denied)");
    if (cause == EIO) message += msg_id(" (EIO: I/O error)");
    if (cause == EROFS) message += msg_id(" (EROFS: read-only volume)");
    return message;
}

// Recheck the pinned volume after the picker/confirmation round trip. The
// sibling becomes the output; neither charge it twice nor reclaim the original.
// Unknown counters leave the decision to create/write/fsync.
static int staging_error(const Directory &dir, uint64_t bytes) {
    if (access(dir.path.c_str(), W_OK | X_OK)) return errno;
    struct statfs fs{};
    if (fstatfs(dir.fd, &fs)) return 0;
    if (fs.f_flags & ST_RDONLY) return EROFS;
    if (fs.f_files && !fs.f_ffree) return ENOSPC;
    const auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (unit && fs.f_blocks && fs.f_bavail <= fs.f_blocks &&
        (!fs.f_bavail || bytes / unit + (bytes % unit != 0) > fs.f_bavail)) return ENOSPC;
    return 0;
}

StoreResult prepare_file(const Directory &dir, const Destination &target, const std::string &contents,
                       const Buffer &buffer, Publication &attempt, std::string &error, SaveIssue *issue = nullptr) {
    auto failure = [&](int code, const char *what) {
        if (issue) issue->cause = code;
        return report_save_error(code, what, error);
    };
    const auto &path = target.path;
    const auto &expected = target.expected;
    const bool exists = target.state == FileResult::Ok;
    if (int code = staging_error(dir, contents.size())) {
        failure(code, "Cannot stage file");
        return StoreResult::Rejected;
    }
    std::string temporary;
    int fd = dir.temporary(temporary, ".szpontedit-");
    if (fd < 0) {
        const int cause = errno;
        if (!dir.valid()) {
            error = "Folder changed. Use Save as to choose a new location.";
            return StoreResult::Conflict;
        }
        if (cause == EACCES || cause == EPERM) {
            if (issue) issue->cause = cause;
            error = "No write permission in this folder. Use Save as in another folder.";
            std::printf("[SzpontEdit] Save rejected: temporary file permission denied\n");
        } else {
            failure(cause, "File creation failed");
        }
        return StoreResult::Rejected;
    }
    file_version_t staged {};
    bool conflict = false;
    bool ok = fversion(fd, &staged) == 0;
    if (!ok) failure(errno, "File version unavailable");
    for (size_t offset = 0; ok && offset < contents.size();) {
        auto size = write(fd, contents.data() + offset, contents.size() - offset);
        if (size <= 0) {
            const int cause = size < 0 ? errno : EIO;
            if (cause == EINTR) continue;
            ok = failure(cause, "Write failed");
            break;
        }
        offset += static_cast<size_t>(size);
    }
    struct stat written {};
    auto inspect_temporary = [&]() {
        if (fstat(fd, &written) != 0) return failure(errno, "File check failed");
        if (!exists || same_ownership(written, expected)) return true;
        if (issue) issue->cause = EACCES;
        error = "Saving would change file ownership. Use Save as to keep your edits.";
        std::printf("[SzpontEdit] Save rejected: temporary file ownership mismatch\n");
        return false;
    };
    const mode_t permissions = expected.st_mode & 0777;
    // Never grant the destination's group permissions to a different group.
    if (ok && exists) {
        ok = inspect_temporary();
        if (ok && fchmod(fd, permissions) != 0)
            ok = failure(errno, "Setting permissions failed");
    }
    // Bind the version to the bytes and metadata we actually intend to publish.
    // Even a write through another descriptor during staging must not slip in.
    if (ok && fversion(fd, &staged) != 0) ok = failure(errno, "File version failed");
    if (ok && issue) issue->phase = SavePhase::FileSync;
    if (ok && fsync(fd) != 0) ok = failure(errno, "File sync failed");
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
            ok = failure(errno, "File verification failed");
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
    if (close(fd) != 0 && ok) ok = failure(errno, "File close failed");
    if (!ok) {
        if (staged.filesystem) dir.publish(temporary, nullptr, staged);
        if (conflict) {
            // Diagnose only after rejection; this lookup never authorizes a rename.
            Destination now(path);
            auto reason = classify(now, target.before, exists ? &expected : nullptr);
            if (!same_generation(now.parent, target.parent)) error = "Destination folder changed or unavailable.";
            else if (exists && now.state == FileResult::Ok && !same_generation(now.version, target.version))
                report_conflict(Conflict::Replaced, Phase::Destination, error);
            else if (!report_conflict(reason, Phase::Destination, error))
                error = "File changed. Use Save as (Ctrl+Shift+S) to keep your edits.";
            return StoreResult::Conflict;
        }
        return StoreResult::Rejected;
    }
    attempt = Publication{target, temporary, contents, written, staged, buffer};
    attempt.boot = boot_token();
    attempt.archived = !exists;
    if (issue) issue->publication = PublicationState::Prepared;
    return StoreResult::NotPublished;
}

} // namespace

Destination::Destination(const std::string &name) : path(name) {
    errno = 0;
    state = load_file(path, before, expected, version, parent);
    if (state == FileResult::Unavailable) read_error = errno;
}

namespace Utf16 = SzpontDesktop::Utf16;

static void prefer_common_ending(Buffer &out) {
    size_t counts[128]{};
    for (char tag : out.endings) ++counts[unsigned(tag)];
    // Most frequent ending, first occurrence breaks ties.
    auto most = *std::max_element(counts, counts + 128);
    for (char tag : out.endings) {
        if (counts[unsigned(tag)] == most) { out.preferred = tag; break; }
    }
}

static Buffer normalize_lines(std::string_view bytes, Encoding encoding = Encoding::Utf8) {
    Buffer out;
    out.encoding = encoding;
    constexpr char lf = Buffer::lf, cr = Buffer::cr, crlf = Buffer::crlf;
    out.text.reserve(bytes.size());
    for (size_t i = 0; i < bytes.size(); ++i) {
        char c = bytes[i];
        if (c != '\r' && c != '\n') {
            out.text += c;
            continue;
        }
        char tag = lf;
        if (c == '\r') {
            tag = cr;
            if (i + 1 < bytes.size() && bytes[i + 1] == '\n') { ++i; tag = crlf; }
        }
        out.text += '\n';
        out.endings += tag;
    }
    prefer_common_ending(out);
    return out;
}

namespace LegacyText = SzpontDesktop::LegacyText;

static const LegacyText::CodePage &code_page(Encoding kind) {
    return kind == Encoding::Windows1250 ? LegacyText::windows1250 : LegacyText::iso88592;
}

const char *encoding_name(Encoding encoding) {
    switch (encoding) {
    case Encoding::Utf8: return "UTF-8";
    case Encoding::Utf8Bom: return "UTF-8 BOM";
    case Encoding::Utf16LE: return "UTF-16LE";
    case Encoding::Utf16BE: return "UTF-16BE";
    case Encoding::Utf16RawLE: return "UTF-16LE (no BOM)";
    case Encoding::Utf16RawBE: return "UTF-16BE (no BOM)";
    case Encoding::Windows1250: return "Windows-1250";
    case Encoding::Iso88592: return "ISO-8859-2";
    }
    return "Unknown";
}

bool Buffer::decode(std::string_view bytes, Encoding interpretation) {
    if (bytes.size() > SzpontUI::max_text_bytes) return false;
    Encoding kind = Encoding::Utf8;
    std::string decoded;
    std::string framed;
    // Supply a virtual BOM only to the UTF-16 reader. Keep the original
    // bytes and the absence of a signature in the editable baseline.
    if (raw_utf16(interpretation)) {
        framed = little_utf16(interpretation) ? "\xff\xfe" : "\xfe\xff";
        framed.append(bytes);
        bytes = framed;
    }
    if (single_byte(interpretation)) {
        kind = interpretation;
        const auto &page = code_page(kind);
        decoded.reserve(bytes.size());
        for (unsigned char byte : bytes) {
            auto c = page.decode(byte);
            if (!c) return false;
            if (c < 128) decoded += char(c);
            else decoded += SzpontUI::Utf8::encode(c);
        }
        bytes = decoded;
    } else if (Utf16::has_bom(bytes)) {
        kind = raw_utf16(interpretation) ? interpretation :
               bytes.front() == '\xff' ? Encoding::Utf16LE : Encoding::Utf16BE;
        decoded.reserve(bytes.size());
        if (!Utf16::read_text(bytes, bytes.size(), [&](unsigned c) {
            decoded += SzpontUI::Utf8::encode(c);
            return true;
        })) return false;
        bytes = decoded;
    } else {
        if (!SzpontUI::Utf8::valid(bytes)) return false;
        if (bytes.substr(0, 3) == "\xef\xbb\xbf") {
            kind = Encoding::Utf8Bom;
            bytes.remove_prefix(3);
        }
    }
    // CRLF is one byte in the editor. Check the logical UTF-8 size after
    // normalization so a valid mixed-ending save always opens again.
    auto normalized = normalize_lines(bytes, kind);
    if (normalized.text.size() > SzpontUI::max_text_bytes) return false;
    *this = std::move(normalized);
    return true;
}

// R4 extends the R3 flags: bit 2 selects UTF-16, bit 0 then selects BE.
std::string Buffer::metadata() const {
    int format = (int(encoding) / 2) * 4 + (int(encoding) & 1);
    std::string data{preferred, char('0' + format + 2 * converted)};
    data += endings;
    return data;
}

void Buffer::restore_metadata(std::string_view data) {
    preferred = data[0];
    int flags = data[1] - '0';
    encoding = Encoding((flags / 4) * 2 + (flags & 1));
    converted = flags & 2;
    endings.assign(data.substr(2));
}

namespace {
using View = SzpontUI::TextArea::ViewState;

size_t indent_columns(std::string_view prefix) {
    size_t column = 0;
    for (char c : prefix)
        column += c == '\t' ? Indentation::stop - column % Indentation::stop : 1;
    return column;
}

template<class Visit>
void visit_indents(std::string_view text, const View &view, Visit visit) {
    const auto low = std::min(view.anchor, view.cursor), high = std::max(view.anchor, view.cursor);
    for (size_t start = 0; start < text.size();) {
        const size_t end = std::min(text.find('\n', start), text.size());
        auto line = text.substr(start, end - start);
        auto prefix = line.substr(0, line.find_first_not_of(" \t"));
        // A selection ending at column zero excludes that last line.
        bool included = low == high || (start < high && end >= low);
        visit(start, prefix, indent_columns(prefix), prefix.size() == line.size(), included);
        start = end + 1;
    }
}
} // namespace

Indentation Buffer::indentation(const View &view) const {
    Indentation info;
    size_t steps[17]{}, previous = 0;
    visit_indents(text, view, [&](size_t, std::string_view prefix, size_t columns, bool blank, bool included) {
        const auto tabs = size_t(std::count(prefix.begin(), prefix.end(), '\t'));
        if (included) {
            if (tabs) ++info.to_spaces;
            if (tabs != columns / info.stop || prefix.substr(0, tabs).find(' ') != prefix.npos)
                ++info.to_tabs;
        }
        // Whitespace-only lines can be converted, but are weak style evidence.
        if (blank) return;
        if (columns) {
            if (!tabs) ++info.spaces;
            else if (tabs == prefix.size()) ++info.tabs;
            else ++info.mixed;
        }
        const size_t delta = std::max(columns, previous) - std::min(columns, previous);
        if (delta && delta <= 16) ++steps[delta];
        previous = columns;
    });
    for (size_t i = 1; i <= 16; ++i)
        if (steps[i] > steps[info.step]) info.step = i;
    return info;
}

std::string Indentation::description() const {
    const char *style = !spaces && !tabs && !mixed ? "No indent" :
        !mixed && !tabs ? "Spaces" : !mixed && !spaces ? "Tabs" :
        spaces > tabs + mixed ? "Mixed (mostly spaces)" :
        tabs > spaces + mixed ? "Mixed (mostly tabs)" : "Mixed";
    return msg_id(style) + msg_id(" · Suggested step: ") + std::to_string(step) + msg_id(" · Tab: ") + std::to_string(stop);
}

static void layout_edit(const Buffer &source, Buffer &&target, const View &view,
                        size_t mapped_low, size_t mapped_high, LayoutEdit &edit);

bool Buffer::reindent(const View &view, bool tabs, LayoutEdit &edit, std::string &error) const {
    constexpr size_t stop = Indentation::stop;
    Buffer target = *this;
    target.text.clear();
    auto &out = target.text;
    const size_t low = std::min(view.anchor, view.cursor), high = std::max(view.anchor, view.cursor);
    size_t mapped_low = low, mapped_high = high, copied = 0;
    visit_indents(text, view, [&](size_t start, std::string_view prefix, size_t columns, bool, bool included) {
        if (!included || !columns || out.size() > SzpontUI::max_text_bytes) return;
        out.append(text, copied, start - copied);
        size_t count = tabs ? columns / stop : 0;
        size_t spaces = columns - count * stop;
        auto map = [&](size_t pos, size_t &mapped, bool trailing) {
            if (pos < start) return;
            if (pos >= start + prefix.size()) {
                mapped = out.size() + count + spaces + (pos - start - prefix.size());
                return;
            }
            size_t col = indent_columns(prefix.substr(0, pos - start));
            // Round outwards if a selection boundary falls inside a new tab.
            mapped = out.size() + (col < count * stop ? (col + (trailing ? stop - 1 : 0)) / stop
                                                      : count + (col - count * stop));
        };
        map(low, mapped_low, false);
        map(high, mapped_high, high != low);
        out.append(count, '\t').append(spaces, ' ');
        copied = start + prefix.size();
    });
    out.append(text, copied, text.npos);
    if (!target.valid_edit(error)) return false;
    layout_edit(*this, std::move(target), view, mapped_low, mapped_high, edit);
    return true;
}

CleanupPreview Buffer::cleanup(const View &view, CleanupOptions options) const {
    CleanupPreview plan;
    const auto low = std::min(view.anchor, view.cursor), high = std::max(view.anchor, view.cursor);
    if (text.empty() || high > text.size() || (options.selection && low == high)) return plan;
    const size_t begin = options.selection ? low : 0, limit = options.selection ? high : text.size();
    Buffer target = *this;
    auto &out = target.text;
    size_t mapped_low = low, mapped_high = high;
    if (options.trim) {
        out.clear();
        size_t copied = 0;
        uint32_t line = 0;
        for (size_t start = 0; start < limit;) {
            ++line;
            const auto end = std::min(text.find('\n', start), text.size());
            // A partial selection must reach the real end of the line.
            if (end > limit) break;
            size_t cut = end;
            uint32_t tabs = 0;
            while (cut > start && cut > begin && (text[cut - 1] == ' ' || text[cut - 1] == '\t'))
                tabs += text[--cut] == '\t';
            if (cut != end) {
                plan.trims.push_back({line, uint32_t(end - cut) - tabs, tabs});
                out.append(text, copied, cut - copied);
                copied = end;
                if (low > cut) mapped_low -= std::min(low, end) - cut;
                if (high > cut) mapped_high -= std::min(high, end) - cut;
            }
            start = end + 1;
        }
        out.append(text, copied, text.npos);
    }
    if (limit == text.size() && !out.empty()) {
        // Retain the first separator with its original tag. Never consume a
        // whitespace-only line unless trimming actually emptied it.
        if (options.blanks) {
            const size_t floor = options.selection ? mapped_low : 0;
            while (out.size() > floor && out.size() >= 2 && out.back() == '\n' && out[out.size() - 2] == '\n') {
                out.pop_back();
                target.endings.pop_back();
                ++plan.removed_lines;
            }
            mapped_low = std::min(mapped_low, out.size());
            mapped_high = std::min(mapped_high, out.size());
        }
        if (options.final_break && out.back() != '\n') {
            out += '\n';
            target.endings += preferred;
            plan.added_break = preferred;
            if (high == text.size() && low != high) ++mapped_high;
        }
    }
    if (plan.count() && target.valid_edit(plan.error))
        layout_edit(*this, std::move(target), view, mapped_low, mapped_high, plan.edit);
    return plan;
}

static void layout_edit(const Buffer &source, Buffer &&target, const View &view,
                        size_t mapped_low, size_t mapped_high, LayoutEdit &edit) {
    const auto low = std::min(view.anchor, view.cursor), high = std::max(view.anchor, view.cursor);
    auto &out = target.text;

    // TextArea records a single splice, mapping a leading endpoint to the
    // start of its hit and a trailing endpoint to the end. Split at both
    // endpoints and emit the suffix as an EOF insertion so the trailing
    // endpoint stays before it, including on redo and reversed selections.
    edit = {};
    auto range = [&](size_t from, size_t to, size_t length) {
        edit.ranges.push_back({uint32_t(from), uint32_t(to)});
        edit.replacement.lengths.push_back(uint32_t(length));
    };
    if (low) range(0, low, mapped_low);
    if (low != high) range(low, high, mapped_high - mapped_low);
    if (high < source.text.size()) range(high, source.text.size(), 0);
    if (out.size() > mapped_high) range(source.text.size(), source.text.size(), out.size() - mapped_high);
    edit.replacement.text = std::move(out);
    edit.replacement.metadata = {source.endings, std::move(target.endings)};
}

void Buffer::edit(const SzpontUI::TextArea::Change &change) {
    using Direction = SzpontUI::TextArea::Direction;
    auto &tags = change.metadata;
    const bool undo = change.direction == Direction::Undo;
    if (change.metadata_only) {
        restore_metadata(undo ? tags.before : tags.after);
        return;
    }
    // Regex splices supply both separator slices: captures may reorder or
    // duplicate original breaks, unlike a repeated literal replacement.
    if (change.direction == Direction::Commit && !change.line_indent && tags.before.empty() && tags.after.empty()) {
        auto breaks = [](std::string_view s) -> size_t { return std::count(s.begin(), s.end(), '\n'); };
        tags.before = endings.substr(change.line, breaks(change.removed));
        // Enter and plain logical breaks use the document default. Explicit
        // CR/CRLF clipboard input retains its own map, never its BOM flag.
        auto inserted = change.input.find('\r') == change.input.npos
            ? std::string(breaks(change.input), preferred) : normalize_lines(change.input).endings;
        if (!change.count) tags.after = std::move(inserted);
        else {
            // Replace All is one splice, but the gaps between hits are copies.
            size_t offset = 0, line = 0;
            for (size_t i = 0; i < change.count; ++i) {
                const auto &hit = change.matches[i];
                size_t start = hit.start - change.position;
                size_t gap = breaks(change.removed.substr(offset, start - offset));
                tags.after.append(tags.before, line, gap);
                tags.after += inserted;
                line += gap + breaks(change.removed.substr(start, hit.end - hit.start));
                offset = hit.end - change.position;
            }
        }
    }
    // Indentation only changes prefixes, so its separator slice stays in place.
    if (!change.line_indent)
        endings.replace(change.line, (undo ? tags.after : tags.before).size(), undo ? tags.before : tags.after);
    text.replace(change.position, change.removed.size(), change.inserted);
}

bool Buffer::valid_edit(std::string &error) const {
    // Like typing, a splice can introduce Unicode outside the output page.
    // Keep it editable and recoverable until the user chooses a save format.
    std::string encoded;
    bool unsupported;
    if (serialize(encoded, error, &unsupported)) return true;
    if (!unsupported) return false;
    error.clear();
    return true;
}

void Buffer::convert_format(Encoding target, char ending) {
    encoding = target;
    if (ending && (preferred != ending || endings.find_first_not_of(ending) != endings.npos)) {
        converted = true;
        preferred = ending;
        endings.assign(endings.size(), ending);
    }
}

bool Buffer::serialize(std::string &bytes, std::string &error, bool *unrepresentable, bool continuation,
                       bool report_all) const {
    if (unrepresentable) *unrepresentable = false;
    if (text.size() > SzpontUI::max_text_bytes || !SzpontUI::Utf8::valid(text) ||
        text.find('\r') != text.npos || endings.find_first_not_of("LWC") != endings.npos ||
        endings.size() != size_t(std::count(text.begin(), text.end(), '\n'))) {
        error = "Invalid text or line ending map.";
        return false;
    }
    bytes.clear();
    bytes.reserve(text.size() + 3);
    if (!continuation && encoding == Encoding::Utf8Bom) bytes += "\xef\xbb\xbf";
    if (!continuation && encoding == Encoding::Utf8 && text.compare(0, 3, "\xef\xbb\xbf") == 0) {
        error = "Leading U+FEFF requires an encoding with BOM.";
        return false;
    }
    size_t line = 0;
    for (char c : text) {
        if (c != '\n') { bytes += c; continue; }
        char tag = endings[line++];
        // A newly empty line between bare CR and LF must still decode as
        // two breaks. Encode the second as CRLF in this ambiguous case.
        if (tag != lf || (!bytes.empty() && bytes.back() == '\r')) bytes += '\r';
        if (tag != cr) bytes += '\n';
    }
    if (single_byte(encoding) || raw_utf16(encoding) || encoding == Encoding::Utf16LE || encoding == Encoding::Utf16BE) {
        auto page = single_byte(encoding) ? &code_page(encoding) : nullptr;
        std::string source = std::move(bytes);
        bytes.clear();
        auto unit = [&](unsigned u) {
            bool le = little_utf16(encoding);
            bytes += char(le ? u : u >> 8);
            bytes += char(le ? u >> 8 : u);
        };
        if (!page && !continuation && !raw_utf16(encoding)) unit(0xfeff);
        unsigned examples[6]{};
        size_t missing = 0, shown = 0;
        // UTF-8 was validated before expanding the ASCII separators.
        for (size_t i = 0; i < source.size();) {
            unsigned c = static_cast<unsigned char>(source[i++]);
            if (c >= 128) {
                unsigned more = c < 0xe0 ? 1 : c < 0xf0 ? 2 : 3;
                c &= 0x3f >> more;
                while (more--) c = (c << 6) | (source[i++] & 63);
            }
            if (page) {
                unsigned byte = page->encode(c);
                if (!byte) {
                    if (unrepresentable) *unrepresentable = true;
                    if (report_all) {
                        ++missing;
                        if (shown < 6 && std::find(examples, examples + shown, c) == examples + shown)
                            examples[shown++] = c;
                        continue;
                    }
                    char code[16];
                    std::snprintf(code, sizeof(code), "%04X.", c);
                    error = encoding_name(encoding) + msg_id(" cannot encode U+") + code;
                    bytes.clear();
                    return false;
                }
                bytes += char(byte);
                continue;
            }
            if (!Utf16::text_scalar(c)) {
                error = "Unsupported control character in UTF-16 text.";
                return false;
            }
            if (c < 0x10000) unit(c);
            else {
                c -= 0x10000;
                unit(0xd800 + (c >> 10));
                unit(0xdc00 + (c & 1023));
            }
            if (bytes.size() > SzpontUI::max_text_bytes) break;
        }
        if (missing) {
            bytes.clear();
            error = msg_id("Unsupported characters: ") + std::to_string(missing);
            for (size_t i = 0; i < shown; ++i) {
                char code[20];
                std::snprintf(code, sizeof(code), " U+%04X", examples[i]);
                error += code;
            }
            return false;
        }
    }
    if (bytes.size() > SzpontUI::max_text_bytes) {
        error = "File exceeds 2 MiB with this encoding and line ending format.";
        return false;
    }
    return true;
}

std::optional<uint64_t> Buffer::serialized_size(std::string &error, bool *unsupported, bool continuation) const {
    std::string bytes;
    if (!serialize(bytes, error, unsupported, continuation)) return std::nullopt;
    return bytes.size();
}

static const char *ending_name(char tag) {
    return tag == Buffer::lf ? "LF" : tag == Buffer::cr ? "CR" : "CRLF";
}

std::string Buffer::format() const {
    std::string label = encoding_name(encoding);
    if (!endings.empty() && endings.find_first_not_of(endings.front()) != endings.npos) label += msg_id(" Mixed");
    else if (!endings.empty() && endings.front() != preferred) label += std::string(" ") + ending_name(endings.front());
    return label + " / " + ending_name(preferred);
}

bool Document::can_autosave() const {
    return !preview && !path.empty() && path.front() == '/' && version.filesystem && parent.filesystem &&
           S_ISREG(identity.st_mode) && (identity.st_mode & 0222) &&
           replacement_conflict(identity) == Conflict::None && !recovered && !sync_pending &&
           !publication_barrier && !unresolved;
}

bool Document::dirty(const Buffer &buffer) const {
    if (preview) return false;
    return recovered || sync_pending || unresolved || buffer.encoding != baseline.encoding || buffer.preferred != baseline.preferred ||
           buffer.text != baseline.text ||
           buffer.endings != baseline.endings;
}

// The durable snapshot contains both the submitted revision and the live
// editor buffer. A retry never serializes newer edits as the old submission.
static StoreResult finish_publication(Document &doc, const Directory &dir, std::shared_ptr<Publication> attempt,
                                      const Buffer &live, RecoveryStore &store, std::string &error, FileJob &job,
                                      bool sync_only = false) {
    auto &issue = job.issue;
    doc.unresolved = attempt;
    issue.needed = 0;
    issue.phase = SavePhase::Publish;
    auto checkpoint = [&]() {
        if (store.publish(doc, live, error)) return true;
        issue.account(SavePhase::Recovery, errno, SaveBatch::recovery_cost(doc, live));
        return false;
    };
    auto state = reconcile(dir, *attempt, error);
    issue.publication = state == StoreResult::NotPublished ? PublicationState::Prepared : PublicationState::Uncertain;
    if (sync_only && state != StoreResult::SyncPending) return StoreResult::InspectPending;
    const auto &target = attempt->target;
    if (state == StoreResult::NotPublished) {
        if (!checkpoint()) return StoreResult::InspectPending;
        if (fsync(dir.fd)) {
            issue.phase = SavePhase::PrepareSync;
            issue.cause = errno;
            error = profile_error("Prepared file", RecoveryState::SyncPending, errno) + msg_id(". Retry Save or save a copy.");
            return StoreResult::InspectPending;
        }
        if (!attempt->archived) {
            Document next;
            next.path = target.path;
            next.identity = attempt->written;
            next.version = attempt->staged;
            next.parent = target.parent;
            next.parent_info.capture(dir.fd);
            next.saved = attempt->contents;
            if (!attempt->archive) attempt->archive.emplace();
            if (!RecoveryStore::stage_version(target, next, attempt->previous, *attempt->archive)) {
                issue.account(SavePhase::Archive, errno, std::max(target.before.size(), attempt->archive->bytes.size()));
                error = profile_error("Versions", attempt->archive->state, issue.cause) + msg_id(". Retry Save or save a copy.");
                return StoreResult::InspectPending;
            }
            attempt->archive.reset();
            attempt->archived = true;
            if (!checkpoint()) return StoreResult::InspectPending;
        }
        if (reconcile(dir, *attempt, error) != StoreResult::NotPublished) return StoreResult::InspectPending;
        if (job.superseded()) {
            // Retire the durable intent before removing its sibling. A queued
            // checkpoint can then record the newer edit without reviving it.
            doc.unresolved.reset();
            if (!store.publish(doc, live, error)) {
                doc.unresolved = attempt;
                return StoreResult::InspectPending;
            }
            dir.publish(attempt->temporary, nullptr, attempt->staged);
            error = "Document changed during save. Choose the destination again.";
            return StoreResult::Conflict;
        }
        if (access(dir.path.c_str(), W_OK | X_OK) ||
            (target.state == FileResult::Ok && access(target.path.c_str(), W_OK))) {
            issue.cause = errno;
            report_save_error(issue.cause, "Publication denied", error);
            return StoreResult::InspectPending;
        }
        bool renamed = dir.publish(attempt->temporary, target.path.c_str(), attempt->staged,
                                   target.state == FileResult::Ok ? &target.version : nullptr, nullptr, nullptr, &store,
                                   nullptr, attempt->guarded_parent ? &*attempt->guarded_parent : nullptr);
        int cause = errno;
        state = reconcile(dir, *attempt, error);
        if (state == StoreResult::InspectPending) issue.publication = PublicationState::Uncertain;
        if (!renamed && state != StoreResult::SyncPending) issue.cause = cause;
        if (!renamed && state == StoreResult::NotPublished)
            error = profile_error("Prepared file", RecoveryState::Unpublished, cause) + msg_id(". Retry Save or save a copy.");
    }
    if (state != StoreResult::SyncPending || !attempt->archived) return StoreResult::InspectPending;
    // A missing stage and the exact successor at the destination require only
    // a barrier, even if the original rename reported an error.
    if (sync_document(dir, error, issue) != StoreResult::Saved) {
        // Keep the barrier with the intent even if typing dismisses the panel.
        doc.sync_pending = doc.publication_barrier = true;
        return StoreResult::SyncPending;
    }
    if (reconcile(dir, *attempt, error) != StoreResult::SyncPending) {
        issue.publication = PublicationState::Uncertain;
        return StoreResult::InspectPending;
    }
    doc.path = target.path;
    doc.parent = target.parent;
    doc.parent_info.capture(dir.fd);
    doc.identity = attempt->written;
    doc.version = attempt->staged;
    doc.saved = attempt->contents;
    doc.baseline = attempt->submitted;
    doc.recovered = doc.sync_pending = doc.publication_barrier = false;
    doc.unresolved.reset();
    if (doc.dirty(live)) {
        error = "Earlier revision synced. Save again to write newer edits.";
        return StoreResult::SyncedEarlier;
    }
    error.clear();
    return StoreResult::Saved;
}

bool Document::can_split(const Destination &disk) const {
    const auto directory = folder(path);
    return !preview && !sync_pending && !publication_barrier && !path.empty() && path == disk.path &&
           disk.state == FileResult::Ok && same_generation(parent, disk.parent) &&
           S_ISDIR(parent_info.identity.st_mode) && same_folder_metadata(directory, parent_info.identity) &&
           same_version(version, disk.version) && same_file(identity, disk.expected) &&
           same_metadata(identity, disk.expected) && saved == disk.before &&
           replacement_conflict(identity, true) == Conflict::None && (identity.st_mode & 0222) &&
           !access(path.c_str(), W_OK) && !access(directory.c_str(), W_OK | X_OK);
}

StoreResult Document::save(const Destination &target, const Buffer &buffer, std::string &error,
                           RecoveryStore &store, bool rescue, bool split_link, FileJob &job, bool recreate) {
    error.clear();
    auto &issue = job.issue;
    const bool sync_only_retry = job.resuming && issue.publication == PublicationState::SyncPending;
    issue = {0, SavePhase::Stage, folder(target.path), target.parent};
    if (preview) {
        error = "Read-only preview. Export a selection to a new file.";
        return StoreResult::Rejected;
    }
    Directory dir(folder(target.path));
    if (recreate && (rescue || split_link || unresolved || sync_pending || path.empty() ||
        (job.batch && job.batch->entries.at(job.batch_index).choice != SaveBatch::Choice::Recreate) ||
        path != target.path || target.state != FileResult::Missing || !same_generation(parent, target.parent) ||
        inspect().change != DiskChange::Deleted || access(dir.path.c_str(), W_OK | X_OK))) {
        error = "Name no longer free, folder changed or access denied. Buffer kept.";
        return StoreResult::Conflict;
    }
    if (split_link && (rescue || unresolved || !can_split(target) ||
        !same_version(parent, dir.id) || !same_version(parent, target.parent) ||
        (job.batch && job.batch->entries.at(job.batch_index).choice != SaveBatch::Choice::Split))) {
        error = "File, links, folder or write access changed. Review again (F7).";
        return StoreResult::Conflict;
    }
    if (unresolved && !rescue) {
        if (target.path != unresolved->target.path) {
            error = "Finish the pending save or choose a new filename for a copy.";
            return StoreResult::Rejected;
        }
        const bool barrier_only = job.batch && unresolved->guarded_parent &&
            job.batch->entries.at(job.batch_index).choice != (unresolved->splits_link() ?
                SaveBatch::Choice::Split : SaveBatch::Choice::Recreate);
        if (!job.batch && recovered && unresolved->splits_link() && !publication_barrier && !sync_only_retry &&
            (!job.confirm_prepared_split || job.superseded() || buffer.text != unresolved->submitted.text ||
             buffer.metadata() != unresolved->submitted.metadata())) {
            error = "Prepared split requires a fresh confirmation of the same draft. Save a copy if edited.";
            return StoreResult::Conflict;
        }
        return finish_publication(*this, dir, std::make_shared<Publication>(*unresolved), buffer, store, error, job,
                                  sync_only_retry || publication_barrier || barrier_only);
    }
    std::string text;
    bool unsupported;
    if (!buffer.serialize(text, error, &unsupported))
        return unsupported ? StoreResult::Unrepresentable : StoreResult::Rejected;
    issue.needed = text.size();
    if (job.superseded() || (job.approved_bytes && *job.approved_bytes != text.size())) {
        error = "Document changed. Choose the destination again.";
        return StoreResult::Conflict;
    }
    if (target.state == FileResult::Unavailable && target.read_error) {
        issue.cause = target.read_error;
        if (issue.protected_destination()) {
            error = "Cannot inspect destination. Save a copy with a new name.";
            return StoreResult::Rejected;
        }
    }
    if (!dir.valid() || !same_generation(dir.id, target.parent) ||
        (target.path == path && !same_generation(parent, dir.id))) {
        error = "Folder changed or unavailable. Use Save as to choose a new location.";
        return StoreResult::Conflict;
    }
    if (target.path == path && !recreate) {
        const bool sync_only = sync_pending;
        auto conflict = classify(target, saved, &identity, sync_only);
        if (split_link && conflict == Conflict::MultipleLinks)
            conflict = replacement_conflict(target.expected, true);
        if (report_conflict(conflict, Phase::OpenDocument, error))
            return conflict == Conflict::MultipleLinks ? StoreResult::MultipleLinks : StoreResult::Conflict;
        if (!same_version(target.version, version)) {
            error = "The file changed since you opened it. Save as a new file to keep your edits.";
            return StoreResult::Conflict;
        }
        if (sync_only) {
            auto result = sync_document(dir, error, issue);
            if (inspect().change != DiskChange::Unchanged) {
                error = "File changed during folder sync. Review before saving.";
                return StoreResult::Conflict;
            }
            sync_pending = result == StoreResult::SyncPending;
            if (sync_pending) return result;
            publication_barrier = false;
            if (text != saved) {
                error = "Earlier revision synced. Save again to write newer edits.";
                return StoreResult::SyncedEarlier;
            }
            baseline = buffer;
            recovered = false;
            return result;
        }
    } else if (report_conflict(replacement_conflict(target), Phase::Destination, error)) {
        return StoreResult::Conflict;
    }
    auto attempt = std::make_shared<Publication>();
    auto result = prepare_file(dir, target, text, buffer, *attempt, error, &issue);
    if (result != StoreResult::NotPublished) return result;
    if (job.superseded()) {
        dir.publish(attempt->temporary, nullptr, attempt->staged);
        error = "Document changed during save. Choose the destination again.";
        return StoreResult::Conflict;
    }
    if (split_link || recreate) attempt->guarded_parent = parent_info.identity;
    if ((rescue || recreate || split_link) && job.batch && !job.batch->stage_creation(job, *attempt, error)) {
        issue.account(SavePhase::Batch, errno, job.batch->pending.bytes.size());
        dir.publish(attempt->temporary, nullptr, attempt->staged);
        return StoreResult::Rejected;
    }
    if (rescue) {
        // Emergency export remains possible even when HOME is full/read-only.
        // It can only create a new name and never consumes the pending save.
        if (job.superseded() || (job.selection && job.selection->conflict())) {
            dir.publish(attempt->temporary, nullptr, attempt->staged);
            error = "Document or destination changed. Choose another name.";
            return StoreResult::Conflict;
        }
        job.copy_intent = attempt;
        issue.phase = SavePhase::Publish;
        issue.needed = 0;
        if (target.state != FileResult::Missing || !dir.publish(attempt->temporary, target.path.c_str(), attempt->staged)) {
            issue.cause = errno;
            error = "Copy not confirmed. Check the destination or choose another name.";
            return StoreResult::Rejected;
        }
        auto synced = sync_document(dir, error, issue);
        if (synced == StoreResult::Saved && reconcile(dir, *attempt, error) != StoreResult::SyncPending) {
            issue.publication = PublicationState::Uncertain;
            return StoreResult::Conflict;
        }
        if (synced == StoreResult::Saved) error.clear();
        return synced;
    }
    if (target.path == path) attempt->previous = baseline.encoding;
    return finish_publication(*this, dir, std::move(attempt), buffer, store, error, job);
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

// RA wraps the R7/R8/R9 payload in the same checksummed, leased record.
// Store only bounded comparison keys, never rendered rows or disk text.
struct ReviewHeader {
    ConflictReview::Versions versions;
    uint32_t count, active;
    unsigned long payload_version;
};
constexpr size_t review_limit = sizeof(ReviewHeader) + ConflictReview::limit * sizeof(ConflictReview::Part);
static_assert(sizeof(ConflictReview::Part) == 40, "RA review record layout");

bool decode_review(std::string &payload, Recovery &item, char &version) {
    ReviewHeader h{};
    if (payload.size() < sizeof(h)) return false;
    std::memcpy(&h, payload.data(), sizeof(h));
    if (!h.count || h.count > ConflictReview::limit || h.active >= h.count ||
        h.payload_version < '7' || h.payload_version > '9') return false;
    size_t bytes = h.count * sizeof(ConflictReview::Part);
    if (payload.size() < sizeof(h) + bytes) return false;
    auto review = std::make_shared<ConflictReview>();
    review->versions = h.versions;
    review->active = h.active;
    review->parts.resize(h.count);
    std::memcpy(review->parts.data(), payload.data() + sizeof(h), bytes);
    for (const auto &p : review->parts) {
        if (p.choice > Resolution::Both) return false;
        for (size_t side = 0; side < 3; ++side)
            if (p.first[side] > p.last[side] || p.last[side] > 65536) return false;
    }
    version = char(h.payload_version);
    payload.erase(0, sizeof(h) + bytes);
    item.review = std::move(review);
    return true;
}

// R2 adds the original parent and a checksum covering lengths, sequence and
// payload. A damaged but still valid UTF-8 record must not win over its peer.
// R7 binds a complete record to its session and inode, even before rename.
// Mount generations can change across boots; use live versions for mutations.
struct RecordOwner {
    unsigned long folder, lease, record;
};

unsigned long checksum(const RecoveryHeader &header, const Document &doc, const std::string &text,
                       const RecordOwner &owner) {
    unsigned long hash = 14695981039346656037UL;
    auto add = [&](const void *data, size_t length) {
        auto bytes = static_cast<const unsigned char *>(data);
        for (size_t i = 0; i < length; ++i) hash = (hash ^ bytes[i]) * 1099511628211UL;
    };
    add(&header, sizeof(header));
    if (header.magic[7] >= '7') add(&owner, sizeof(owner));
    add(&doc.parent, sizeof(doc.parent));
    add(doc.path.data(), doc.path.size());
    add(doc.saved.data(), doc.saved.size());
    add(text.data(), text.size());
    return hash;
}

// Worker diagnostics carry stable catalog keys and the original errno, never
// a locale-dependent strerror buffer captured when the operation finished.
static std::string system_diagnostic(int cause) {
    const char *reason;
    switch (cause) {
    case quota_error: reason = "Disk quota exceeded"; break;
    case EAGAIN: reason = "Data changed, retry"; break;
    case EOVERFLOW: case EFBIG: reason = "File too large"; break;
    case EPERM: reason = "Operation not permitted"; break;
    case ENOENT: reason = "No such file or directory"; break;
    case EIO: reason = "Input/output error"; break;
    case EACCES: reason = "Permission denied"; break;
    case EBUSY: reason = "Device or resource busy"; break;
    case EEXIST: reason = "File exists"; break;
    case EINVAL: reason = "Invalid argument"; break;
    case ENOSPC: reason = "No space left on device"; break;
    case EROFS: reason = "Read-only file system"; break;
    case ENOTDIR: reason = "Not a directory"; break;
    case EISDIR: reason = "Is a directory"; break;
    case ENAMETOOLONG: reason = "File name too long"; break;
    case EXDEV: reason = "Invalid cross-device link"; break;
    case ENOMEM: reason = "Out of memory"; break;
    case EMFILE: case ENFILE: reason = "Too many open files"; break;
    case ELOOP: reason = "Too many symbolic links"; break;
    default: reason = "Unknown error"; break;
    }
    return msg_id(reason) + " (" + std::to_string(cause) + ")";
}

bool recovery_error(std::string &error, const char *operation, int cause = errno) {
    if (!cause) cause = EIO;
    error = msg_id("Recovery ") + msg_id(operation) + msg_id(" failed: ") + system_diagnostic(cause);
    errno = cause;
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

// R8 prefixes the ordinary R7 editor payload with an independent submission.
// Store the exact predecessor too: Save As need not target the open file.
struct SaveIntent {
    unsigned long boot, name, before, contents, endings, archived, previous, encoding, preferred, converted;
    file_version_t parent, expected, staged, folder, lease;
    struct stat original, written;
    char suffix[6];
};

// R9 pins the approved parent for a split or a missing name. R8 never authorizes
// replacing a shared inode, even if a malformed record claims otherwise.
constexpr size_t intent_limit = sizeof(struct stat) + sizeof(SaveIntent) + 4096 + 3 * SzpontUI::max_text_bytes;
bool valid_name(const std::string &name);

bool encode_intent(std::string &payload, const Publication &p, const file_version_t &directory,
                   const file_version_t &lease) {
    auto prefix = folder(p.target.path) + "/.szpontedit-";
    SaveIntent h{};
    if (!valid_name(p.target.path) || p.temporary.size() != prefix.size() + sizeof(h.suffix) ||
        p.temporary.compare(0, prefix.size(), prefix) || !p.boot) return false;
    h.boot = p.boot;
    h.name = p.target.path.size();
    h.before = p.target.before.size();
    h.contents = p.contents.size();
    h.endings = p.submitted.endings.size();
    h.archived = p.archived;
    h.previous = unsigned(p.previous);
    h.encoding = unsigned(p.submitted.encoding);
    h.preferred = p.submitted.preferred;
    h.converted = p.submitted.converted;
    h.parent = p.target.parent;
    h.expected = p.target.version;
    h.staged = p.staged;
    h.folder = directory;
    h.lease = lease;
    h.original = p.target.expected;
    h.written = p.written;
    std::memcpy(h.suffix, p.temporary.data() + prefix.size(), sizeof(h.suffix));
    std::string bytes;
    if (p.guarded_parent) bytes.append(reinterpret_cast<const char *>(&*p.guarded_parent), sizeof(struct stat));
    bytes.append(reinterpret_cast<const char *>(&h), sizeof(h));
    bytes += p.target.path;
    bytes += p.target.before;
    bytes += p.contents;
    bytes += p.submitted.endings;
    bytes += payload;
    payload.swap(bytes);
    return true;
}

bool decode_intent(std::string &payload, Document &doc, const file_version_t &directory,
                   const file_version_t &lease, bool guarded) {
    auto p = std::make_shared<Publication>();
    if (guarded) {
        if (payload.size() < sizeof(struct stat)) return false;
        auto &parent = p->guarded_parent.emplace();
        std::memcpy(&parent, payload.data(), sizeof(parent));
        if (!S_ISDIR(parent.st_mode)) return false;
        payload.erase(0, sizeof(parent));
    }
    SaveIntent h{};
    if (payload.size() < sizeof(h)) return false;
    std::memcpy(&h, payload.data(), sizeof(h));
    if (!h.boot || h.name > 4096 || h.before > SzpontUI::max_text_bytes || h.contents > SzpontUI::max_text_bytes ||
        h.endings > h.contents || sizeof(h) + h.name + h.before + h.contents + h.endings > payload.size() ||
        h.archived > 1 || h.converted > 1 ||
        h.previous > 7 || h.encoding > 7 || (h.preferred != 'L' && h.preferred != 'C' && h.preferred != 'W') ||
        !h.parent.filesystem || h.staged.filesystem != h.parent.filesystem || !S_ISREG(h.written.st_mode) ||
        h.written.st_size != off_t(h.contents) || replacement_conflict(h.written) != Conflict::None ||
        !same_generation(directory, h.folder) || !same_version(lease, h.lease)) return false;
    for (char c : h.suffix)
        if (!(c >= 'a' && c <= 'z') && !(c >= 'A' && c <= 'Z') && !(c >= '0' && c <= '9')) return false;
    auto &target = p->target;
    target.path = payload.substr(sizeof(h), h.name);
    if (!valid_name(target.path)) return false;
    target.parent = h.parent;
    target.version = h.expected;
    target.expected = h.original;
    target.state = h.expected.filesystem ? FileResult::Ok : FileResult::Missing;
    if (target.state == FileResult::Ok) {
        if (h.expected.filesystem != h.parent.filesystem || same_generation(h.expected, h.staged) ||
            !S_ISREG(h.original.st_mode) || h.original.st_size != off_t(h.before) ||
            replacement_conflict(h.original, guarded) != Conflict::None ||
            !same_ownership(h.original, h.written) || h.original.st_mode != h.written.st_mode ||
            same_file(h.original, h.written)) return false;
    } else if (h.before || !h.archived) return false;
    target.before = payload.substr(sizeof(h) + h.name, h.before);
    p->contents = payload.substr(sizeof(h) + h.name + h.before, h.contents);
    p->temporary = folder(target.path) + "/.szpontedit-" + std::string(h.suffix, sizeof(h.suffix));
    p->written = h.written;
    p->staged = h.staged;
    p->boot = h.boot;
    p->archived = h.archived;
    p->previous = Encoding(h.previous);
    if (!p->submitted.decode(p->contents, Encoding(h.encoding)) || p->submitted.encoding != Encoding(h.encoding)) return false;
    // A bare CR followed by LF is escaped on disk. Preserve the user's
    // logical tags even where decoding alone would infer CR + CRLF.
    p->submitted.endings = payload.substr(sizeof(h) + h.name + h.before + h.contents, h.endings);
    p->submitted.preferred = char(h.preferred);
    p->submitted.converted = h.converted;
    std::string bytes, error;
    if (!p->submitted.serialize(bytes, error) || bytes != p->contents) return false;
    doc.unresolved = std::move(p);
    payload.erase(0, sizeof(h) + h.name + h.before + h.contents + h.endings);
    return true;
}

bool decode_draft(std::string_view payload, Buffer &buffer, char version) {
    auto split = payload.find(':', 2);
    if (split == payload.npos || split > SzpontUI::max_text_bytes + 2 ||
        payload.size() - split - 1 > SzpontUI::max_text_bytes ||
        payload[1] < '0' || payload[1] > (version == '3' ? '3' : version >= '6' ? '0' + 15 : '7')) return false;
    buffer.restore_metadata(payload.substr(0, split));
    buffer.text = payload.substr(split + 1);
    return std::string_view("LWC").find(buffer.preferred) != std::string_view::npos &&
           buffer.endings.find_first_not_of("LWC") == std::string::npos && buffer.text.find('\r') == std::string::npos &&
           buffer.endings.size() == size_t(std::count(buffer.text.begin(), buffer.text.end(), '\n'));
}

bool read_record(int fd, Recovery &item, unsigned long &sequence, const RecordOwner &owner,
                 unsigned long &expected, bool staging, const file_version_t &directory, const file_version_t &lease) {
    RecoveryHeader h{};
    if (!private_file(fd) || !read_exact(fd, reinterpret_cast<char *>(&h), sizeof(h)) ||
        std::memcmp(h.magic, recovery_magic, 7) || h.magic[7] < (staging ? '7' : '1') ||
        (h.magic[7] > '9' && h.magic[7] != 'A') || !h.sequence ||
        h.path_size > 4096 || h.saved_size > SzpontUI::max_text_bytes ||
        h.text_size > (h.magic[7] >= '3' ? 2 * SzpontUI::max_text_bytes + 3 + (h.magic[7] >= '6') : SzpontUI::max_text_bytes)
                      + (h.magic[7] >= '8' ? intent_limit : 0) + (h.magic[7] == 'A' ? review_limit : 0) ||
        h.sync_pending > (h.magic[7] >= '5' ? 2UL : 1UL)) return false;
    auto &doc = item.document;
    // Legacy snapshots have no trustworthy parent. Restore their text but
    // require an explicit new destination rather than adopting today's path.
    if (h.magic[7] != '1' && (!read_exact(fd, reinterpret_cast<char *>(&doc.parent), sizeof(doc.parent)) ||
                              !read_exact(fd, reinterpret_cast<char *>(&expected), sizeof(expected)))) return false;
    doc.path.resize(h.path_size);
    doc.saved.resize(h.saved_size);
    std::string payload(h.text_size, '\0');
    char extra;
    if (!read_exact(fd, doc.path.data(), doc.path.size()) ||
        !read_exact(fd, doc.saved.data(), doc.saved.size()) ||
        !read_exact(fd, payload.data(), payload.size()) || read(fd, &extra, 1) != 0 ||
        doc.path.find('\0') != std::string::npos || (!doc.path.empty() && doc.path.front() != '/') ||
        (h.magic[7] < '4' && Utf16::has_bom(doc.saved))) return false;
    if (h.magic[7] != '1' && checksum(h, doc, payload, owner) != expected) return false;
    char version = h.magic[7];
    if (version == 'A' && !decode_review(payload, item, version)) return false;
    if (version >= '8' && !decode_intent(payload, doc, directory, lease, version == '9')) return false;
    if (!SzpontUI::Utf8::valid(payload)) return false;
    Encoding original = Encoding::Utf8;
    if (h.magic[7] >= '6') {
        if (payload.empty() || payload.front() < '0' || payload.front() > '7') return false;
        original = Encoding(payload.front() - '0');
        payload.erase(0, 1);
    }
    if (!doc.baseline.decode(doc.saved, original)) return false;
    auto &buffer = item.buffer;
    if (h.magic[7] >= '3') {
        if (!decode_draft(payload, buffer, h.magic[7])) return false;
    } else {
        if (!buffer.decode(payload)) return false;
        if (buffer.endings.empty()) buffer.preferred = doc.baseline.preferred;
    }
    doc.version = h.version;
    doc.identity.st_dev = h.device;
    doc.identity.st_ino = h.inode;
    doc.identity.st_mode = h.mode;
    doc.identity.st_uid = h.uid;
    doc.identity.st_gid = h.gid;
    doc.identity.st_nlink = h.links;
    doc.identity.st_size = h.saved_size;
    doc.sync_pending = h.sync_pending != 0;
    doc.publication_barrier = h.sync_pending == 2;
    doc.recovered = true;
    sequence = h.sequence;
    return true;
}

} // namespace

bool RecoveryStore::prepare(std::string &error) {
    if (!directory_) {
        const char *home = std::getenv("HOME");
        if (!home || home[0] != '/') return recovery_error(error, "home lookup", EACCES);
        auto path = std::string(home) + "/.szpontedit-recovery";
        if (mkdir(path.c_str(), 0700) != 0 && errno != EEXIST)
            return recovery_error(error, "folder creation");
        auto dir = std::make_shared<Directory>(path);
        if (!dir->valid()) return recovery_error(error, "folder open", EACCES);
        directory_ = std::move(dir);
    }
    file_version_t folder{}, locked{};
    if (szpont_lversion(directory_->path.c_str(), &folder) ||
        (fd_ >= 0 && szpont_lversion(file_.c_str(), &locked))) {
        if (errno == ENOENT) state_ = RecoveryState::Conflict;
        return recovery_error(error, "session lookup");
    }
    if (!same_generation(folder, directory_->id) || (fd_ >= 0 &&
        (!same_version(locked, lease_) || !private_file(fd_)))) {
        state_ = RecoveryState::Conflict;
        error = "Recovery folder or session changed. Use Save as to keep your edits.";
        return false;
    }
    if (!directory_->private_folder())
        return recovery_error(error, "folder permissions", EACCES);
    return true;
}

RecoveryStore::~RecoveryStore() {
    // Closing a session only drops its lease. Never infer discard from exit.
    if (fd_ >= 0) close(fd_);
}

// Older CLI records can contain redundant separators or './'. Keep '..'
// intact: resolving it lexically can cross a symlink.
static void normalize_path(std::string &path) {
    for (size_t i = 0; i < path.size();) {
        if (path.compare(i, 2, "//") == 0) path.erase(i, 1);
        else if (path.compare(i, 3, "/./") == 0) path.erase(i, 2);
        else ++i;
    }
}

namespace {

constexpr size_t recent_limit = 16;
constexpr char legacy_recent_magic[] = "SZEDMRU1";
constexpr char prior_recent_magic[] = "SZEDMRU2";
constexpr char recent_magic[] = "SZEDMRU3";
struct HistoryPolicy {
    unsigned long enabled{1}, boot{}, changed_at{};
};

unsigned long fingerprint(std::string_view bytes) {
    unsigned long hash = 14695981039346656037UL;
    for (unsigned char c : bytes) hash = (hash ^ c) * 1099511628211UL;
    return hash;
}

// LP64 disk layout. Length-prefixed names also handle embedded newlines.
struct RecentRecord {
    file_version_t version, parent;
    unsigned long hash, line, column, length;
};

bool valid_name(const std::string &name) {
    return !name.empty() && name.front() == '/' && name.size() <= 4096 &&
           name.find('\0') == name.npos && SzpontUI::Utf8::valid(name);
}

bool read_manifest(int fd, file_version_t &expected, size_t minimum, size_t limit, std::string &bytes) {
    struct stat st{};
    if (!private_file(fd) || fversion(fd, &expected) || fstat(fd, &st) ||
        st.st_size < off_t(minimum) || st.st_size > off_t(minimum + limit))
        return false;
    bytes.resize(st.st_size);
    file_version_t after{};
    return read_exact(fd, bytes.data(), bytes.size()) && !fversion(fd, &after) && same_version(expected, after);
}

bool verify_manifest(std::string &bytes, std::string_view magic) {
    unsigned long sum;
    std::memcpy(&sum, bytes.data() + bytes.size() - sizeof(sum), sizeof(sum));
    bytes.resize(bytes.size() - sizeof(sum));
    return fingerprint(bytes) == sum && !std::memcmp(bytes.data(), magic.data(), magic.size());
}

bool read_checked(int fd, file_version_t &expected, std::string_view magic, size_t limit, std::string &bytes) {
    return read_manifest(fd, expected, magic.size() + sizeof(unsigned long), limit, bytes) &&
           verify_manifest(bytes, magic);
}

// One manifest and lease for both lists: disabling history cannot leave a
// second, independently published list behind. Never recycle IDs on clear.
struct ClosedHeader {
    unsigned long serial{}, clear_boot{}, cleared_at{}, count{};
};

struct ClosedRecord {
    SessionBase base;
    size_t id, length, line, column, flags, anchor, cursor, top, first_column;
    size_t text_hash, marks, offsets[Bookmarks::limit];
};

static size_t interpretation_id(Encoding kind);
static Encoding interpretation_from_id(size_t id);

bool read_closed(std::string_view &rest, ClosedHeader &header, std::vector<ClosedTab> &tabs) {
    if (rest.size() < sizeof(header)) return false;
    std::memcpy(&header, rest.data(), sizeof(header));
    rest.remove_prefix(sizeof(header));
    if (header.count > recent_limit) return false;
    while (tabs.size() < header.count) {
        ClosedRecord r;
        if (rest.size() < sizeof(r)) return false;
        std::memcpy(&r, rest.data(), sizeof(r));
        rest.remove_prefix(sizeof(r));
        if (!r.id || r.id > header.serial || (!tabs.empty() && r.id >= tabs.back().id) ||
            r.length > rest.size() || r.length > 4096 || r.flags >= 80 || r.marks > Bookmarks::limit ||
            r.line == SIZE_MAX || r.column == SIZE_MAX || !r.base.version.filesystem || !r.base.parent.filesystem ||
            r.anchor > SzpontUI::max_text_bytes || r.cursor > SzpontUI::max_text_bytes ||
            r.top > SzpontUI::max_text_bytes || r.first_column > SzpontUI::max_text_bytes) return false;
        auto &tab = tabs.emplace_back();
        tab.id = r.id;
        auto &v = tab.view;
        v = {std::string(rest.substr(0, r.length)), r.line, r.column, true, bool(r.flags & 1), bool(r.flags & 2), r.base};
        rest.remove_prefix(r.length);
        if (!valid_name(v.path)) return false;
        v.interpretation = interpretation_from_id(r.flags >> 4);
        if (r.flags & 4) v.selection = SzpontUI::TextArea::ViewState{
            r.anchor, r.cursor, r.top, r.first_column, bool(r.flags & 8)};
        v.text_hash = r.text_hash;
        for (size_t i = 0; i < r.marks; ++i) {
            if (r.offsets[i] > SzpontUI::max_text_bytes) return false;
            v.bookmarks.push_back({r.offsets[i], 0, {}});
        }
    }
    return true;
}

void append_closed(std::string &bytes, ClosedHeader header, const std::vector<ClosedTab> &tabs) {
    header.count = tabs.size();
    bytes.append(reinterpret_cast<const char *>(&header), sizeof(header));
    for (const auto &tab : tabs) {
        const auto &v = tab.view;
        ClosedRecord r{};
        r.base = v.base;
        r.id = tab.id;
        r.length = v.path.size();
        r.line = v.line;
        r.column = v.column;
        r.flags = v.wrap + 2UL * v.numbers + 16UL * interpretation_id(v.interpretation);
        if (v.selection) {
            const auto &s = *v.selection;
            r.flags |= 4UL | (s.upstream ? 8UL : 0UL);
            r.anchor = s.anchor;
            r.cursor = s.cursor;
            r.top = s.top;
            r.first_column = s.first_column;
        }
        // Exact-image bookmarks need offsets only, never text contexts.
        r.text_hash = v.text_hash;
        r.marks = std::min(v.bookmarks.size(), Bookmarks::limit);
        for (size_t i = 0; i < r.marks; ++i) r.offsets[i] = v.bookmarks[i].offset;
        bytes.append(reinterpret_cast<const char *>(&r), sizeof(r));
        bytes += v.path;
    }
}

bool read_recent(int fd, std::vector<RecentEntry> &items, file_version_t &expected, HistoryPolicy &policy,
                 ClosedHeader &header, std::vector<ClosedTab> &tabs) {
    std::string bytes;
    if (!read_manifest(fd, expected, sizeof(recent_magic) + sizeof(unsigned long),
                       sizeof(policy) + sizeof(header) + recent_limit * (sizeof(RecentRecord) + sizeof(ClosedRecord) + 8192), bytes)) return false;
    // V1 included the terminating NUL. Upgrade on the next publication.
    bool legacy = !std::memcmp(bytes.data(), legacy_recent_magic, sizeof(legacy_recent_magic));
    bool prior = !std::memcmp(bytes.data(), prior_recent_magic, sizeof(prior_recent_magic));
    if (!verify_manifest(bytes, {legacy ? legacy_recent_magic : prior ? prior_recent_magic : recent_magic, sizeof(recent_magic)})) return false;
    std::string_view rest(bytes);
    rest.remove_prefix(sizeof(recent_magic));
    if (!legacy) {
        if (rest.size() < sizeof(policy)) return false;
        std::memcpy(&policy, rest.data(), sizeof(policy));
        rest.remove_prefix(sizeof(policy));
        if (!prior && !read_closed(rest, header, tabs)) return false;
        if (policy.enabled > 1 || (!policy.enabled && (!rest.empty() || !tabs.empty()))) return false;
    }
    while (!rest.empty()) {
        RecentRecord r;
        if (items.size() >= recent_limit || rest.size() < sizeof(r)) return false;
        std::memcpy(&r, rest.data(), sizeof(r));
        rest.remove_prefix(sizeof(r));
        if (r.length > rest.size() || r.length > 4096 || r.line == SIZE_MAX ||
            r.column == SIZE_MAX || !r.version.filesystem || !r.parent.filesystem) return false;
        std::string name(rest.substr(0, r.length));
        if (!valid_name(name)) return false;
        items.push_back({std::move(name), r.version, r.parent, r.hash, r.line, r.column});
        rest.remove_prefix(r.length);
    }
    return true;
}

constexpr std::string_view intent_magic = "SZEDTXN1";
struct ProfileIntent {
    file_version_t folder, owner, previous, staged;
    unsigned long boot, name_hash, size, hash;
    char suffix[6];
};

// One exclusive intent per lease. Never infer a predecessor from a loose
// temporary file, its timestamp, or the current contents of the destination.
bool record_intent(const Directory &dir, const std::string &name, ProfileWrite &p) {
    const auto path = dir.path + "/" + name;
    const auto lock = path + ".lock";
    const auto journal = path + ".pending";
    ProfileIntent h{};
    h.folder = p.folder;
    h.owner = p.owner;
    h.previous = p.previous;
    h.staged = p.staged;
    h.boot = boot_token();
    if (!h.boot) return false;
    h.name_hash = fingerprint(name);
    h.size = p.bytes.size();
    h.hash = fingerprint(p.bytes);
    std::memcpy(h.suffix, p.temporary.data() + p.temporary.size() - sizeof(h.suffix), sizeof(h.suffix));
    std::string bytes(intent_magic);
    bytes.append(reinterpret_cast<const char *>(&h), sizeof(h));
    auto sum = fingerprint(bytes);
    bytes.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
    std::string tmp;
    int fd = dir.temporary(tmp, ".intent-");
    if (fd < 0) return false;
    file_version_t id{};
    bool ok = private_file(fd);
    for (size_t offset = 0; ok && offset < bytes.size();) {
        auto n = write(fd, bytes.data() + offset, bytes.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) ok = false;
        else offset += n;
    }
    if (fversion(fd, &id)) ok = false;
    if (close(fd)) ok = false;
    if (ok) ok = dir.publish(tmp, journal.c_str(), id, nullptr, &lock, &p.owner);
    if (!ok) {
        int cause = errno;
        file_version_t found{};
        if (!id.filesystem || szpont_lversion(journal.c_str(), &found) || !same_version(found, id)) {
            if (id.filesystem) dir.publish(tmp, nullptr, id, nullptr, &lock, &p.owner);
            errno = cause ? cause : EIO;
            return false;
        }
    }
    p.journal = id;
    return true;
}

bool forget_intent(const Directory &dir, const std::string &name, ProfileWrite &p) {
    if (!p.journal.filesystem) return true;
    const auto path = dir.path + "/" + name;
    const auto lock = path + ".lock";
    if (!dir.publish(path + ".pending", nullptr, p.journal, nullptr, &lock, &p.owner)) {
        // Another holder may have finished this same operation already.
        file_version_t found{};
        if (!szpont_lversion((path + ".pending").c_str(), &found) || errno != ENOENT ||
            !dir.valid() || !attached(lock, p.owner)) return false;
    }
    p.journal = {};
    return !fsync(dir.fd);
}

// Inspect both names in one stable directory snapshot, even after a successful
// rename. A matching checksum alone does not identify our publication.
bool inspect_profile(const Directory &dir, const std::string &path, const file_version_t &lease, ProfileWrite &p) {
    p.state = RecoveryState::InspectPending;
    file_version_t start{}, end{}, target{}, source{}, locked{};
    auto lookup = [](const std::string &name, file_version_t &v) {
        if (!szpont_lversion(name.c_str(), &v)) return true;
        if (errno != ENOENT) return false;
        v = {};
        return true;
    };
    if (fversion(dir.fd, &start) || !lookup(path, target) || !lookup(p.temporary, source)) return false;
    bool published = !source.filesystem && same_version(target, p.staged);
    bool staged = same_version(source, p.staged);
    bool exact = false;
    if (published || staged) {
        int fd = open((published ? path : p.temporary).c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return false;
        std::string bytes;
        file_version_t observed{};
        bool ok = read_manifest(fd, observed, p.bytes.size(), 0, bytes);
        close(fd);
        if (!ok) return false;
        exact = same_version(observed, p.staged) && bytes == p.bytes;
    }
    if (!dir.valid() || !dir.private_folder() || szpont_lversion((path + ".lock").c_str(), &locked) ||
        !same_version(locked, lease) || fversion(dir.fd, &end) || !same_version(start, end)) return false;
    if (published && exact) {
        p.published = target;
        p.state = RecoveryState::SyncPending;
    } else if (staged && exact && !p.published.filesystem && same_version(target, p.previous)) {
        p.state = RecoveryState::Unpublished;
    } else if (!same_version(target, p.previous) || source.filesystem || p.published.filesystem) {
        p.state = RecoveryState::Conflict;
        errno = EAGAIN;
        return false;
    } else return false;
    return true;
}

bool resume_profile(const Directory &dir, const std::string &name, const file_version_t &lease, ProfileWrite &p,
                    const std::vector<Relocation> *moves = nullptr) {
    const auto path = dir.path + "/" + name;
    const auto lock = path + ".lock";
    if (!same_generation(p.folder, dir.id) || !same_version(p.owner, lease) ||
        (p.state == RecoveryState::Conflict && !p.staged.filesystem)) {
        p.state = RecoveryState::Conflict;
        errno = EAGAIN;
        return false;
    }
    if (!p.staged.filesystem) {
        p.state = RecoveryState::Unpublished;
        int fd = dir.temporary(p.temporary, ("." + name + "-").c_str());
        if (fd < 0) return false;
        bool ok = private_file(fd);
        for (size_t pos = 0; ok && pos < p.bytes.size();) {
            auto n = write(fd, p.bytes.data() + pos, p.bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else pos += n;
        }
        int cause = ok ? 0 : errno;
        if (fversion(fd, &p.staged)) {
            if (ok) cause = errno;
            ok = false;
        }
        p.sync_file = true;
        if (close(fd)) {
            if (!cause) cause = errno;
            ok = false;
        }
        if (!ok || !p.staged.filesystem) {
            if (p.staged.filesystem) dir.publish(p.temporary, nullptr, p.staged);
            p.staged = {};
            p.sync_file = false;
            errno = cause ? cause : EIO;
            return false;
        }
    }
    if (!inspect_profile(dir, path, lease, p)) return false;
    if (!p.published.filesystem) {
        // A relocation approval cannot be replayed after a crash without its
        // live directory tokens. Only the atomic manifest rename commits it.
        if (!moves && !p.journal.filesystem && !record_intent(dir, name, p)) return false;
        if (p.sync_file) {
            int fd = open(p.temporary.c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return false;
            file_version_t observed{};
            bool ok = private_file(fd) && !fversion(fd, &observed) && same_version(observed, p.staged) && !fsync(fd);
            int cause = errno;
            if (close(fd) && ok) return false;
            if (!ok) { errno = cause; return false; }
            p.sync_file = false;
        }
        if (p.journal.filesystem) {
            int fd = openat(dir.fd, (name + ".pending").c_str(), O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
            if (fd < 0) return false;
            file_version_t observed{};
            bool ok = private_file(fd) && !fversion(fd, &observed) && same_version(observed, p.journal) && !fsync(fd);
            int sync_error = errno;
            if (close(fd) && ok) return false;
            if (!ok) { errno = sync_error; return false; }
        }
        if (fsync(dir.fd)) return false;
        p.attempted = true;
        bool renamed = dir.publish(p.temporary, path.c_str(), p.staged,
                                   p.previous.filesystem ? &p.previous : nullptr, &lock, &lease, nullptr, moves);
        if (moves && renamed) p.published = p.staged;
        int cause = renamed ? 0 : errno;
        if (!inspect_profile(dir, path, lease, p) || !p.published.filesystem) {
            if (cause) errno = cause;
            return false;
        }
    }
    if (fsync(dir.fd) || !forget_intent(dir, name, p)) return false;
    p.state = RecoveryState::Ready;
    return true;
}

bool publish_profile(const Directory &dir, const std::string &name, std::string &bytes,
                     const file_version_t &expected, const file_version_t &lease, ProfileWrite &p,
                     const std::vector<Relocation> *moves = nullptr) {
    p = {};
    p.folder = dir.id;
    p.owner = lease;
    p.previous = expected;
    p.bytes = std::move(bytes);
    auto sum = fingerprint(p.bytes);
    p.bytes.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
    return resume_profile(dir, name, lease, p, moves);
}

bool recover_profile(const Directory &dir, const std::string &name, const file_version_t &lease,
                     ProfileWrite &pending) {
    if (pending.folder.filesystem) return resume_profile(dir, name, lease, pending);
    pending.state = RecoveryState::InspectPending;
    int fd = openat(dir.fd, (name + ".pending").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT) return false;
        pending.state = RecoveryState::Ready;
        return true;
    }
    std::string bytes;
    ProfileIntent h{};
    file_version_t journal{};
    bool ok = read_checked(fd, journal, intent_magic, sizeof(h), bytes);
    close(fd);
    auto conflict = [&]() {
        pending.state = RecoveryState::Conflict;
        errno = EAGAIN;
        return false;
    };
    if (!ok || bytes.size() != intent_magic.size() + sizeof(h)) return conflict();
    std::memcpy(&h, bytes.data() + intent_magic.size(), sizeof(h));
    std::string suffix(h.suffix, sizeof(h.suffix));
    const bool persistent = (name == "save-batch" || name == "move") && (dir.id.filesystem & (1UL << 63));
    if (!h.boot || (h.boot != boot_token() && !persistent) || !same_generation(h.folder, dir.id) ||
        !same_version(h.owner, lease) || !h.staged.filesystem || h.name_hash != fingerprint(name) ||
        suffix.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != suffix.npos ||
        h.size < 8 + sizeof(unsigned long) ||
        h.size > (name == "save-batch" ? SaveBatch::manifest_limit : 12 * 1024 * 1024) + 16) return conflict();
    const auto leaf = "." + name + "-" + suffix;
    fd = openat(dir.fd, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT)
        fd = openat(dir.fd, name.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? conflict() : false;
    file_version_t observed{};
    ok = read_manifest(fd, observed, h.size, 0, bytes);
    close(fd);
    if (!ok || !same_version(observed, h.staged) || fingerprint(bytes) != h.hash) return conflict();
    const std::string_view magic = name == "preferences" ? "SZEDPRF1" : name == "recent" ?
                                   (!bytes.compare(0, 8, legacy_recent_magic) ? legacy_recent_magic :
                                    !bytes.compare(0, 8, prior_recent_magic) ? prior_recent_magic : recent_magic) :
                                   name == "workspaces" ? "SZEDWKS1" : name == "versions" ? "SZEDVER1" : name == "save-batch" ?
                                   (bytes.compare(0, 8, "SZEDBAT2") ? "SZEDBAT1" : "SZEDBAT2") : "SZEDTAB3";
    unsigned long sum;
    std::memcpy(&sum, bytes.data() + bytes.size() - sizeof(sum), sizeof(sum));
    if (bytes.compare(0, magic.size(), magic) ||
        fingerprint(std::string_view(bytes).substr(0, bytes.size() - sizeof(sum))) != sum) return conflict();
    pending.folder = h.folder;
    pending.owner = h.owner;
    pending.previous = h.previous;
    pending.staged = h.staged;
    pending.journal = journal;
    pending.temporary = dir.path + "/" + leaf;
    pending.bytes = std::move(bytes);
    pending.sync_file = true;
    pending.attempted = true;
    return resume_profile(dir, name, lease, pending);
}

bool private_path(std::string &path) {
    const char *home = std::getenv("HOME");
    if (!home || *home != '/') return false;
    path = std::string(home) + "/.szpontedit";
    if (!mkdir(path.c_str(), 0700)) {
        if (!SzpontUI::sync_parent_directory(path)) return false;
    } else if (errno != EEXIST) return false;
    return true;
}

template<class Transaction>
bool with_profile_lock(const std::string &name, Transaction transaction, bool recover = true) {
    std::string path;
    if (!private_path(path)) return false;
    Directory dir(path);
    if (!dir.valid()) return false;
    if (!dir.private_folder()) { errno = EACCES; return false; }
    // Lock a stable sibling, not the inode replaced on each publication.
    auto sibling = name + ".lock";
    int lock = openat(dir.fd, sibling.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (lock < 0) return false;
    file_version_t lease{};
    ProfileWrite interrupted;
    bool ok = private_file(lock) && !flock(lock, LOCK_EX) && !fversion(lock, &lease) &&
              dir.valid() && dir.private_folder() && attached(path + "/" + sibling, lease) &&
              (!recover || recover_profile(dir, name, lease, interrupted)) &&
              transaction(dir, lease);
    int cause = errno;
    close(lock);
    errno = cause;
    return ok;
}

bool preferences_operation(FileJob &job) {
    return with_profile_lock("preferences", [&](const Directory &dir, const file_version_t &lease) {
        constexpr std::string_view magic = "SZEDPRF1";
        file_version_t expected{};
        auto &p = job.profile;
        if (p.folder.filesystem) return resume_profile(dir, "preferences", lease, p);
        EditorPreferences disk;
        int fd = openat(dir.fd, "preferences", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            std::string bytes;
            errno = 0;
            bool valid = read_checked(fd, expected, magic, 5, bytes);
            int cause = errno;
            close(fd);
            if (!valid && cause) { errno = cause; return false; }
            std::string_view fields(bytes);
            if (valid) fields.remove_prefix(magic.size());
            if (valid && (fields.size() == 4 || (fields.size() == 5 && fields[4] >= '0' &&
                unsigned(fields[4] - '0') < std::size(EditorPreferences::delays))) &&
                (fields[0] == '0' || fields[0] == '1') &&
                (fields[1] == '0' || fields[1] == '1') && fields[2] >= '0' && fields[2] <= '5' &&
                (fields[3] == Buffer::lf || fields[3] == Buffer::crlf || fields[3] == Buffer::cr)) {
                disk = {fields[0] == '1', fields[1] == '1', Encoding(fields[2] - '0'), fields[3]};
                if (fields.size() == 5) disk.autosave = fields[4] - '0';
            } else if (job.op != Operation::ResetPreferences || !expected.filesystem) {
                job.error = "Cannot read defaults. Use Reset to repair.";
                return false;
            }
        } else if (errno != ENOENT) return false;
        if (job.op == Operation::LoadPreferences) {
            job.preferences = disk;
            return true;
        }

        // Merge against the values displayed when the action was requested.
        // Reset explicitly targets every field, including unchanged ones.
        const auto &before = job.previous_preferences;
        auto merged = disk;
        auto merge = [&](auto field) {
            auto value = job.preferences.*field;
            if (job.op != Operation::ResetPreferences && value == before.*field) return true;
            if (disk.*field != before.*field && disk.*field != value) return false;
            merged.*field = value;
            return true;
        };
        if (!merge(&EditorPreferences::wrap) || !merge(&EditorPreferences::numbers) ||
            !merge(&EditorPreferences::encoding) || !merge(&EditorPreferences::ending) ||
            !merge(&EditorPreferences::autosave)) {
            p.state = RecoveryState::Conflict;
            job.error = "Defaults changed elsewhere. Local changes kept.";
            return false;
        }
        std::string bytes(magic);
        bytes += char('0' + merged.wrap);
        bytes += char('0' + merged.numbers);
        bytes += char('0' + int(merged.encoding));
        bytes += merged.ending;
        bytes += char('0' + merged.autosave);
        job.merged_preferences = merged;
        return publish_profile(dir, "preferences", bytes, expected, lease, p);
    }, !job.profile.folder.filesystem);
}

bool recent_operation(FileJob &job) {
    return with_profile_lock("recent", [&](const Directory &dir, const file_version_t &lease) {
        file_version_t expected{};
        auto &items = job.recent;
        auto &p = job.profile;
        // A resumed publication is bound to its exact predecessor by inspect_profile.
        bool resumed = p.folder.filesystem;
        const auto *moves = job.op == Operation::RepairClosed ? &job.relocations : nullptr;
        if (resumed && !resume_profile(dir, "recent", lease, p, moves)) return false;
        HistoryPolicy policy;
        ClosedHeader header;
        auto &closed = job.closed;
        closed.clear();
        items.clear();
        int fd = openat(dir.fd, "recent", O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd >= 0) {
            errno = 0;
            bool ok = read_recent(fd, items, expected, policy, header, closed);
            close(fd);
            if (!ok) { if (!errno) errno = EINVAL; return false; }
        } else if (errno != ENOENT) return false;
        job.recent_unchanged = same_version(job.recent_version, expected);
        job.recent_version = expected;
        job.history_enabled = policy.enabled;
        if (resumed || job.op == Operation::ListRecent || job.op == Operation::RefreshRecent) {
            job.requested_at = request_time();
            return true;
        }
        // Compare the original GUI request (including Open/Save As), not the
        // time its follow-up write happens to reach the profile queue.
        bool stale = policy.boot && policy.boot == boot_token() && job.requested_at <= policy.changed_at;
        // Successful interactive results become the next panel snapshot.
        auto snapshot = [&]() { job.requested_at = request_time(); return true; };
        auto &entry = job.recent_source ? *job.recent_source : job.entry;
        auto it = std::find_if(items.begin(), items.end(), [&](const auto &item) { return item.path == entry.path; });
        if (job.op == Operation::SetHistory) {
            if (job.requested_history == job.history_enabled) return snapshot();
            if (stale) {
                job.error = "History setting changed elsewhere. Reopen Recent documents.";
                p.state = RecoveryState::Conflict;
                return false;
            }
            policy = {job.requested_history, boot_token(), request_time()};
            if (!policy.boot || !policy.changed_at) { errno = EIO; return false; }
            items.clear();
            closed.clear();
        } else if (moves) {
            // Merge unrelated closes under the profile lock. A row ID alone
            // does not identify its image after another window repairs it.
            if (!policy.enabled || stale || moves->empty()) {
                job.error = "History changed. Reopen Closed tabs.";
                return false;
            }
            for (const auto &move : *moves) {
                auto row = std::find_if(closed.begin(), closed.end(), [&](const auto &tab) { return tab.id == move.slot; });
                if (row == closed.end() || row->view.path != move.original.path ||
                    !same_version(row->view.base.version, move.original.base.version) ||
                    !same_generation(row->view.base.parent, move.original.base.parent) ||
                    row->view.base.hash != move.original.base.hash || !move.current()) {
                    job.error = "Closed tab or file changed. Reopen Closed tabs and preview again.";
                    return false;
                }
                row->view = row->view.relocated(move.path, *move.preview, move.moved);
            }
        } else if (!policy.enabled || stale) {
            return snapshot();
        } else if (job.op == Operation::RememberClosed) {
            // A delayed close (including a retry from another instance) must
            // not repopulate a list cleared after the close was requested.
            if (header.clear_boot && header.clear_boot == boot_token() && job.requested_at <= header.cleared_at)
                return snapshot();
            if (header.serial == SIZE_MAX || !valid_name(job.reopen->view.path)) { errno = EINVAL; return false; }
            auto tab = *job.reopen;
            tab.id = ++header.serial;
            closed.insert(closed.begin(), std::move(tab));
            if (closed.size() > recent_limit) closed.pop_back();
        } else if (job.op == Operation::ConsumeClosed || (job.closed_mode && job.op == Operation::Forget)) {
            auto row = std::find_if(closed.begin(), closed.end(), [&](const auto &tab) { return tab.id == job.closed_id; });
            if (row == closed.end()) return snapshot();
            if (job.reopen && (row->view.path != job.reopen->view.path ||
                !same_version(row->view.base.version, job.reopen->view.base.version))) return snapshot();
            closed.erase(row);
        } else if (job.closed_mode && job.op == Operation::ClearRecent) {
            header.clear_boot = boot_token();
            header.cleared_at = request_time();
            if (!header.clear_boot || !header.cleared_at) { errno = EIO; return false; }
            closed.clear();
        } else if (job.op == Operation::RenameRecent) {
            if (job.recent_source) {
                // Rebase unrelated profile edits, never a new occupant or a
                // cursor update made since the panel snapshot.
                if (it == items.end() || !same_version(it->version, entry.version) ||
                    !same_generation(it->parent, entry.parent) || it->fingerprint != entry.fingerprint ||
                    it->line != entry.line || it->column != entry.column ||
                    !valid_name(job.base->path) || entry.compare_location(*job.base) != job.inspection.change ||
                    job.base->inspect().change != DiskChange::Unchanged ||
                    std::any_of(items.begin(), items.end(), [&](const auto &other) {
                        return other.path == job.base->path && other.path != entry.path && !other.matches(*job.base);
                    })) {
                    p.state = RecoveryState::Conflict;
                    job.error = "Document or recent entry changed. Check Recent documents again.";
                    return false;
                }
                if (job.inspection.change == DiskChange::Contents) {
                    it->line = it->column = 0;
                    it->fingerprint = fingerprint(job.base->saved);
                }
            } else {
                // An automatic move preserves the saved cursor even when
                // the live buffer now has additional lines.
                if (it == items.end() || !same_version(it->version, entry.version) ||
                    !same_generation(it->parent, entry.parent) || it->fingerprint != fingerprint(job.base->saved) ||
                    !(job.base->inspect() == job.inspection)) return true;
            }
            it->path = job.base->path;
            it->version = job.base->version;
            it->parent = job.base->parent;
            // The destination may itself have been a recent document.
            auto moved = std::move(*it);
            items.erase(it);
            items.erase(std::remove_if(items.begin(), items.end(), [&](const auto &item) {
                return item.path == moved.path;
            }), items.end());
            items.insert(items.begin(), std::move(moved));
        } else if (job.op == Operation::ClearRecent) {
            // Clear only the rows the user approved, including on rebase.
            if (!job.clear_selection) job.clear_selection = items;
            const auto &selected = *job.clear_selection;
            items.erase(std::remove_if(items.begin(), items.end(), [&](const auto &item) {
                return std::any_of(selected.begin(), selected.end(), [&](const auto &row) {
                    return row.path == item.path && same_version(row.version, item.version) &&
                           same_generation(row.parent, item.parent) && row.fingerprint == item.fingerprint &&
                           row.line == item.line && row.column == item.column;
                });
            }), items.end());
        } else if (job.op == Operation::Forget) {
            if (it == items.end()) return snapshot();
            if (!same_version(it->version, entry.version) || it->fingerprint != entry.fingerprint) {
                p.state = RecoveryState::Conflict;
                return false;
            }
            items.erase(it);
        } else if (job.op == Operation::UpdatePosition) {
            // Closing an older window must not undo a removal or replacement.
            if (it == items.end() || (it->line == entry.line && it->column == entry.column) ||
                !it->matches(*job.base)) return true;
            it->line = entry.line;
            it->column = entry.column;
        } else {
            // A normal save updates an existing entry. Only opening or choosing
            // a new destination can add a path after the user cleared history.
            if (job.op == Operation::UpdateVersion && it == items.end()) return true;
            if (!valid_name(entry.path)) return false;
            auto change = job.base->inspect().change;
            if (change != DiskChange::Unchanged) return change != DiskChange::Unavailable;
            entry.version = job.base->version;
            entry.parent = job.base->parent;
            entry.fingerprint = fingerprint(job.base->saved);
            if (it != items.end()) items.erase(it);
            items.insert(items.begin(), entry);
            if (items.size() > recent_limit) items.pop_back();
        }
        std::string bytes(recent_magic, sizeof(recent_magic));
        bytes.append(reinterpret_cast<const char *>(&policy), sizeof(policy));
        append_closed(bytes, header, closed);
        for (const auto &item : items) {
            RecentRecord r{item.version, item.parent, item.fingerprint, item.line, item.column, item.path.size()};
            bytes.append(reinterpret_cast<const char *>(&r), sizeof(r));
            bytes += item.path;
        }
        if (!publish_profile(dir, "recent", bytes, expected, lease, p, moves)) {
            if (moves && !p.published.filesystem) {
                int cause = errno;
                if (p.staged.filesystem) dir.publish(p.temporary, nullptr, p.staged);
                p = {};
                errno = cause;
            }
            return false;
        }
        job.history_enabled = policy.enabled;
        job.recent_version = p.published;
        return snapshot();
    }, !job.profile.folder.filesystem);
}

} // namespace

SessionStore::~SessionStore() {
    if (lock_ >= 0) close(lock_);
}

bool SessionStore::acquire() {
    if (lock_ >= 0) {
        file_version_t current{};
        if (directory_->valid() && directory_->private_folder() && private_file(lock_) &&
            !fversion(lock_, &current) && same_version(current, lease_) &&
            attached(directory_->path + "/" + name_ + ".lock", lease_)) return true;
        pending_.state = RecoveryState::Conflict;
        errno = EAGAIN;
        return false;
    }
    std::string path;
    if (!private_path(path)) return false;
    directory_ = std::make_shared<Directory>(path);
    if (!directory_->valid() || !directory_->private_folder()) return false;
    // Keep a stable slot for the entire window lifetime, including while
    // prompts are open. Process exit releases the lock even after a crash.
    for (unsigned slot = 0; slot < 64; ++slot) {
        name_ = "workspace-" + std::to_string(slot);
        auto sibling = name_ + ".lock";
        int fd = openat(directory_->fd, sibling.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        if (fd < 0) return false;
        if (!private_file(fd)) { close(fd); return false; }
        if (flock(fd, LOCK_EX | LOCK_NB)) {
            int cause = errno;
            close(fd);
            if (cause == EAGAIN || cause == EWOULDBLOCK) continue;
            return false;
        }
        if (fversion(fd, &lease_) || !attached(path + "/" + sibling, lease_)) { close(fd); return false; }
        lock_ = fd;
        return true;
    }
    return false;
}

namespace {
constexpr std::string_view legacy_magic = "SZEDTAB1", prior_magic = "SZEDTAB2", session_magic = "SZEDTAB3";
constexpr std::string_view tab_magic = "SZEDVIEW";
struct ViewRecord { size_t length, line, column, flags; };
struct SelectionRecord { size_t anchor, cursor, top, first_column; };
constexpr size_t tab_header = tab_magic.size() + sizeof(ViewRecord) + sizeof(SessionBase) + sizeof(SelectionRecord);
// Optional extensions follow the checked view. Older readers scan straight
// through to SZEDVIEW; damage to an extension cannot invalidate its owner.
constexpr std::string_view bookmark_magic = "SZEDMRK1";
struct BookmarkRecord {
    unsigned long owner, hash;
    size_t offset, left, length;
    char context[2 * Bookmark::radius];
};
constexpr size_t bookmark_size = bookmark_magic.size() + sizeof(BookmarkRecord) + sizeof(unsigned long);

// VFS generation numbers restart at one. Share a nonce on the volatile
// /tmp mount so a remount during this boot still requires confirmation.
unsigned long boot_token() {
    static const unsigned long token = [] {
        auto name = "/tmp/.szpontedit-boot-" + std::to_string(geteuid());
        int flags = O_RDWR | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC;
        int fd = open(name.c_str(), flags | O_CREAT | O_EXCL, 0600);
        bool created = fd >= 0;
        if (!created && errno == EEXIST) fd = open(name.c_str(), flags);
        if (fd < 0) return 0UL;
        unsigned long value{};
        bool ok = private_file(fd) && (created
            ? !getentropy(&value, sizeof(value)) && write(fd, &value, sizeof(value)) == sizeof(value)
            : read_exact(fd, reinterpret_cast<char *>(&value), sizeof(value)));
        close(fd);
        return ok ? value : 0UL;
    }();
    return token;
}
}

SessionBase SessionBase::capture(const Document &doc) {
    const auto &id = doc.identity;
    const auto &dir = doc.parent_info.identity;
    return {doc.version, doc.parent, id.st_dev, id.st_ino, id.st_mode, id.st_uid, id.st_gid,
            id.st_nlink, fingerprint(doc.saved), boot_token(), dir.st_ino, dir.st_mode, dir.st_uid,
            dir.st_gid, id.st_mtim, id.st_ctim, doc.parent_info.type, doc.parent_info.volume};
}

DiskChange SessionBase::compare(const Document &doc) const {
    if (!version.filesystem || !parent.filesystem || !boot || !boot_token() || !S_ISDIR(folder_mode))
        return DiskChange::Unavailable;
    const bool live = boot == boot_token();
    // A newly populated tmpfs can reuse every inode number after reboot.
    if (!live && (!type || type == 0x01021994)) return DiskChange::Unavailable;
    const auto &dir = doc.parent_info.identity;
    if (type != doc.parent_info.type || volume != doc.parent_info.volume ||
        (live && !same_generation(parent, doc.parent)) || folder_inode != dir.st_ino ||
        folder_mode != dir.st_mode || folder_uid != dir.st_uid || folder_gid != dir.st_gid)
        return DiskChange::Folder;
    const auto &id = doc.identity;
    if (inode != id.st_ino || (live && (!same_generation(version, doc.version) || device != id.st_dev)))
        return DiskChange::Replaced;
    if (hash != fingerprint(doc.saved)) return DiskChange::Contents;
    if (mode != id.st_mode || uid != id.st_uid || gid != id.st_gid || links != id.st_nlink)
        return DiskChange::Metadata;
    if (modified.tv_sec != id.st_mtim.tv_sec || modified.tv_nsec != id.st_mtim.tv_nsec ||
        changed.tv_sec != id.st_ctim.tv_sec || changed.tv_nsec != id.st_ctim.tv_nsec ||
        (live && !same_version(version, doc.version))) return DiskChange::Contents;
    return DiskChange::Unchanged;
}

// Require whole, unambiguous components. In particular, never collapse '..'
// across a symlink or turn /work-old into a descendant of /work.
static bool session_path(const std::string &path) {
    if (!valid_name(path)) return false;
    for (size_t start = 1; start < path.size();) {
        auto end = path.find('/', start);
        auto part = std::string_view(path).substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == path.npos) break;
        start = end + 1;
    }
    return true;
}

static bool original_absent(const std::string &path) {
    file_version_t old{};
    return szpont_lversion(path.c_str(), &old) && errno == ENOENT;
}

bool SessionBase::same_object(const SessionBase &other) const {
    return boot && boot == other.boot && version.filesystem && same_generation(version, other.version) &&
           device == other.device && inode == other.inode;
}

SessionTab SessionTab::relocated(const std::string &destination, const SessionBase &image, bool verified) const {
    auto view = *this;
    view.path = destination;
    view.base = image;
    if (!verified) {
        // A copy inherits the view and decoding, never a draft's write target.
        view.draft_origin.reset();
        if (image.hash != base.hash) view.selection.reset();
    } else if (path != destination && !draft_origin) {
        view.draft_origin = std::make_shared<DraftOrigin>(DraftOrigin{path, base});
    }
    return view;
}

bool Relocation::current(Inspection *concurrent) const {
    if (!preview || !attached(root, root_id) || !attached(folder(path), preview->parent)) return false;
    // Reject a symlink in the relative suffix, including one substituted
    // between preview and publication that leads back to the same leaf.
    for (size_t i = path.find('/', root.size() + (root != "/")); i != path.npos; i = path.find('/', i + 1)) {
        struct stat st{};
        if (lstat(path.substr(0, i).c_str(), &st) || !S_ISDIR(st.st_mode)) return false;
    }
    file_version_t now{};
    if (szpont_lversion(path.c_str(), &now) || !same_generation(preview->version, now)) return false;
    if (!same_version(preview->version, now)) {
        // A write after the worker's inspection still belongs to the moved
        // object. Explicit approvals, however, are for one exact version.
        if (!concurrent || !original.pending) return false;
        *concurrent = {DiskChange::Contents, now};
    }
    if (original.pending) return !attached(folder(original.path), original.pending->parent);
    return !moved || path == original.path || original_absent(original.path);
}

void Relocation::follow_folder(const std::string &from, const std::string &to, const file_version_t &picked) {
    const auto &source = *original.pending;
    auto approved = preview;
    preview.reset();
    rebound.reset();
    moved = selected = false;
    status = "Folder unavailable or replaced";
    if (!session_path(from) || !session_path(to) || !session_path(source.path) ||
        source.path.compare(0, from.size() + 1, from + "/") || from == to) return;
    root = to;
    path = to + source.path.substr(from.size());
    if (!session_path(path) || !attached(root, root_id) || (picked.filesystem && !same_generation(picked, root_id)) ||
        attached(from, root_id) || source.unresolved || source.publication_barrier) return;

    // A directory rename changes neither the file nor its immediate parent.
    // Inspect against the old snapshot so an intervening write cannot silently
    // become the new save baseline. No decoding or buffer replacement here.
    auto candidate = std::make_shared<Document>(source);
    candidate->path = path;
    change = candidate->inspect();
    status = "Missing, replaced or inaccessible";
    if (change.change != DiskChange::Unchanged && change.change != DiskChange::Metadata &&
        change.change != DiskChange::Contents) return;
    original.base = SessionBase::capture(source);
    preview = original.base;
    if (change.change != DiskChange::Unchanged) preview->version = change.version;
    moved = true;
    if ((approved && !same_version(approved->version, preview->version)) || !current(approved ? nullptr : &change)) {
        preview.reset();
        moved = false;
        status = "Changed during review — preview again";
        return;
    }
    if (change.change != DiskChange::Unchanged) preview->version = change.version;
    if (!candidate->draft_origin)
        candidate->draft_origin = std::make_shared<DraftOrigin>(DraftOrigin{source.path, original.base});
    rebound = std::move(candidate);
    selected = true;
    status = change.change == DiskChange::Unchanged ? "Verified original" : "Original edited — review with F7";
}

void Relocation::inspect(const std::string &from, const std::string &to, const file_version_t &directory) {
    auto prefix = [](std::string path) {
        if (!path.empty() && path.back() != '/') path += '/';
        return path;
    };
    auto source = prefix(from);
    if (!session_path(from) || !session_path(to) || !session_path(original.path)) {
        status = "Use absolute paths without . or ..";
        return;
    }
    if (original.path.compare(0, source.size(), source)) {
        status = "Outside old folder";
        return;
    }
    root = to;
    root_id = directory;
    path = prefix(to) + original.path.substr(source.size());
    inspect_candidate();
}

void Relocation::inspect_candidate(const SzpontUI::FilePicker::OpenFile *picked) {
    if (picked) {
        path = picked->path;
        root = folder(path);
        root_id = picked->parent;
    }
    if (!root_id.filesystem) { status = "New folder unavailable or replaced"; return; }
    Document doc;
    doc.path = path;
    if (!session_path(path)) { status = "Invalid or oversized path"; return; }
    auto result = load_file(path, doc.saved, doc.identity, doc.version, doc.parent, picked, &doc.parent_info);
    if ((result != FileResult::Ok && result != FileResult::TooLarge) ||
        doc.inspect().change != DiskChange::Unchanged) {
        status = "Missing, inaccessible or changing";
        return;
    }
    preview = SessionBase::capture(doc);
    if (!current()) {
        preview.reset();
        status = "Folder changed or linked subfolder";
        return;
    }
    auto change = original.base.compare(doc);
    bool absent = path == original.path || original_absent(original.path);
    moved = selected = change == DiskChange::Unchanged && absent && preview->links == 1;
    if (moved) status = path == original.path ? "Original" : "Moved original";
    else if (!original.base.version.filesystem) status = "Unverified session entry";
    else if (preview->links > 1 || (!absent && original.base.same_object(*preview))) status = "Ambiguous alias";
    else if (original.base.hash != preview->hash) status = original.base.same_object(*preview) ? "Edited" : "Replaced / different contents";
    else if (result == FileResult::TooLarge) status = "Large file — identity uncertain";
    else if (!original.base.same_object(*preview)) status = "Matching bytes — possible copy";
    else if (change == DiskChange::Folder) status = "Different parent folder";
    else status = "Version or permissions changed";
}

bool Relocation::matches(const Document &doc) const {
    return current() && path == doc.path && preview->matches_snapshot(doc) &&
           preview->compare(doc) == DiskChange::Unchanged;
}

Bookmark Bookmark::capture(std::string_view text, size_t offset) {
    size_t start = offset > radius ? offset - radius : 0;
    size_t end = std::min(text.size(), offset + radius);
    while (start < offset && SzpontUI::Utf8::continuation(text[start])) ++start;
    while (end < text.size() && SzpontUI::Utf8::continuation(text[end])) --end;
    return {offset, offset - start, std::string(text.substr(start, end - start))};
}

std::optional<size_t> Bookmark::locate(std::string_view text, bool exact) const {
    size_t at = offset;
    if (exact) {
        if (at > text.size() || at < left || text.substr(at - left, context.size()) != context) return {};
    } else {
        if (context.empty()) return {};
        auto start = text.find(context);
        if (start == text.npos || text.find(context, start + 1) != text.npos) return {};
        at = start + left;
    }
    if (!SzpontUI::Utf8::grapheme_boundary(text, at)) return {};
    return at;
}

std::vector<size_t> Bookmarks::positions() const {
    std::vector<size_t> result;
    for (auto mark : anchors_) if (mark.offset != std::string::npos) result.push_back(mark.offset);
    std::sort(result.begin(), result.end());
    result.erase(std::unique(result.begin(), result.end()), result.end());
    return result;
}

bool Bookmarks::toggle(size_t offset) {
    auto end = std::remove_if(anchors_.begin(), anchors_.end(), [offset](auto mark) { return mark.offset == offset; });
    if (end != anchors_.end()) anchors_.erase(end, anchors_.end());
    else if (anchors_.size() == limit) return false;
    else anchors_.push_back({++serial_, offset});
    return true;
}

void Bookmarks::edit(const SzpontUI::TextArea::Change &change, std::string_view result) {
    using Direction = SzpontUI::TextArea::Direction;
    // Mirror TextArea's bounded history, including format-only entries. Match
    // by ID so undo never resurrects a mark explicitly removed by the user.
    Snapshot previous;
    if (change.direction == Direction::Commit) redo_.clear();
    else {
        auto &from = change.direction == Direction::Undo ? undo_ : redo_;
        if (!from.empty()) {
            previous = std::move(from.back());
            from.pop_back();
        }
    }
    auto &to = change.direction == Direction::Undo ? redo_ : undo_;
    if (to.size() == 120) to.pop_front();
    to.push_back(anchors_);
    if (change.metadata_only) return;
    const size_t first = change.position, end = first + change.removed.size();
    for (auto &[id, at] : anchors_) {
        if (at == std::string::npos) continue;
        auto known = std::find_if(previous.begin(), previous.end(), [id](auto a) { return a.id == id; });
        if (known != previous.end()) at = known->offset;
        else if (at >= end) at = at - change.removed.size() + change.inserted.size();
        else if (at >= first) {
            // Multi-line and batch operations can copy unchanged gaps inside
            // a single splice. Otherwise collapse a deleted mark to its start.
            auto context = Bookmark::capture(change.removed, at - first);
            at = first + context.locate(change.inserted, false).value_or(0);
        }
        at = SzpontUI::Utf8::grapheme_ceil(result, at);
    }
}

void Bookmarks::prepare(std::string_view before, std::string_view after, const Bookmarks &current, const Bookmarks &other) {
    // The two TextAreas on either side of a merge have separate undo stacks.
    Snapshot next;
    for (auto mark : current.anchors_) {
        auto it = std::find_if(other.anchors_.begin(), other.anchors_.end(), [&](auto a) { return a.id == mark.id; });
        if (it != other.anchors_.end()) next.push_back(*it);
        else {
            // Keep an unmatched anchor dormant on the other side of the
            // boundary. Undo can still recover its exact original position.
            if (mark.offset == std::string::npos) continue;
            auto at = Bookmark::capture(before, mark.offset).locate(after, before == after);
            next.push_back({mark.id, at.value_or(std::string::npos)});
        }
    }
    anchors_ = std::move(next);
}

void Bookmarks::exchange(Bookmarks &other, Bookmarks &prepared) noexcept {
    other.serial_ = serial_;
    other.anchors_.swap(anchors_);
    anchors_.swap(prepared.anchors_);
    undo_.swap(other.undo_);
    redo_.swap(other.redo_);
}

void Bookmarks::save(SessionTab &view, std::string_view text) const {
    if (anchors_.empty()) return;
    view.text_hash = fingerprint(text);
    for (auto at : positions()) view.bookmarks.push_back(Bookmark::capture(text, at));
}

void Bookmarks::restore(const SessionTab &view, const Document &doc, std::string_view text) {
    if (view.bookmarks.empty() || doc.preview || view.path != doc.path) return;
    auto change = view.base.compare(doc);
    if (change != DiskChange::Unchanged && change != DiskChange::Contents && change != DiskChange::Metadata) return;
    bool exact = change == DiskChange::Unchanged && view.text_hash == fingerprint(text);
    for (const auto &mark : view.bookmarks) {
        auto at = mark.locate(text, exact);
        if (at && anchors_.size() < limit && std::none_of(anchors_.begin(), anchors_.end(),
            [&](auto a) { return a.offset == *at; })) anchors_.push_back({++serial_, *at});
    }
}

bool SessionBase::matches_snapshot(const Document &doc) const {
    // Both records refer to the old mount, not today's disk image.
    const auto &id = doc.identity;
    return version.filesystem && parent.filesystem && same_generation(parent, doc.parent) &&
           same_version(version, doc.version) && device == id.st_dev && inode == id.st_ino &&
           mode == id.st_mode && uid == id.st_uid && gid == id.st_gid && links == id.st_nlink &&
           hash == fingerprint(doc.saved);
}

namespace {
constexpr std::string_view archive_magic = "SZEDVER1";
constexpr size_t archive_limit = 12 * 1024 * 1024, archive_count = 96, document_count = 16;

// Zero is the pre-existing Unicode/BOM interpretation in both record types.
static size_t interpretation_id(Encoding kind) {
    return kind == Encoding::Windows1250 ? 1 : kind == Encoding::Iso88592 ? 2 :
           kind == Encoding::Utf16RawLE ? 3 : kind == Encoding::Utf16RawBE ? 4 : 0;
}

static Encoding interpretation_from_id(size_t id) {
    return id == 1 ? Encoding::Windows1250 : id == 2 ? Encoding::Iso88592 :
           id == 3 ? Encoding::Utf16RawLE : id == 4 ? Encoding::Utf16RawBE : Encoding::Utf8;
}

// Newest first. Each saved predecessor is reachable only through the exact
// successor published over it. A failed rename leaves an unreachable edge;
// a crash after rename needs no second commit or deduplication pass.
struct VersionHeader {
    SessionBase before, after;
    time_t archived;
    size_t length, size;
};

bool follows(const SessionBase &next, const SessionBase &head) {
    // Rename can change ctime. Compare the data timestamp and contents,
    // and use mount-local generation counters only within the same boot.
    if (next.boot == head.boot) {
        if (!same_generation(next.parent, head.parent) || !same_version(next.version, head.version) ||
            next.device != head.device) return false;
    } else if (!next.boot || !head.boot || !next.type || next.type == 0x01021994) return false;
    return next.type == head.type && next.volume == head.volume && next.folder_inode == head.folder_inode &&
           next.inode == head.inode && next.uid == head.uid && next.gid == head.gid && next.hash == head.hash &&
           next.modified.tv_sec == head.modified.tv_sec && next.modified.tv_nsec == head.modified.tv_nsec;
}

struct VersionArchive {
    struct Entry {
        VersionHeader header;
        std::string_view path, data;
        Encoding interpretation;
        unsigned long identity{};
    };
    std::string storage;
    std::vector<Entry> entries;
    file_version_t expected{};

    bool load(const Directory &dir) {
        int fd = openat(dir.fd, "versions", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT;
        errno = 0;
        bool ok = read_checked(fd, expected, archive_magic, archive_limit, storage);
        int cause = errno;
        close(fd);
        if (!ok && cause) {
            // An I/O failure must never authorize resetting a damaged archive.
            expected = {};
            errno = cause;
        }
        if (!ok) return false;
        std::string_view rest(storage);
        rest.remove_prefix(archive_magic.size());
        while (!rest.empty()) {
            VersionHeader h{};
            if (entries.size() >= archive_count || rest.size() < sizeof(h)) return false;
            auto record = rest;
            std::memcpy(&h, rest.data(), sizeof(h));
            rest.remove_prefix(sizeof(h));
            // Path lengths occupy 13 bits including the 4096-byte maximum.
            size_t id = h.length >> 13;
            if (id > 4) return false;
            h.length &= 8191;
            if (h.length > 4096 || h.length > rest.size() || h.size > SzpontUI::max_text_bytes ||
                h.size > rest.size() - h.length || !h.before.version.filesystem || !h.after.version.filesystem ||
                !same_generation(h.before.parent, h.after.parent)) return false;
            auto path = rest.substr(0, h.length), data = rest.substr(h.length, h.size);
            if (!valid_name(std::string(path)) || fingerprint(data) != h.before.hash) return false;
            entries.push_back({h, path, data, interpretation_from_id(id),
                               fingerprint(record.substr(0, sizeof(h) + h.length + h.size))});
            rest.remove_prefix(h.length + h.size);
        }
        return true;
    }

    void list(FileJob &job) const {
        // Walk newest first. Each disconnected successor starts a new lineage,
        // even when the path has been reused or the saves are interleaved.
        struct Chain { std::string_view path; SessionBase head; };
        std::vector<Chain> chains;
        const bool account = job.op == Operation::ListArchive;
        // Track reachability before filtering, including invisible and no-op edges.
        const bool bound = job.base && !job.base->unresolved && !job.base->path.empty();
        SessionBase head = bound ? SessionBase::capture(*job.base) : SessionBase{};
        for (size_t i = 0; i < entries.size(); ++i) {
            const auto &e = entries[i];
            bool reachable = bound && job.base->path == e.path && follows(e.header.after, head);
            if (reachable) head = e.header.before;
            if (!account && !reachable) continue;
            size_t chain = 0;
            while (chain < chains.size() && (chains[chain].path != e.path ||
                   !follows(e.header.after, chains[chain].head))) ++chain;
            if (chain == chains.size()) {
                chains.push_back({e.path, e.header.before});
            } else chains[chain].head = e.header.before;
            if (!account && e.header.before.hash == e.header.after.hash) continue;
            Buffer decoded;
            if (!decoded.decode(e.data, e.interpretation)) continue;
            job.versions.push_back({std::string(e.path), decoded.format(), e.header.archived, e.data.size(),
                                    chain + 1, i, e.identity, reachable && e.header.before.hash != e.header.after.hash});
        }
        if (account) std::sort(job.versions.begin(), job.versions.end(), [](const auto &a, const auto &b) {
            if (a.path != b.path) return a.path < b.path;
            if (a.chain != b.chain) return a.chain < b.chain;
            return a.record < b.record;
        });
    }

    bool write(const Directory &dir, const file_version_t &lease, ProfileWrite &p) {
        std::string bytes(archive_magic);
        size_t count = 0;
        for (const auto &e : entries) {
            if (++count > archive_count || bytes.size() + sizeof(e.header) + e.path.size() + e.data.size() > archive_limit)
                break;
            auto header = e.header;
            header.length |= interpretation_id(e.interpretation) << 13;
            bytes.append(reinterpret_cast<const char *>(&header), sizeof(header));
            bytes += e.path;
            bytes += e.data;
        }
        return publish_profile(dir, "versions", bytes, expected, lease, p);
    }
};
}

bool RecoveryStore::stage_version(const Destination &target, const Document &successor, Encoding previous, ProfileWrite &p) {
    if (!valid_name(target.path) || target.before.size() > SzpontUI::max_text_bytes) return false;
    return with_profile_lock("versions", [&](const Directory &dir, const file_version_t &lease) {
        VersionArchive archive;
        if (p.folder.filesystem) {
            if (resume_profile(dir, "versions", lease, p)) return true;
            if (p.state != RecoveryState::Conflict || !same_generation(p.folder, dir.id) ||
                !same_version(p.owner, lease) || !p.attempted) return false;
        }
        if (!archive.load(dir)) return false;
        Document prior;
        prior.identity = target.expected;
        prior.parent = target.parent;
        prior.parent_info = successor.parent_info;
        prior.version = target.version;
        prior.saved = target.before;
        VersionHeader h{SessionBase::capture(prior), SessionBase::capture(successor), time(nullptr),
                        target.path.size(), target.before.size()};
        {
            // Recovery can run after the archive commit but before R8 records it.
            // A different editor may already have appended another edge to
            // our published archive. Never roll that archive back.
            for (const auto &e : archive.entries) {
                if (e.path != target.path || !follows(e.header.after, h.after) ||
                    !follows(e.header.before, h.before) || e.data != target.before) continue;
                p.state = RecoveryState::SyncPending;
                if (fsync(dir.fd)) return false;
                p.state = RecoveryState::Ready;
                return true;
            }
            if (p.attempted) return false;
        }
        size_t count = 1;
        auto &items = archive.entries;
        items.erase(std::remove_if(items.begin(), items.end(), [&](const auto &e) {
            return e.path == target.path && ++count > document_count;
        }), items.end());
        items.insert(items.begin(), VersionArchive::Entry{h, target.path, target.before, previous});
        return archive.write(dir, lease, p);
    }, !p.folder.filesystem);
}

bool RecoveryStore::versions(FileJob &job) {
    if ((job.op == Operation::ListVersions || (job.op == Operation::ClearVersions && !job.damaged_archive && !job.delete_one)) &&
        (!job.base || !valid_name(job.base->path))) return false;
    return with_profile_lock("versions", [&](const Directory &dir, const file_version_t &lease) {
        VersionArchive archive;
        if (job.profile.folder.filesystem) return resume_profile(dir, "versions", lease, job.profile);
        bool valid = archive.load(dir);
        const auto &key = job.selected_version;
        auto matches = [&]() {
            if (!valid || !job.archive.filesystem || !same_version(archive.expected, job.archive) ||
                key.record >= archive.entries.size()) return false;
            const auto &e = archive.entries[key.record];
            return e.identity == key.identity && e.path == key.path && e.data.size() == key.bytes &&
                   e.header.archived == key.archived;
        };
        if (job.op == Operation::ClearVersions) {
            if (!valid && !archive.expected.filesystem) return false;
            if (!job.archive.filesystem || !same_version(archive.expected, job.archive) || valid == job.damaged_archive) {
                job.profile.state = RecoveryState::Conflict;
                return false;
            }
            auto &items = archive.entries;
            if (job.delete_one) {
                if (!matches()) { job.profile.state = RecoveryState::Conflict; return false; }
                items.erase(items.begin() + key.record);
            } else if (!valid) items.clear();
            else items.erase(std::remove_if(items.begin(), items.end(), [&](const auto &e) {
                return e.path == job.base->path;
            }), items.end());
            return archive.write(dir, lease, job.profile);
        }
        if (job.op == Operation::ReadVersion || job.op == Operation::RestoreVersion || job.version_preview) {
            file_version_t live{};
            if (matches() && (job.op != Operation::RestoreVersion || key.restorable)) {
                const auto &e = archive.entries[key.record];
                if (job.document.baseline.decode(e.data, e.interpretation) && dir.valid() &&
                    !szpont_lversion((dir.path + "/versions").c_str(), &live) && same_version(live, job.archive))
                    return true;
            }
            job.error = "Archive changed or unavailable. Reopen Versions (F9) and select again.";
            return false;
        }
        job.archive = archive.expected;
        if (!valid) {
            job.damaged_archive = archive.expected.filesystem != 0;
            return false;
        }
        archive.list(job);
        return true;
    }, !job.profile.folder.filesystem);
}

bool SessionStore::resolve() {
    if (!acquire() || !recover_profile(*directory_, name_, lease_, pending_)) return false;
    if (pending_.published.filesystem) expected_ = pending_.published;
    pending_ = {};
    return true;
}

// Flag 256 extends the checksummed name with NUL, the original draft
// baseline and its path. Old single-name records keep their exact layout.
constexpr size_t session_name_limit = 8193 + sizeof(SessionBase);
static bool decode_session(std::string bytes, std::vector<SessionTab> &tabs) {
    const bool legacy = bytes.compare(0, legacy_magic.size(), legacy_magic) == 0;
    const bool prior = bytes.compare(0, prior_magic.size(), prior_magic) == 0;
    if (!legacy && !prior && bytes.compare(0, session_magic.size(), session_magic)) return false;
    const bool intact = verify_manifest(bytes, legacy ? legacy_magic : prior ? prior_magic : session_magic);
    const size_t base_size = prior ? offsetof(SessionBase, boot) : sizeof(SessionBase);
    const size_t header = prior ? tab_magic.size() + sizeof(ViewRecord) + base_size : tab_header;
    if (legacy && !intact) return false;
    std::string_view rest(bytes);
    rest.remove_prefix(session_magic.size());
    bool active = false;
    const bool empty = rest.empty();
    while (!rest.empty() && tabs.size() < session_limit) {
        ViewRecord r{};
        SessionBase base{};
        SelectionRecord selection{};
        unsigned long sum{};
        if (legacy) {
            if (rest.size() < sizeof(r)) break;
            std::memcpy(&r, rest.data(), sizeof(r));
            rest.remove_prefix(sizeof(r));
            if (r.length > rest.size()) break;
        } else {
            // A broken length must not hide subsequent independently checked views.
            auto pos = rest.find(tab_magic);
            if (pos == rest.npos) break;
            auto record = rest.substr(pos);
            if (record.size() < header + sizeof(unsigned long)) break;
            rest = record.substr(tab_magic.size());
            std::memcpy(&r, rest.data(), sizeof(r));
            if (r.length > session_name_limit || r.length > record.size() - header - sizeof(unsigned long)) continue;
            std::memcpy(&sum, record.data() + header + r.length, sizeof(sum));
            if (sum != fingerprint(record.substr(0, header + r.length))) continue;
            std::memcpy(&base, rest.data() + sizeof(r), base_size);
            if (!prior) std::memcpy(&selection, rest.data() + sizeof(r) + base_size, sizeof(selection));
            rest = record.substr(header);
        }
        auto path = rest.substr(0, r.length);
        rest.remove_prefix(r.length + (legacy ? 0 : sizeof(unsigned long)));
        std::shared_ptr<DraftOrigin> origin;
        if (!legacy && !prior && (r.flags & 256UL)) {
            auto split = path.find('\0');
            if (split == path.npos || path.size() - split <= 1 + sizeof(SessionBase)) continue;
            origin = std::make_shared<DraftOrigin>();
            std::memcpy(&origin->base, path.data() + split + 1, sizeof(SessionBase));
            origin->path = path.substr(split + 1 + sizeof(SessionBase));
            if (!valid_name(origin->path) || !origin->base.version.filesystem) continue;
            path = path.substr(0, split);
        }
        // Bits 7 and 8 are reserved for bookmarks and draft origin.
        size_t interpretation = ((r.flags & 96UL) >> 5) | ((r.flags & 512UL) >> 7);
        if (r.line == SIZE_MAX ||
            r.column == SIZE_MAX || (legacy || prior ? r.flags > 7UL : r.flags > 1023UL || interpretation > 4) ||
            bool(base.version.filesystem) != bool(base.parent.filesystem) || !valid_name(std::string(path))) continue;
        tabs.push_back({std::string(path), r.line, r.column, !active && bool(r.flags & 1),
                        bool(r.flags & 2), bool(r.flags & 4), base});
        tabs.back().bookmarks_only = r.flags & 128UL;
        tabs.back().draft_origin = std::move(origin);
        tabs.back().interpretation = interpretation_from_id(interpretation);
        if (r.flags & 8) tabs.back().selection = SzpontUI::TextArea::ViewState{
            selection.anchor, selection.cursor, selection.top, selection.first_column, bool(r.flags & 16)};
        active |= tabs.back().active;
        auto &tab = tabs.back();
        for (size_t i = 0; !legacy && !prior && i < Bookmarks::limit && rest.size() >= bookmark_size &&
             rest.substr(0, bookmark_magic.size()) == bookmark_magic; ++i) {
            auto record = rest.substr(0, bookmark_size);
            rest.remove_prefix(bookmark_size);
            BookmarkRecord b;
            unsigned long check;
            std::memcpy(&b, record.data() + bookmark_magic.size(), sizeof(b));
            std::memcpy(&check, record.data() + bookmark_size - sizeof(check), sizeof(check));
            if (check != fingerprint(record.substr(0, bookmark_size - sizeof(check))) || b.owner != sum ||
                b.offset > SzpontUI::max_text_bytes || b.length > sizeof(b.context) || b.left > b.offset ||
                b.left > Bookmark::radius || b.left > b.length || b.length - b.left > Bookmark::radius ||
                (!tab.bookmarks.empty() && b.hash != tab.text_hash)) continue;
            std::string context(b.context, b.length);
            if (!SzpontUI::Utf8::valid(context) || (b.left < b.length && SzpontUI::Utf8::continuation(context[b.left]))) continue;
            tab.text_hash = b.hash;
            tab.bookmarks.push_back({b.offset, b.left, std::move(context)});
        }
    }
    return (empty && intact) || !tabs.empty();
}

bool SessionStore::load(std::vector<SessionTab> &tabs) {
    tabs.clear();
    const bool resolved = resolve();
    if (!resolved) {
        // Inspection proved the exact image and predecessor. A failed sync
        // must not hide those views, nor authorize another publication.
        if (pending_.staged.filesystem && (pending_.state == RecoveryState::SyncPending ||
            pending_.state == RecoveryState::Unpublished)) return decode_session(pending_.bytes, tabs);
        // An ambiguous intent cannot supersede an intact, committed layout.
        // Keep writes blocked behind the failed operation until explicit review.
        if (pending_.state != RecoveryState::Conflict || !acquire()) return false;
    }
    int fd = openat(directory_->fd, name_.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) {
        if (!resolved || errno != ENOENT || expected_.filesystem) return false;
        initialized_ = true;
        return true;
    }
    std::string bytes;
    file_version_t observed{};
    bool ok = read_manifest(fd, observed, session_magic.size() + sizeof(unsigned long),
                            session_limit * (tab_header + session_name_limit + sizeof(unsigned long) + Bookmarks::limit * bookmark_size), bytes);
    close(fd);
    if (!ok || !acquire() || !attached(directory_->path + "/" + name_, observed)) return false;
    if (!resolved) {
        unsigned long sum;
        std::memcpy(&sum, bytes.data() + bytes.size() - sizeof(sum), sizeof(sum));
        if (fingerprint(std::string_view(bytes).substr(0, bytes.size() - sizeof(sum))) != sum) return false;
        return decode_session(std::move(bytes), tabs);
    }
    expected_ = observed;
    initialized_ = true;
    return decode_session(std::move(bytes), tabs);
}

static bool encode_session(const std::vector<SessionTab> &tabs, std::string &bytes) {
    bytes.assign(session_magic);
    for (const auto &tab : tabs) {
        if (!valid_name(tab.path)) return false;
        auto base = tab.pending ? SessionBase::capture(*tab.pending) : tab.base;
        if (tab.pending && (!base.version.filesystem || !base.parent.filesystem || tab.pending->path != tab.path))
            return false;
        auto start = bytes.size();
        bytes += tab_magic;
        ViewRecord r{tab.path.size(), tab.line, tab.column, tab.active + 2UL * tab.wrap + 4UL * tab.numbers};
        auto interpretation = interpretation_id(tab.pending ? tab.pending->baseline.encoding : tab.interpretation);
        r.flags |= ((interpretation & 3) << 5) | ((interpretation & 4) << 7);
        if (tab.bookmarks_only) r.flags |= 128UL;
        auto origin = tab.pending ? tab.pending->draft_origin : tab.draft_origin;
        if (origin) {
            if (!valid_name(origin->path) || !origin->base.version.filesystem) return false;
            r.flags |= 256UL;
            r.length += 1 + sizeof(SessionBase) + origin->path.size();
        }
        SelectionRecord selection{};
        if (tab.selection) {
            const auto &s = *tab.selection;
            selection = {s.anchor, s.cursor, s.top, s.first_column};
            r.flags |= 8UL | (s.upstream ? 16UL : 0UL);
        }
        bytes.append(reinterpret_cast<const char *>(&r), sizeof(r));
        bytes.append(reinterpret_cast<const char *>(&base), sizeof(base));
        bytes.append(reinterpret_cast<const char *>(&selection), sizeof(selection));
        bytes += tab.path;
        if (origin) {
            bytes += '\0';
            bytes.append(reinterpret_cast<const char *>(&origin->base), sizeof(SessionBase));
            bytes += origin->path;
        }
        auto sum = fingerprint(std::string_view(bytes).substr(start));
        bytes.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
        for (size_t i = 0; i < std::min(tab.bookmarks.size(), Bookmarks::limit); ++i) {
            const auto &mark = tab.bookmarks[i];
            BookmarkRecord b{sum, tab.text_hash, mark.offset, mark.left, mark.context.size(), {}};
            if (b.length > sizeof(b.context)) continue;
            std::memcpy(b.context, mark.context.data(), b.length);
            start = bytes.size();
            bytes += bookmark_magic;
            bytes.append(reinterpret_cast<const char *>(&b), sizeof(b));
            auto check = fingerprint(std::string_view(bytes).substr(start));
            bytes.append(reinterpret_cast<const char *>(&check), sizeof(check));
        }
    }
    return true;
}

bool SessionStore::save(const std::vector<SessionTab> &tabs, const std::vector<Relocation> *moves) {
    if (tabs.size() > session_limit || !acquire()) return false;
    // The queue keeps the original request at its head until it resolves.
    if (pending_.folder.filesystem) return !moves && resolve();
    std::string bytes;
    if (!encode_session(tabs, bytes)) return false;
    if (!publish_profile(*directory_, name_, bytes, expected_, lease_, pending_, moves)) {
        if (moves && !pending_.published.filesystem) {
            int cause = errno;
            if (pending_.staged.filesystem) directory_->publish(pending_.temporary, nullptr, pending_.staged);
            pending_ = {};
            errno = cause;
        }
        return false;
    }
    expected_ = pending_.published;
    pending_ = {};
    return true;
}

namespace {
// One atomic account publication. Each row owns its draft bytes, never a
// filename in the recovery scanner's namespace or another window's lease.
constexpr std::string_view workspace_magic = "SZEDWKS1";
constexpr size_t workspace_limit = 12 * 1024 * 1024;

bool workspace_name(std::string_view s) {
    return s.size() <= 96 && s.find_first_not_of(' ') != s.npos && SzpontUI::Utf8::valid(s) &&
           std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

void append_field(std::string &out, std::string_view field) {
    size_t length = field.size();
    out.append(reinterpret_cast<const char *>(&length), sizeof(length));
    out.append(field);
}

bool take_field(std::string_view &in, std::string_view &field) {
    size_t length;
    if (in.size() < sizeof(length)) return false;
    std::memcpy(&length, in.data(), sizeof(length));
    in.remove_prefix(sizeof(length));
    if (in.size() < length) return false;
    field = in.substr(0, length);
    in.remove_prefix(length);
    return true;
}

bool encode_workspace(const std::vector<WorkspaceTask::Row> &rows, std::string &out) {
    if (rows.empty() || rows.size() > session_limit) return false;
    for (const auto &row : rows) {
        auto view = row.view;
        // A directory cannot be a document. Reserve / for untitled views
        // inside the envelope only, without weakening regular session paths.
        if (view.path.empty()) view.path = "/";
        std::string bytes;
        if (!encode_session({view}, bytes)) return false;
        auto sum = fingerprint(bytes);
        bytes.append(reinterpret_cast<const char *>(&sum), sizeof(sum));
        append_field(out, bytes);
        append_field(out, row.draft ? row.draft->metadata() + ':' + row.draft->text : std::string{});
        if (out.size() > workspace_limit) return false;
    }
    return true;
}

bool decode_workspace(std::string_view in, std::vector<WorkspaceTask::Row> &rows) {
    while (!in.empty()) {
        std::string_view record, payload;
        std::vector<SessionTab> views;
        if (rows.size() >= session_limit || !take_field(in, record) || !take_field(in, payload) ||
            record.size() < session_magic.size() + sizeof(unsigned long) ||
            !decode_session(std::string(record), views) || views.size() != 1) return false;
        auto &row = rows.emplace_back();
        row.view = std::move(views.front());
        if (!payload.empty() && (!SzpontUI::Utf8::valid(payload) || !decode_draft(payload, row.draft.emplace(), '7'))) return false;
        if (row.view.path == "/") {
            if (!row.draft || row.view.base.version.filesystem) return false;
            row.view.path.clear();
        }
    }
    return !rows.empty();
}

void inspect_workspace(WorkspaceTask::Row &row) {
    row.selected = true;
    if (row.view.path.empty()) { row.status = "Untitled"; return; }
    Document doc;
    doc.path = row.view.path;
    auto state = load_file(doc.path, doc.saved, doc.identity, doc.version, doc.parent, nullptr, &doc.parent_info);
    if ((state != FileResult::Ok && state != FileResult::TooLarge) || doc.inspect().change != DiskChange::Unchanged) {
        row.status = "Missing, inaccessible or changing";
        row.conflict = true;
    } else {
        row.observed = SessionBase::capture(doc);
        auto change = row.view.base.compare(doc);
        row.conflict = change != DiskChange::Unchanged;
        row.status = !row.conflict ? "Original" : change == DiskChange::Contents ? "Edited" :
                     change == DiskChange::Folder ? "Different parent folder" :
                     change == DiskChange::Metadata ? "Version or permissions changed" : "Replaced / different contents";
    }
    row.copy = row.conflict && bool(row.draft);
    row.selected = !row.conflict;
}
} // namespace

void WorkspaceTask::run() {
    error.clear();
    if (action == Action::Locate) {
        auto &row = rows[slot];
        Relocation move;
        move.original = row.location ? row.location->original : row.view;
        move.inspect_candidate(&*picked);
        if (!move.preview) { error = move.status; return; }
        row.view = move.original.relocated(move.path, *move.preview, move.moved);
        row.observed = move.preview;
        row.status = move.status;
        row.conflict = !move.moved;
        row.copy = row.conflict && bool(row.draft);
        row.disk_only = false;
        row.selected = move.moved;
        row.location = std::move(move);
        return;
    }
    if (action == Action::Append || action == Action::Replace) {
        // Stage every selected image before the GUI removes even one tab.
        for (auto &row : rows) {
            row.prepared.reset();
            if (!row.selected) continue;
            if (row.copy || row.view.path.empty()) {
                row.prepared = std::make_unique<Document>();
                row.prepared->recovered = true;
                continue;
            }
            FileJob open(Operation::Open, 0, 0);
            open.workspace_open = true;
            open.view = row.view;
            open.path = row.view.path;
            open.run();
            if (!open.error.empty() || open.preview_encoding || !row.observed ||
                (row.location && !row.location->matches(open.document)) ||
                !row.observed->matches_snapshot(open.document) || row.observed->compare(open.document) != DiskChange::Unchanged ||
                (open.confirm && !row.conflict)) {
                error = open.error.empty() ? std::string("Source changed. Review again.") : open.error;
                return;
            }
            row.prepared = std::make_unique<Document>(std::move(open.document));
        }
        return;
    }
    const bool ok = with_profile_lock("workspaces", [&](const Directory &dir, const file_version_t &lease) {
        std::string bytes;
        file_version_t expected{};
        std::map<std::string, std::string_view> catalog;
        int fd = openat(dir.fd, "workspaces", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd >= 0) {
            bool valid = read_checked(fd, expected, workspace_magic, workspace_limit, bytes);
            close(fd);
            if (!valid || !attached(dir.path + "/workspaces", expected)) return false;
            std::string_view in(bytes);
            in.remove_prefix(workspace_magic.size());
            while (!in.empty()) {
                std::string_view key, data;
                if (catalog.size() >= 128 || !take_field(in, key) || !workspace_name(key) ||
                    !take_field(in, data) || data.empty() || !catalog.emplace(std::string(key), data).second) return false;
            }
        } else if (errno != ENOENT) return false;
        if (action != Action::List && (version.filesystem || expected.filesystem) && !same_version(version, expected)) {
            error = "Workspace list changed. Refresh first.";
            return false;
        }
        version = expected;
        if (action == Action::Preview) {
            auto found = catalog.find(name);
            return found != catalog.end() && decode_workspace(found->second, rows);
        }
        if (action != Action::List) {
            if ((action == Action::Create || action == Action::Rename) && (!workspace_name(target) || catalog.count(target))) {
                error = "Enter a unique name (1–96 bytes).";
                return false;
            }
            if (action != Action::Create && !catalog.count(name)) return false;
            std::string data;
            if (action == Action::Rename) {
                catalog[target] = catalog.at(name);
                catalog.erase(name);
            } else if (action == Action::Erase) catalog.erase(name);
            else {
                if (!encode_workspace(rows, data)) return false;
                catalog[action == Action::Create ? target : name] = data;
            }
            std::string out(workspace_magic);
            for (auto &[key, value] : catalog) { append_field(out, key); append_field(out, value); }
            if (out.size() > workspace_limit || catalog.size() > 128) {
                error = "Workspace limit: 128 names, 12 MiB total.";
                return false;
            }
            ProfileWrite write;
            if (!publish_profile(dir, "workspaces", out, expected, lease, write)) return false;
            version = write.published;
        }
        names.clear();
        for (auto &[key, value] : catalog) names.push_back(key);
        return true;
    });
    if (!ok && error.empty()) error = "Cannot read or publish workspaces. Refresh to retry.";
    if (ok && action == Action::Preview) for (auto &row : rows) inspect_workspace(row);
}

bool RecentEntry::matches(const Document &doc) const {
    return path == doc.path && same_version(version, doc.version) && same_generation(parent, doc.parent) &&
           fingerprint == SzpontEdit::fingerprint(doc.saved);
}

DiskChange RecentEntry::compare_location(const Document &doc) const {
    if (!same_generation(version, doc.version)) return DiskChange::Replaced;
    if (folder(path) == folder(doc.path) && !same_generation(parent, doc.parent)) return DiskChange::Folder;
    if (path != doc.path) {
        // A second hard link is not a move. The old name may have been reused.
        file_version_t old{};
        if (szpont_lversion(path.c_str(), &old) ? errno != ENOENT : same_generation(old, version))
            return DiskChange::Unavailable;
    }
    return same_version(version, doc.version) && fingerprint == SzpontEdit::fingerprint(doc.saved)
        ? DiskChange::Unchanged : DiskChange::Contents;
}

bool RecentEntry::matches_view(const SessionTab &view) const {
    return view.path == path && same_version(view.base.version, version) &&
           same_generation(view.base.parent, parent) && view.base.hash == fingerprint;
}

ClosedTab::ClosedTab(const Document &doc, SzpontUI::TextArea &text, bool discarded)
    : view{doc.path, 0, 0, true, text.word_wrap(), text.line_numbers(), SessionBase::capture(doc)} {
    view.interpretation = doc.baseline.encoding;
    // Offsets in a discarded revision do not describe the saved text.
    if (!discarded) {
        view.line = text.line() + (doc.preview ? doc.preview->first.line : 0);
        view.column = text.column() + (doc.preview && !text.line() ? doc.preview->first.column : 0);
        if (!doc.preview) view.selection = text.view_state();
    }
}

bool ClosedTab::matches(const Document &doc) const {
    return view.path == doc.path && view.base.compare(doc) == DiskChange::Unchanged;
}

// A matching name alone permits rescue as a copy, never an in-place save.
static int match_base(const Document &doc, const Document &disk) {
    if (doc.path != disk.path || !doc.parent.filesystem || !same_generation(doc.parent, disk.parent) ||
        !doc.same_identity(disk)) return 0;
    return same_version(doc.version, disk.version) && same_metadata(doc.identity, disk.identity) &&
           doc.saved == disk.saved ? 2 : 1;
}

// An external editor may have atomically replaced the original before the
// review started. Later writes to that same object may reopen comparison,
// but committing a merge still requires the exact image shown in the panel.
static bool reviewed_disk(const std::shared_ptr<const ConflictReview> &review,
                          const Document &base, const Document &disk, bool for_comparison = false) {
    if (!review || base.path != disk.path || !same_generation(base.parent, disk.parent)) return false;
    const auto &v = review->versions;
    return same_version(v.base, base.version) && same_generation(v.disk, disk.version) &&
           v.path == fingerprint(base.path) && v.original == fingerprint(base.saved) &&
           (for_comparison || (same_version(v.disk, disk.version) && v.external == fingerprint(disk.saved)));
}

static int match_draft(const Recovery &item, const Document &disk) {
    int match = match_base(item.document, disk);
    return match ? match : int(reviewed_disk(item.review, item.document, disk, true));
}

void Recovery::detach() {
    review.reset();
    disk.reset();
    detached_path = std::move(document.path);
    auto intent = std::move(document.unresolved);
    document = Document{};
    document.unresolved = std::move(intent);
    document.recovered = true;
}

namespace {
// The first recovery slot is the exact launch revision. Bind the writable
// companion to that session without putting a user-controlled path on disk.
struct NanoLease {
    unsigned long folder, owner, boot, line, column;
    file_version_t file;
    unsigned long checksum;
};

unsigned long nano_checksum(const NanoLease &h) {
    return fingerprint({reinterpret_cast<const char *>(&h), offsetof(NanoLease, checksum)});
}

bool nano_text(Buffer &buffer, std::string_view bytes);
}

bool RecoveryStore::stage_nano(FileJob &job) {
    auto &error = job.error;
    if (!prepare(error)) return false;
    if (fd_ >= 0 || !job.base || job.base->preview || job.base->unresolved || job.base->sync_pending ||
        (!job.base->path.empty() && job.base->inspect().change != DiskChange::Unchanged) ||
        job.buffer.text.find('\0') != job.buffer.text.npos || !job.buffer.valid_edit(error)) {
        if (error.empty()) error = "Document changed or cannot be represented in nano.";
        return false;
    }
    // A nano claim decodes the companion over its launch snapshot. Keep
    // the unsaved editor revision independently claimable even if nano
    // truncates the companion and the editor dies before the next debounce.
    if (job.store) {
        job.store->set_review(job.review);
        if (!job.store->checkpoint(*job.base, job.buffer, error)) return false;
    }
    if (!SzpontUI::sync_parent_directory(directory_->path)) return recovery_error(error, "home sync");
    fd_ = directory_->temporary(file_, "nanojob-");
    if (fd_ < 0 || !private_file(fd_) || flock(fd_, LOCK_EX | LOCK_NB) || fversion(fd_, &lease_))
        return recovery_error(error, "nano lease");
    auto &work = job.document;
    work.path = file_ + ".txt";
    work.parent = directory_->id;
    int out = openat(directory_->fd, (session_name() + ".txt").c_str(),
                     O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) {
        recovery_error(error, "nano creation");
        directory_->publish(file_, nullptr, lease_);
        return false;
    }
    auto append = [](int fd, std::string_view data) {
        while (!data.empty()) {
            auto n = write(fd, data.data(), data.size());
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            data.remove_prefix(n);
        }
        return true;
    };
    // nano normally creates a magic empty last line for unterminated
    // documents. Supply that separator ourselves so Save without edits
    // round-trips the absence of a final newline as well.
    const auto &text = job.buffer.text;
    const bool pad = !text.empty() && text.back() != '\n' && text.size() < SzpontUI::max_text_bytes;
    bool ok = private_file(out) && append(out, text) && (!pad || append(out, "\n")) && !fsync(out);
    if (fversion(out, &nano_file_) || !private_file(out)) ok = false;
    if (close(out)) ok = false;
    work.version = nano_file_;
    NanoLease binding{directory_->id.inode, lease_.inode, boot_token(), job.start_line,
                      job.start_column, nano_file_, 0};
    binding.checksum = nano_checksum(binding);
    if (ok) ok = append(fd_, {reinterpret_cast<const char *>(&binding), sizeof(binding)});
    if (fversion(fd_, &lease_)) ok = false;
    barrier_ = LeaseBarrier::File;
    if (ok && publish(*job.base, job.buffer, error) && nano_current()) {
        job.nano_base = std::make_shared<const Buffer>(std::move(job.buffer));
        return true;
    }
    if (error.empty()) recovery_error(error, "nano staging");
    std::string ignored;
    remove(ignored);
    return false;
}

bool RecoveryStore::nano_current() const {
    file_version_t file{}, lease{}, emergency{};
    if (!szpont_lversion((file_ + ".txt.save").c_str(), &emergency)) {
        if (!same_version(emergency_, emergency)) return false;
    } else if (errno != ENOENT || nano_emergency()) return false;
    return nano_file_.filesystem && directory_->valid() && directory_->private_folder() &&
           !szpont_lversion(file_.c_str(), &lease) && same_version(lease, lease_) &&
           !szpont_lversion((file_ + ".txt").c_str(), &file) && same_version(file, nano_file_);
}

bool RecoveryStore::read_nano(Buffer &buffer, size_t &line, size_t &column, std::string &error) {
    NanoLease h{};
    char extra;
    std::string data;
    struct stat st{};
    file_version_t parent{}, version{};
    if (!prepare(error) || lseek(fd_, 0, SEEK_SET) != 0 ||
        !read_exact(fd_, reinterpret_cast<char *>(&h), sizeof(h)) || read(fd_, &extra, 1) != 0 ||
        h.folder != directory_->id.inode || h.owner != lease_.inode || h.checksum != nano_checksum(h) ||
        load_file(file_ + ".txt", data, st, version, parent) != FileResult::Ok ||
        !same_generation(parent, directory_->id) || st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1 ||
        version.inode != h.file.inode || ((!h.boot || !boot_token() || h.boot == boot_token()) &&
                                         !same_generation(version, h.file))) {
        error = msg_id("Cannot verify nano result. Recovery files kept: ") + file_ + ".txt";
        return false;
    }
    nano_file_ = version;
    // SIGHUP/SIGTERM can leave newer text in nano's exclusive emergency
    // save. It is a rescue source only: never unlink a file we didn't create.
    file_version_t rescue{};
    if (!szpont_lversion((file_ + ".txt.save").c_str(), &rescue)) {
        if (load_file(file_ + ".txt.save", data, st, emergency_, parent) != FileResult::Ok ||
            !same_version(rescue, emergency_) || !same_generation(parent, directory_->id) ||
            st.st_uid != geteuid() || (st.st_mode & 077) || st.st_nlink != 1) {
            error = msg_id("Unverified nano emergency file kept: ") + file_ + ".txt.save";
            return false;
        }
    }
    if (!buffer.text.empty() && buffer.text.back() != '\n' && buffer.text.size() < SzpontUI::max_text_bytes &&
        !data.empty() && data.back() == '\n') {
        data.pop_back();
        if (!data.empty() && data.back() == '\r') data.pop_back();
    }
    if (!nano_text(buffer, data)) {
        error = msg_id("Invalid or unsupported nano text. Recovery kept: ") + file_ + ".txt";
        return false;
    }
    line = h.line;
    column = h.column;
    if (nano_current()) return true;
    error = msg_id("nano file changed while reading. Recovery kept: ") + file_ + ".txt";
    return false;
}

bool RecoveryStore::remove_nano(std::string &error) {
    if (!nano_file_.filesystem) return true;
    if (!nano_current() || !directory_->publish(file_ + ".txt", nullptr, nano_file_, nullptr, &file_, &lease_))
        return recovery_error(error, "nano cleanup", EAGAIN);
    nano_file_ = {};
    return !fsync(directory_->fd) || recovery_error(error, "nano folder sync");
}

bool RecoveryStore::claim(Recovery &item, std::string &error, const Document *requested, bool require_identity,
                          const SessionBase *session, const std::string &only, unsigned long inode) {
    if (fd_ >= 0 || !prepare(error)) return false;
    int scan = dup(directory_->fd);
    if (scan < 0) return recovery_error(error, "scan");
    DIR *dir = fdopendir(scan);
    if (!dir) { close(scan); return recovery_error(error, "scan"); }
    // Sequence numbers order slots within one session only. Compare the
    // publication times of session winners, preferring the requested base.
    std::tuple<int, time_t, long, unsigned long> best{};
    while (auto *entry = readdir(dir)) {
        std::string name(entry->d_name);
        const bool nano = name.compare(0, 8, "nanojob-") == 0;
        if (name.size() != 14 || (!nano && name.compare(0, 8, "session-"))) continue;
        // Offer external results independently of a path-based draft claim:
        // the original may have another unsaved revision in a regular lease.
        if (nano && requested && (session || !only.empty())) continue;
        if (!only.empty() && name != only) continue;
        auto base = directory_->path + "/" + name;
        if (!directory_->valid()) { recovery_error(error, "folder check", EAGAIN); break; }
        int lease = open(base.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (lease < 0) {
            if (errno != ENOENT) recovery_error(error, "session open");
            continue;
        }
        file_version_t token{}, slots[2]{};
        if (!private_file(lease) || flock(lease, LOCK_EX | LOCK_NB) != 0 || fversion(lease, &token) ||
            (!only.empty() && token.inode != inode) || !attached(base, token)) {
            close(lease);
            continue;
        }
        Recovery latest;
        unsigned long newest = 0;
        timespec modified{};
        file_version_t stage{}, candidate_nano{}, emergency{};
        unsigned long newest_sum{};
        for (unsigned slot = 0; slot < 3; ++slot) {
            const bool staging = slot == 2;
            auto path = base + (staging ? ".stage" : slot ? ".1" : ".0");
            int in = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
            if (in < 0) {
                if (errno != ENOENT) recovery_error(error, "snapshot open");
                continue;
            }
            Recovery candidate;
            unsigned long sequence = 0;
            file_version_t before{}, after{};
            bool known = private_file(in) && !fversion(in, &before);
            struct stat st{};
            unsigned long sum{};
            bool valid = known && read_record(in, candidate, sequence,
                {directory_->id.inode, token.inode, before.inode}, sum, staging, directory_->id, token) &&
                (staging ? sequence > newest : sequence % 2 == slot) && !fstat(in, &st) &&
                !szpont_lversion(path.c_str(), &after) && same_version(before, after);
            // A malformed sibling is never authorization to replace or delete it.
            if (valid && !staging) slots[slot] = before;
            if (!valid) {
                if (!requested) error = "Invalid recovery snapshot; file kept.";
            }
            else if (sequence > newest) {
                if (staging) stage = before;
                newest_sum = sum;
                newest = sequence;
                latest = std::move(candidate);
                modified = st.st_mtim;
            }
            close(in);
        }
        // Save As can leave the previous path in the older slot. Never
        // claim that slot independently of the current session document.
        normalize_path(latest.document.path);
        if (nano && (newest != 1 || (requested && latest.document.path != requested->path))) { close(lease); continue; }
        if (nano) {
            // Validate before ranking so one bad or unavailable companion
            // never suppresses recovery of the other drafts in this folder.
            RecoveryStore transfer;
            transfer.directory_ = directory_;
            transfer.file_ = base;
            transfer.lease_ = token;
            transfer.fd_ = dup(lease);
            if (transfer.fd_ < 0) { close(lease); continue; }
            bool valid = transfer.read_nano(latest.buffer, latest.line, latest.column, error);
            if (!valid) { close(lease); continue; }
            latest.nano = true;
            // Keep the exact validated companion version for guarded cleanup.
            candidate_nano = transfer.nano_file_;
            emergency = transfer.emergency_;
        }
        const auto &intent = latest.document.unresolved;
        const bool destination = requested && intent && intent->target.path == requested->path;
        const auto *origin = session && requested ? requested->draft_origin.get() : nullptr;
        bool relocated = origin && !intent && latest.document.path == origin->path &&
                         origin->base.matches_snapshot(latest.document);
        if (!newest || (requested && latest.document.path != requested->path && !destination && !relocated)) {
            close(lease);
            continue;
        }
        int match = requested ? match_draft(latest, *requested) : 0;
        if (destination && live_submission(*intent) && same_generation(requested->parent, intent->target.parent) &&
            ((same_version(requested->version, intent->staged) && requested->saved == intent->contents) ||
             (same_version(requested->version, intent->target.version) && requested->saved == intent->target.before))) match = 2;
        // Prefer the workspace's original base over a newer snapshot of a
        // replacement that now happens to occupy the same path.
        if (relocated || (session && session->matches_snapshot(latest.document))) match += 3;
        if (require_identity && !match) {
            close(lease);
            continue;
        }
        auto rank = std::make_tuple(match, modified.tv_sec, modified.tv_nsec,
                                    stage.filesystem ? stage.generation : slots[newest % 2].generation);
        if (fd_ >= 0 && rank <= best) {
            close(lease);
            continue;
        }
        if (fd_ >= 0) close(fd_);
        fd_ = lease;
        file_ = base;
        lease_ = token;
        nano_file_ = candidate_nano;
        emergency_ = emergency;
        slots_[0] = slots[0];
        slots_[1] = slots[1];
        // The previous process may have stopped on either side of rename.
        // Confirm the winner before reusing the other slot, even when the
        // first job after restart submits a newer revision or a discard.
        sequence_ = newest - 1;
        unsigned slot = newest % 2;
        bool published = !stage.filesystem;
        pending_ = Pending{Mutation::Publish, slot, newest, newest_sum, directory_->id, token,
                           published ? file_version_t{} : slots[slot], published ? slots[slot] : stage,
                           published, false, !published};
        item = std::move(latest);
        best = rank;
    }
    closedir(dir);
    if (fd_ < 0) return false;
    // Keep the winning lock through the prompt, but recheck the namespace
    // after scanning the other sessions (including a recovery folder ABA).
    file_version_t selected{};
    auto path = file_ + (!pending_->applied ? ".stage" : pending_->slot ? ".1" : ".0");
    auto epoch = szpont_tree_epoch();
    if (!prepare(error) || szpont_lversion(path.c_str(), &selected) ||
        !same_version(selected, pending_->staged) || epoch != szpont_tree_epoch()) {
        close(fd_);
        fd_ = -1;
        sequence_ = 0;
        pending_.reset();
        return recovery_error(error, "session check", EAGAIN);
    }
    state_ = pending_->applied ? RecoveryState::SyncPending : RecoveryState::Unpublished;
    if (item.nano && !nano_current()) return recovery_error(error, "nano version check", EAGAIN);
    if (nano_emergency()) {
        item.detach();
        return true;
    }
    review_ = item.review;
    if (auto intent = item.document.unresolved) {
        Directory parent(folder(intent->target.path));
        std::string diagnostic;
        item.publication = SzpontEdit::reconcile(parent, *intent, diagnostic);
        // The source of Save As and the current disk image remain independent
        // of the submitted bytes. Only Save may adopt the successor.
        if (requested && requested->path == intent->target.path && item.publication == StoreResult::SyncPending &&
            same_generation(requested->parent, intent->target.parent) && same_version(requested->version, intent->staged) &&
            requested->saved == intent->contents) {
            item.document = *requested;
            item.document.baseline = intent->submitted;
            item.document.unresolved = std::move(intent);
            item.document.recovered = item.document.sync_pending = item.document.publication_barrier = true;
        } else if (intent->target.path != item.document.path || item.publication != StoreResult::NotPublished ||
                   (requested && match_base(item.document, *requested) != 2)) item.detach();
        else item.document.parent_info.capture(parent.fd);
        return true;
    }
    if (item.document.path.empty()) return true;
    if (session && !(item.review && requested && session->matches_snapshot(item.document) &&
                     match_draft(item, *requested))) {
        const auto *origin = requested ? requested->draft_origin.get() : nullptr;
        bool relocated = origin && item.document.path == origin->path && origin->base.matches_snapshot(item.document) &&
                         origin->base.compare(*requested) == DiskChange::Unchanged;
        if (!requested || !requested->version.filesystem || (!relocated && !session->matches_snapshot(item.document)) ||
            session->compare(*requested) != DiskChange::Unchanged || item.document.saved != requested->saved ||
            requested->inspect().change != DiskChange::Unchanged) {
            item.detach();
        } else {
            // Only an exact baseline may inherit live mount tokens after reboot.
            item.document.path = requested->path;
            item.document.draft_origin = requested->draft_origin;
            item.document.identity = requested->identity;
            item.document.parent_info = requested->parent_info;
            item.document.version = requested->version;
            item.document.parent = requested->parent;
        }
        return true;
    }

    // Open already decoded the requested file. A session scan has only
    // the saved path, so obtain an independent, stable disk image here.
    Document loaded;
    if (!requested) {
        loaded.path = item.document.path;
        if (load_file(loaded.path, loaded.saved, loaded.identity, loaded.version, loaded.parent,
                      nullptr, &loaded.parent_info) != FileResult::Ok ||
            !loaded.baseline.decode(loaded.saved, item.document.baseline.encoding)) {
            item.detach();
            return true;
        }
    }
    const auto &disk = requested ? *requested : loaded;
    int match = match_draft(item, disk);
    if (!match || disk.inspect().change != DiskChange::Unchanged) item.detach();
    else {
        item.document.parent_info = disk.parent_info;
        if (match == 2) item.document.identity = disk.identity;
        if (match != 2 || item.review) item.disk = requested ? std::make_unique<Document>(disk)
                                   : std::make_unique<Document>(std::move(loaded));
    }
    return true;
}

bool RecoveryStore::sync_lease(std::string &error) {
    if (barrier_ == LeaseBarrier::Ready) return true;
    state_ = RecoveryState::SyncPending;
    if (barrier_ == LeaseBarrier::File) {
        if (fsync(fd_)) return recovery_error(error, "session sync");
        barrier_ = LeaseBarrier::Folder;
    }
    if (fsync(directory_->fd)) return recovery_error(error, "folder sync");
    barrier_ = LeaseBarrier::Ready;
    return prepare(error);
}

// One mutation per transaction. Neither a syscall result nor an isolated
// ENOENT proves the outcome: observe the whole session at one tree epoch.
bool RecoveryStore::reconcile(std::string &error) {
    auto &p = *pending_;
    const bool publishing = p.action == Mutation::Publish;
    const bool dropping_lease = p.action == Mutation::DropLease;
    const auto target = file_ + (p.slot ? ".1" : ".0");
    const auto stage = file_ + ".stage";
    int failure = 0;
    auto lookup = [](const std::string &path, file_version_t &version) {
        if (!szpont_lversion(path.c_str(), &version)) return true;
        if (errno != ENOENT) return false;
        version = {};
        return true;
    };
    auto conflict = [&]() {
        state_ = RecoveryState::Conflict;
        error = "Recovery session changed. Existing files kept.";
        return false;
    };
    for (;;) {
        state_ = RecoveryState::InspectPending;
        auto epoch = szpont_tree_epoch();
        file_version_t parent{}, folder{}, lease{}, source{}, slot{}, peer{};
        if (fversion(directory_->fd, &parent) || !lookup(directory_->path, folder) ||
            !lookup(file_, lease) || !lookup(stage, source) || !lookup(target, slot) ||
            !lookup(file_ + (p.slot ? ".0" : ".1"), peer))
            return recovery_error(error, "inspection");
        if (epoch != szpont_tree_epoch()) return recovery_error(error, "inspection", EAGAIN);
        if (!same_generation(parent, p.directory) || !same_generation(folder, p.directory) ||
            !directory_->private_folder() || !same_version(peer, slots_[1 - p.slot])) return conflict();

        bool before = same_version(lease, p.lease) && same_version(slot, p.previous) &&
                      same_version(source, p.staged);
        bool after = !source.filesystem && (dropping_lease ? !lease.filesystem : same_version(lease, p.lease)) &&
                     same_version(slot, p.staged);
        if (!after) {
            if (!before || p.applied) return conflict();
            if (p.needs_file_sync) {
                int fd = open(stage.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
                if (fd < 0) return recovery_error(error, "stage open");
                file_version_t current{};
                bool valid = private_file(fd) && !fversion(fd, &current) && same_version(current, p.staged);
                bool synced = valid && !fsync(fd);
                int cause = errno;
                if (close(fd) && synced) { synced = false; cause = errno; }
                if (!valid) return conflict();
                if (!synced) return recovery_error(error, "stage sync", cause);
                p.needs_file_sync = false;
                continue;
            }
            if (failure) {
                state_ = RecoveryState::Unpublished;
                return recovery_error(error, publishing ? "publication" : "removal", failure);
            }
            const auto &from = publishing ? stage : dropping_lease ? file_ : target;
            const auto &approved = publishing ? p.staged : dropping_lease ? p.lease : p.previous;
            if (szpont_publish_sibling(from.c_str(), publishing ? target.c_str() : nullptr, &approved,
                    publishing && p.previous.filesystem ? &p.previous : nullptr, &parent, epoch))
                failure = errno ? errno : EIO;
            else p.applied = true;
            continue;
        }
        p.applied = true;
        if (!p.synced) {
            state_ = RecoveryState::SyncPending;
            if (fsync(directory_->fd)) return recovery_error(error, "folder sync");
            p.synced = true;
            continue; // Revalidate after the barrier, including an absent lease.
        }
        if (dropping_lease) {
            close(fd_);
            fd_ = -1;
            sequence_ = 0;
            retiring_ = false;
        } else {
            slots_[p.slot] = p.staged;
            if (publishing) sequence_ = p.sequence;
        }
        pending_.reset();
        state_ = RecoveryState::Ready;
        return true;
    }
}

bool RecoveryStore::current_intent() const {
    if (!submission_ || !submission_->archived || pending_ || !sequence_ || fd_ < 0 ||
        !directory_->valid() || !directory_->private_folder() || !private_file(fd_)) return false;
    file_version_t lease{}, record{};
    auto slot = sequence_ % 2;
    return !szpont_lversion(file_.c_str(), &lease) && same_version(lease, lease_) &&
           !szpont_lversion((file_ + (slot ? ".1" : ".0")).c_str(), &record) && same_version(record, slots_[slot]);
}

void RecoveryStore::moved(const std::shared_ptr<const Document> &before, const std::shared_ptr<Document> &after) {
    before_move_ = before;
    after_move_ = after;
}

bool RecoveryStore::checkpoint(const Document &doc, const Buffer &buffer, std::string &error) {
    // Typing and display disconnects can enqueue a snapshot before the UI
    // receives Move. Redirect only that exact immutable tab baseline.
    if (after_move_) {
        if (before_move_.lock().get() == &doc) return publish(*after_move_, buffer, error);
        after_move_.reset();
    }
    if (submission_ && !same_version(doc.version, submission_->staged)) {
        Document snapshot = doc;
        snapshot.unresolved = submission_;
        return publish(snapshot, buffer, error);
    }
    return publish(doc, buffer, error);
}

bool RecoveryStore::publish(const Document &doc, const Buffer &buffer, std::string &error) {
    error.clear();
    if (retiring_ && !remove(error)) return false;
    submission_ = doc.unresolved;
    state_ = RecoveryState::InspectPending;
    if (!prepare(error)) return false;
    if (fd_ < 0) {
        if (!SzpontUI::sync_parent_directory(directory_->path)) return recovery_error(error, "home sync");
        fd_ = directory_->temporary(file_, "session-");
        if (fd_ < 0) return recovery_error(error, "session creation");
        lease_ = {};
        slots_[0] = slots_[1] = {};
        if (fversion(fd_, &lease_) || !private_file(fd_) || flock(fd_, LOCK_EX | LOCK_NB)) {
            recovery_error(error, "session lock");
            close(fd_);
            fd_ = -1;
            return false;
        }
        barrier_ = LeaseBarrier::File;
    }
    if (!sync_lease(error)) return false;
    const auto &id = doc.identity;
    // R3 keeps logical text even when CRLF expansion would prevent saving.
    // Include the default even for a document with no remaining line breaks.
    auto text = buffer.metadata();
    // R6 distinguishes the disk interpretation from the unsaved output choice.
    text.insert(text.begin(), char('0' + int(doc.baseline.encoding)));
    text += ':';
    text += buffer.text;
    const bool matching_review = review_ && same_version(review_->versions.base, doc.version) &&
        review_->versions.path == fingerprint(doc.path) && review_->versions.original == fingerprint(doc.saved) &&
        review_->versions.local == fingerprint(std::string_view(text).substr(1));
    if (doc.unresolved && !encode_intent(text, *doc.unresolved, directory_->id, lease_))
        return recovery_error(error, "save intent", EINVAL);
    RecoveryHeader h{{}, sequence_ + 1, doc.path.size(), doc.saved.size(), text.size(), doc.version,
                     id.st_dev, id.st_ino, id.st_mode, id.st_uid, id.st_gid, id.st_nlink, doc.sync_pending};
    std::memcpy(h.magic, recovery_magic, sizeof(h.magic));
    // R5 retains a mandatory sync-only retry even if the recovered buffer
    // already contains edits newer than the published snapshot.
    h.magic[7] = !doc.unresolved ? '7' : doc.unresolved->guarded_parent ? '9' : '8';
    if (matching_review) {
        const auto &parts = review_->parts;
        if (parts.size() > ConflictReview::limit || review_->active >= parts.size())
            return recovery_error(error, "review", EINVAL);
        ReviewHeader header{review_->versions, uint32_t(parts.size()), uint32_t(review_->active), unsigned(h.magic[7])};
        std::string prefix(reinterpret_cast<const char *>(&header), sizeof(header));
        prefix.append(reinterpret_cast<const char *>(parts.data()), parts.size() * sizeof(parts.front()));
        text.insert(0, prefix);
        h.text_size = text.size();
        h.magic[7] = 'A';
    }
    if (doc.publication_barrier) h.sync_pending = 2;
    auto digest = [&](const file_version_t &record) {
        return checksum(h, doc, text, {directory_->id.inode, lease_.inode, record.inode});
    };
    if (pending_) {
        // A coalesced job may already contain a later revision or a new
        // Save As baseline. Finish the old barrier before alternating slots.
        bool same = digest(pending_->staged) == pending_->checksum;
        if (!reconcile(error)) return false;
        if (same) return true;
        h.sequence = sequence_ + 1;
    }
    state_ = RecoveryState::Unpublished;
    if (!h.sequence) return recovery_error(error, "sequence", EOVERFLOW);
    unsigned slot = h.sequence % 2;
    auto stage = file_ + ".stage";
    auto leaf = stage.substr(directory_->path.size() + 1);
    int out = openat(directory_->fd, leaf.c_str(), O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (out < 0) {
        if (errno == EEXIST) state_ = RecoveryState::Conflict;
        return recovery_error(error, "creation");
    }
    file_version_t initial{};
    bool ok = (!fversion(out, &initial) && private_file(out)) || recovery_error(error, "stage check", EACCES);
    auto sum = digest(initial);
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
    if (ok) ok = append(reinterpret_cast<const char *>(&h), sizeof(h)) &&
                 append(reinterpret_cast<const char *>(&doc.parent), sizeof(doc.parent)) &&
                 append(reinterpret_cast<const char *>(&sum), sizeof(sum)) &&
                 append(doc.path.data(), doc.path.size()) && append(doc.saved.data(), doc.saved.size()) &&
                 append(text.data(), text.size());
    file_version_t staged{};
    if (fversion(out, &staged) && ok) ok = recovery_error(error, "stage version");
    if (ok) {
        pending_ = Pending{Mutation::Publish, slot, h.sequence, sum, directory_->id, lease_, slots_[slot], staged};
        if (fsync(out)) ok = recovery_error(error, "file sync");
    }
    if (close(out) && ok) ok = recovery_error(error, "close");
    if (!ok) {
        if (pending_) {
            state_ = RecoveryState::SyncPending;
            pending_->needs_file_sync = true;
        } else if (staged.filesystem) {
            int cause = errno;
            directory_->publish(stage, nullptr, staged, nullptr, &file_, &lease_);
            errno = cause;
        }
        return false;
    }
    return reconcile(error);
}

bool RecoveryStore::remove(std::string &error) {
    error.clear();
    if (!remove_nano(error)) return false;
    if (!sync_lease(error)) return false;
    if (pending_ && !reconcile(error)) return false;
    if (fd_ < 0) return true;
    retiring_ = true;
    // Retire the older slot first, so interruption cannot resurrect stale edits.
    for (unsigned i = 0; i < 2; ++i) {
        unsigned slot = (sequence_ + 1 + i) % 2;
        if (!slots_[slot].filesystem) continue;
        pending_ = Pending{Mutation::DropSlot, slot, sequence_, 0, directory_->id, lease_, slots_[slot], {}};
        if (!reconcile(error)) return false;
    }
    pending_ = Pending{Mutation::DropLease, 0, sequence_, 0, directory_->id, lease_, {}, {}};
    return reconcile(error);
}

namespace {

struct Line {
    std::string_view text;
    char ending;
    bool operator==(const Line &other) const { return text == other.text && ending == other.ending; }
};
using Lines = std::vector<Line>;

bool split_lines(const Buffer &source, Lines &lines) {
    std::string_view rest(source.text);
    while (!rest.empty()) {
        if (lines.size() >= 65536) return false;
        auto end = rest.find('\n');
        auto count = end == rest.npos ? rest.size() : end + 1;
        lines.push_back({rest.substr(0, end), end == rest.npos ? char(0) : source.endings[lines.size()]});
        rest.remove_prefix(count);
    }
    return true;
}
struct Edit {
    size_t start, end, inserted, side;
};

// Find the nearest common line on successive diagonals. Distant anchors
// become one larger replacement, never a silently truncated preview.
bool changes(const Lines &base, const Lines &other, size_t side, std::vector<Edit> &edits) {
    size_t a = 0, b = 0, n = base.size(), m = other.size();
    while (n && m && base[n - 1] == other[m - 1]) { --n; --m; }
    size_t budget = 16 * 1024 * 1024;
    while (a < n || b < m) {
        if (a < n && b < m && base[a] == other[b]) { ++a; ++b; continue; }
        if (a < n && b < m && base[a].text == other[b].text) {
            edits.push_back({a, a + 1, 1, side});
            ++a; ++b;
            continue;
        }
        size_t x = n, y = m;
        for (size_t distance = 1; distance <= 128 && x == n && a < n && b < m; ++distance) {
            for (size_t i = 0; i <= distance && a + i < n; ++i) {
                size_t j = distance - i;
                if (b + j >= m) continue;
                auto cost = 16 + std::min(base[a + i].text.size(), other[b + j].text.size());
                if (cost > budget) return false;
                budget -= cost;
                if (base[a + i].text == other[b + j].text) { x = a + i; y = b + j; break; }
            }
        }
        // Keep adjacent replacements independent if only part of the run
        // overlaps an edit on the other side.
        if (x - a == y - b) {
            for (size_t k = 0; k < x - a; ++k)
                if (!(base[a + k] == other[b + k])) edits.push_back({a + k, a + k + 1, 1, side});
        } else edits.push_back({a, x, y - b, side});
        a = x;
        b = y;
    }
    return true;
}

bool nano_text(Buffer &buffer, std::string_view bytes) {
    // The transport has no BOM. A leading U+FEFF is document content.
    if (!SzpontUI::Utf8::valid(bytes) || bytes.find('\0') != bytes.npos) return false;
    auto next = normalize_lines(bytes, buffer.encoding);
    if (next.text == buffer.text) return true;
    next.preferred = buffer.preferred;
    next.converted = buffer.converted;
    next.endings.assign(next.endings.size(), buffer.preferred);
    if (buffer.endings.find_first_not_of(buffer.preferred) != buffer.endings.npos) {
        Lines before, after;
        std::vector<Edit> edits;
        if (!split_lines(buffer, before) || !split_lines(next, after)) return false;
        for (auto *lines : {&before, &after})
            for (auto &line : *lines) if (line.ending) line.ending = Buffer::lf;
        if (!changes(before, after, 2, edits)) return false;
        // Carry tags across equal lines and paired replacements. Only new
        // lines inherit the preferred separator, just like typed newlines.
        size_t a = 0, b = 0;
        auto copy = [&](size_t count) {
            for (size_t i = 0; i < count; ++i)
                if (a + i < buffer.endings.size() && b + i < next.endings.size())
                    next.endings[b + i] = buffer.endings[a + i];
        };
        for (auto &edit : edits) {
            copy(edit.start - a + std::min(edit.end - edit.start, edit.inserted));
            b += edit.start - a + edit.inserted;
            a = edit.end;
        }
        copy(before.size() - a);
    }
    buffer = std::move(next);
    return true;
}

// The comparison worker owns the decoded lines. Fingerprint their exact
// bytes and separators here, before the temporary views expire.
void prepare_review(FileJob &job, const Lines (&lines)[3]) {
    auto previous = std::move(job.review);
    auto pending = std::find_if(job.fragments.begin(), job.fragments.end(), [](const auto &f) {
        return f.resolution == Resolution::Pending;
    });
    // A recovered replacement still needs an exact disk witness at Merge,
    // even when the last manual conflict just became an automatic edit.
    if (pending == job.fragments.end()) {
        if (!previous || job.fragments.empty() || !job.base->recovered || job.base->same_identity(job.document)) return;
        pending = job.fragments.begin();
    }
    auto next = std::make_shared<ConflictReview>();
    auto &v = next->versions;
    v.base = job.base->version;
    v.disk = job.document.version;
    v.path = fingerprint(job.base->path);
    v.original = fingerprint(job.base->saved);
    v.local = fingerprint(job.buffer.metadata() + ':' + job.buffer.text);
    v.external = fingerprint(job.document.saved);
    next->active = size_t(pending - job.fragments.begin());
    next->parts.reserve(job.fragments.size());
    for (const auto &f : job.fragments) {
        auto &p = next->parts.emplace_back();
        p.choice = f.resolution;
        std::string bytes;
        for (size_t side = 0; side < 3; ++side) {
            p.first[side] = f.first[side];
            p.last[side] = f.last[side];
            const auto &source = side == 0 ? job.base->baseline : side == 1 ? job.buffer : job.document.baseline;
            bytes += char(source.encoding);
            if (!f.source) bytes += source.metadata();
            for (size_t n = f.first[side]; n < f.last[side]; ++n) {
                const auto &line = lines[side][n];
                bytes += std::to_string(line.text.size()) + ':';
                bytes += line.text;
                bytes += line.ending;
            }
            bytes += '\n';
        }
        p.content = fingerprint(bytes);
        // Bind both edges, including empty insertion/deletion ranges. The
        // immutable base defines which flanks exist; a new prefix at BOF
        // or suffix at EOF need not invalidate an otherwise identical hunk.
        std::string context = f.source ? "lines" : "format";
        auto flank = [&](const Line &line) {
            context += std::to_string(line.text.size()) + ':';
            context += line.text;
            context += line.ending;
        };
        if (f.source) for (size_t side = 0; side < 3; ++side) {
            if (f.first[0] && f.first[side]) flank(lines[side][f.first[side] - 1]);
            else context += '<';
            if (f.last[0] < lines[0].size() && f.last[side] < lines[side].size()) flank(lines[side][f.last[side]]);
            else context += '>';
        }
        auto hash = fingerprint(context);
        std::memcpy(p.context.data(), &hash, p.context.size());
        if (p.context == decltype(p.context){}) p.context.front() = 1;
    }
    job.review = next;
    if (!previous) return;
    const auto &old = previous->versions;
    if (old.path != v.path || old.original != v.original || old.local != v.local ||
        !same_version(old.base, v.base) || !same_generation(old.disk, v.disk)) return;
    const bool exact = same_version(old.disk, v.disk) && old.external == v.external;
    // Only the disk coordinates may slide. Count contextual keys on both
    // sides before applying any choice, including still-unresolved twins.
    using Part = ConflictReview::Part;
    auto key = [](const Part &p) { return std::make_pair(p.content, p.context); };
    std::map<decltype(key(Part{})), size_t> counts;
    auto anchor = [](const Part &p) { return std::make_tuple(p.first[0], p.first[1], p.content); };
    std::map<decltype(anchor(Part{})), size_t> positions;
    for (size_t i = 0; i < previous->parts.size(); ++i) {
        const auto &p = previous->parts[i];
        ++counts[key(p)];
        if (!positions.emplace(anchor(p), i).second) positions[anchor(p)] = ConflictReview::limit;
    }
    for (const auto &p : next->parts) ++counts[key(p)];
    std::optional<size_t> active, first_pending;
    for (size_t i = 0; i < next->parts.size(); ++i) {
        auto &p = next->parts[i];
        auto it = positions.find(anchor(p));
        if (it != positions.end() && it->second < previous->parts.size()) {
            const auto &saved = previous->parts[it->second];
            bool matches = exact ? p.first[2] == saved.first[2] && p.last[2] == saved.last[2]
                                 : p.context == saved.context && counts[key(p)] == 2 &&
                                   p.last[2] - p.first[2] == saved.last[2] - saved.first[2];
            if (matches && p.last[0] == saved.last[0] && p.last[1] == saved.last[1]) {
                if (it->second == previous->active) active = i;
                if (p.choice == Resolution::Pending && (saved.choice == Resolution::Local ||
                    saved.choice == Resolution::Disk || (saved.choice == Resolution::Both && job.fragments[i].source))) {
                    job.fragments[i].resolution = p.choice = saved.choice;
                    ++job.restored_choices;
                }
            }
        }
        if (!first_pending && p.choice == Resolution::Pending) first_pending = i;
    }
    next->active = active.value_or(first_pending.value_or(0));
}

// Trim only whole code points. Ambiguous overlapping spans stay manual,
// including two different insertions at the same gap.
std::optional<std::string> merge_line(std::string_view base, std::string_view local, std::string_view nano) {
    struct Span { size_t first, last; std::string_view replacement; };
    auto span = [base](std::string_view text) {
        size_t first = 0, end = base.size(), stop = text.size();
        while (first < end && first < stop && base[first] == text[first]) ++first;
        while (first && first < end && (base[first] & 0xc0) == 0x80) --first;
        while (end > first && stop > first && base[end - 1] == text[stop - 1]) { --end; --stop; }
        while (end < base.size() && (base[end] & 0xc0) == 0x80) { ++end; ++stop; }
        return Span{first, end, text.substr(first, stop - first)};
    };
    auto a = span(local), b = span(nano);
    if (std::tie(b.first, b.last) < std::tie(a.first, a.last)) std::swap(a, b);
    if (a.last > b.first || (a.first == b.first && a.last == b.last)) return {};
    std::string out(base.substr(0, a.first));
    out.append(a.replacement).append(base.substr(a.last, b.first - a.last));
    out.append(b.replacement).append(base.substr(b.last));
    return out;
}

bool prepare_clipboard(FileJob &job) {
    auto &bytes = job.document.saved;
    if (bytes.size() > SzpontUI::max_text_bytes) {
        job.error = "Clipboard text exceeds the 2 MiB editor limit.";
        return false;
    }
    if (bytes.find('\0') != bytes.npos || !SzpontUI::Utf8::valid(bytes)) {
        job.error = "Clipboard does not contain valid UTF-8 text.";
        return false;
    }
    // Clipboard text is already decoded: U+FEFF is content, not a file signature.
    job.document.baseline = normalize_lines(bytes);
    std::string{}.swap(bytes);
    if (job.clipboard_scope == ClipboardScope::Selection) {
        const auto [first, last] = std::minmax(job.anchor, job.cursor);
        if (first == last || last > job.buffer.text.size()) {
            job.error = "Document changed or closed. Compare again (Shift+F7).";
            return false;
        }
        job.selection_target = std::make_unique<Buffer>(std::move(job.buffer));
        const auto &full = *job.selection_target;
        const size_t line = std::count(full.text.begin(), full.text.begin() + first, '\n');
        job.buffer.text = full.text.substr(first, last - first);
        job.buffer.endings = full.endings.substr(line, std::count(job.buffer.text.begin(), job.buffer.text.end(), '\n'));
        job.buffer.preferred = full.preferred;
        job.buffer.encoding = full.encoding;
        job.buffer.converted = full.converted;
    }
    return true;
}

bool compare_text(FileJob &job) {
    Lines lines[3];
    const bool pair = job.op == Operation::CompareDocument && !job.nano_base;
    const Buffer *sources[] = {job.nano_base ? job.nano_base.get() : &job.base->baseline, &job.buffer, &job.document.baseline};
    const char *labels[] = {job.nano_base ? "Before nano" : "Base", pair ? "Target" : "Local",
                            job.nano_base ? "nano" : pair ? "Source" : "Disk"};
    for (size_t side = pair ? 1 : 0; side < 3; ++side) {
        if (!split_lines(*sources[side], lines[side])) return false;
    }
    auto format_changed = [&](const Buffer &other) {
        const auto &base = *sources[0];
        return base.encoding != other.encoding || base.preferred != other.preferred ||
               (base.endings != other.endings && (base.endings.size() == other.endings.size() ||
                base.endings.find_first_not_of(base.preferred) != std::string::npos ||
                other.endings.find_first_not_of(other.preferred) != std::string::npos));
    };
    if (job.version_preview || (!pair && (format_changed(*sources[1]) || format_changed(*sources[2])))) {
        auto &fragment = job.fragments.emplace_back();
        fragment.title = "Encoding and line endings";
        if (!pair && sources[1]->encoding != sources[0]->encoding && sources[2]->encoding != sources[0]->encoding &&
            sources[1]->encoding != sources[2]->encoding) {
            fragment.title = "Encoding conflict: choose Local or Disk";
            fragment.resolution = Resolution::Pending;
        }
        const size_t first = pair ? 1 : 0;
        for (size_t side = first; side < 3; ++side) {
            auto &source = *sources[side];
            fragment.rows.push_back(msg_id(labels[side]) + " @ " + source.format());
            std::string row = "  ";
            for (char tag : {Buffer::lf, Buffer::crlf, Buffer::cr})
                row += std::string(ending_name(tag)) + ": " +
                       std::to_string(std::count(source.endings.begin(), source.endings.end(), tag)) + "  ";
            fragment.rows.push_back(std::move(row));
            if (side != first && source.endings != sources[first]->endings) {
                auto &base = sources[first]->endings;
                size_t n = 0;
                while (n < std::min(base.size(), source.endings.size()) && base[n] == source.endings[n]) ++n;
                fragment.rows.push_back(msg_id("  First difference at line ") + std::to_string(n + 1) + ": " +
                    (n < base.size() ? ending_name(base[n]) : "EOF") + " → " +
                    (n < source.endings.size() ? ending_name(source.endings[n]) : "EOF"));
            }
        }
    }
    std::vector<Edit> edits;
    if (pair) {
        // Transfers adapt to target separators; version previews show exact breaks.
        if (job.version_preview) {
            if (!changes(lines[1], lines[2], 2, edits)) return false;
        } else {
            Lines target = lines[1], source = lines[2];
            for (auto *side : {&target, &source})
                for (auto &line : *side) if (line.ending) line.ending = Buffer::lf;
            if (!changes(target, source, 2, edits)) return false;
        }
    } else if (!changes(lines[0], lines[1], 1, edits) || !changes(lines[0], lines[2], 2, edits)) return false;
    std::sort(edits.begin(), edits.end(), [](const Edit &a, const Edit &b) {
        return std::tie(a.start, a.end) < std::tie(b.start, b.end);
    });

    // Union overlapping base intervals, advancing each side independently
    // so earlier insertions/deletions don't shift subsequent fragments.
    size_t cursor[3]{}, rows = 0;
    for (size_t i = 0; i < edits.size();) {
        size_t start = edits[i].start, end = start;
        size_t added[3]{}, removed[3]{};
        bool changed[3]{};
        // An insertion at a replacement boundary precedes/follows it. Only
        // two insertions at the same position compete for the same gap.
        size_t group = i;
        while (i < edits.size() && (i == group || edits[i].start < end ||
               (end == start && edits[i].start == start && edits[i].end == start))) {
            auto &e = edits[i++];
            end = std::max(end, e.end);
            added[e.side] += e.inserted;
            removed[e.side] += e.end - e.start;
            changed[e.side] = true;
        }
        if (job.fragments.size() >= ConflictReview::limit) return false;
        auto &fragment = job.fragments.emplace_back();
        fragment.source = changed[1] ? 1 : 2;
        fragment.title = changed[1] ? (changed[2] ? "Local + external" : "Local only") : "External only";
        if (pair) fragment.title = start == end ? "Insert" : !added[2] ? "Delete" : "Replace";
        if (job.nano_base && changed[2]) fragment.title = changed[1] ? "Local + nano" : "nano only";
        size_t gap = start - cursor[0];
        for (size_t side = 0; side < 3; ++side) {
            cursor[side] += gap;
            size_t count = end - start - removed[side] + added[side];
            fragment.first[side] = cursor[side];
            fragment.last[side] = cursor[side] + count;
            if (pair && !side) { cursor[side] += count; continue; }
            fragment.rows.push_back(msg_id(labels[side]) + " @ " + std::to_string(cursor[side] + 1) +
                                    (count ? "" : msg_id(" (empty)")));
            for (size_t k = 0; k < count; ++k) {
                auto entry = lines[side][cursor[side]++];
                auto line = entry.text;
                std::string row = "  ";
                size_t columns = 0;
                for (size_t p = 0; p < line.size();) {
                    if (columns == 40) {
                        if (rows + fragment.rows.size() >= 32768) return false;
                        fragment.rows.push_back(std::move(row));
                        row = "↪ ";
                        columns = 0;
                    }
                    auto next = SzpontUI::Utf8::next(line, p);
                    unsigned char c = line[p];
                    if (c < 32) row += SzpontUI::Utf8::encode(0x2400 + c);
                    else row.append(line.substr(p, next - p));
                    ++columns;
                    p = next;
                }
                row += entry.ending ? std::string("  [") + ending_name(entry.ending) + "]" : "  [EOF]";
                fragment.rows.push_back(std::move(row));
                if (rows + fragment.rows.size() > 32768) return false;
            }
        }
        rows += fragment.rows.size();
        if (!changed[1] || !changed[2]) continue;
        auto first = fragment.first;
        if (std::equal(lines[1].begin() + first[1], lines[1].begin() + cursor[1],
                       lines[2].begin() + first[2], lines[2].begin() + cursor[2])) {
            fragment.title = "Identical changes";
            continue;
        }
        if (end == start + 1 && cursor[1] == first[1] + 1 && cursor[2] == first[2] + 1) {
            auto &base = lines[0][start], &local = lines[1][first[1]], &disk = lines[2][first[2]];
            if ((local.text == base.text || disk.text == base.text || local.text == disk.text) &&
                (local.ending == base.ending || disk.ending == base.ending || local.ending == disk.ending)) {
                fragment.source = local.text == base.text ? 2 : 1;
                fragment.ending = local.ending == base.ending ? disk.ending : local.ending;
                continue;
            }
            if (job.nano_base && (local.ending == base.ending || disk.ending == base.ending || local.ending == disk.ending)) {
                fragment.merged_line = merge_line(base.text, local.text, disk.text);
                if (fragment.merged_line) {
                    fragment.ending = local.ending == base.ending ? disk.ending : local.ending;
                    continue;
                }
            }
        }
        fragment.title = "Conflict";
        fragment.resolution = Resolution::Pending;
    }
    // Disk review fingerprints and choices belong only to the original file.
    if (!pair && !job.nano_base) prepare_review(job, lines);
    return true;
}

bool transfer(FileJob &job) {
    Lines target, source;
    if (!split_lines(job.buffer, target) || !split_lines(job.document.baseline, source)) return false;
    Buffer out;
    out.encoding = job.buffer.encoding;
    out.preferred = job.buffer.preferred;
    out.converted = job.buffer.converted;
    auto append = [&](const Line &line, char separator) {
        if (!out.text.empty() && out.text.back() != '\n') {
            out.text += '\n';
            out.endings += out.preferred;
        }
        out.text.append(line.text);
        if (line.ending) {
            out.text += '\n';
            out.endings += separator;
        }
    };
    size_t cursor = 0;
    auto keep_until = [&](size_t end) {
        for (; cursor < end; ++cursor) append(target[cursor], target[cursor].ending);
    };
    for (const auto &f : job.fragments) {
        if (!f.selected) continue;
        if (!job.start_line) job.start_line = f.first[1] + 1;
        keep_until(f.first[1]);
        // Retain mixed separators on corresponding target lines. Only new
        // breaks inherit the target default, never the source's format.
        for (size_t i = f.first[2]; i < f.last[2]; ++i) {
            size_t local = f.first[1] + (i - f.first[2]);
            append(source[i], local < f.last[1] && target[local].ending ? target[local].ending : out.preferred);
        }
        cursor = f.last[1];
    }
    keep_until(target.size());
    if (!job.start_line) return false;
    // A partial line is not a standalone file. Validate the complete splice
    // below, including its original encoding, BOM and surrounding text.
    if (job.clipboard_scope == ClipboardScope::Document) {
        std::string bytes;
        if (!out.serialize(bytes, job.error)) return false;
    } else if (!job.selection_target && !out.valid_edit(job.error)) return false;
    job.buffer = std::move(out);
    return true;
}

bool assemble(FileJob &job) {
    const auto &base = job.nano_base ? *job.nano_base : job.base->baseline;
    const auto &local = job.buffer, &disk = job.nano_base ? job.document.baseline : job.reviewed->baseline;
    Lines lines[3];
    if (!split_lines(base, lines[0]) || !split_lines(local, lines[1]) || !split_lines(disk, lines[2])) return false;
    Buffer out;
    out.encoding = local.encoding == base.encoding ? disk.encoding : local.encoding;
    out.preferred = local.converted || local.preferred != base.preferred ? local.preferred : disk.preferred;
    out.converted = local.converted;
    auto append = [&](size_t side, size_t begin, size_t end, std::optional<char> override_tag = {}) {
        for (size_t i = begin; i < end; ++i) {
            // Both sides may supply an unterminated last line. Separate them
            // only when there is actually another line to append.
            if (!out.text.empty() && out.text.back() != '\n') {
                out.text += '\n';
                out.endings += out.preferred;
            }
            auto &line = lines[side][i];
            out.text.append(line.text);
            if (char tag = override_tag.value_or(line.ending)) {
                out.text += '\n';
                out.endings += tag;
            }
        }
    };
    size_t cursor = 0;
    for (const auto &f : job.fragments) {
        if (!f.source) {
            if (f.resolution == Resolution::Pending || f.resolution == Resolution::Both) return false;
            if (f.resolution == Resolution::Disk) out.encoding = disk.encoding;
            continue;
        }
        append(0, cursor, f.first[0]);
        cursor = f.last[0];
        switch (f.resolution) {
        case Resolution::Pending: return false;
        case Resolution::Automatic:
            if (f.merged_line) lines[1][f.first[1]].text = *f.merged_line;
            append(f.source, f.first[f.source], f.last[f.source], f.ending);
            break;
        case Resolution::Local: append(1, f.first[1], f.last[1]); break;
        case Resolution::Disk: append(2, f.first[2], f.last[2]); break;
        case Resolution::Both:
            append(1, f.first[1], f.last[1]);
            append(2, f.first[2], f.last[2]);
            break;
        }
    }
    append(0, cursor, lines[0].size());
    if (!out.valid_edit(job.error)) return false;
    job.buffer = std::move(out);
    return true;
}

} // namespace

Inspection Document::follow_move(const Document &source, const file_version_t &destination_parent,
                                 const SzpontUI::FilePicker::OpenFile *picked, std::string &error) {
    auto read_candidate = [&] {
        if (!source.preview) return load_file(path, saved, identity, version, parent, picked, &parent_info);
        // Even a truncated or unrelated candidate must not become an edit buffer.
        Directory dir(folder(path));
        int fd;
        auto result = open_bound_snapshot(dir, path, fd, identity, version, parent, picked, &parent_info);
        if (result == FileResult::Ok) close(fd);
        return result;
    };
    if (!valid_name(path) || !destination_parent.filesystem || read_candidate() != FileResult::Ok ||
        !same_generation(parent, destination_parent) || !S_ISDIR(parent_info.identity.st_mode)) {
        error = "File or destination folder changed. Locate the file again.";
        return {DiskChange::Unavailable};
    }
    if (!same_identity(source)) {
        error = "Different file or volume. Original buffer kept.";
        return {DiskChange::Replaced, version};
    }
    // A second hard link is not a move. A new occupant of the old name
    // is harmless: neither the lookup nor the rebind writes to that path.
    file_version_t old{};
    if (szpont_lversion(source.path.c_str(), &old) ? errno != ENOENT : same_generation(old, version)) {
        error = "Original file still present or unavailable. Move not verified.";
        return {DiskChange::Unavailable};
    }
    if (inspect().change != DiskChange::Unchanged) {
        error = "File changed during verification. Locate it again.";
        return {DiskChange::Unavailable};
    }
    // A preview has no full byte snapshot. Its sparse offsets and decoded
    // page are valid only for the original version, even for same-size writes.
    Inspection change;
    const bool contents_changed = source.preview
        ? !same_version(version, source.version) || identity.st_size != source.identity.st_size
        : saved != source.saved;
    if (contents_changed || !same_metadata(identity, source.identity)) {
        change = {contents_changed ? DiskChange::Contents : DiskChange::Metadata, version};
        saved = source.saved;
        identity = source.identity;
        version = source.version;
    }
    preview = source.preview;
    baseline = source.baseline;
    recovered = source.recovered;
    sync_pending = source.sync_pending;
    publication_barrier = source.publication_barrier;
    unresolved = source.unresolved;
    draft_origin = source.draft_origin;
    return change;
}

// Show the first non-ASCII passage rather than an identical ASCII header.
static std::string text_sample(const std::string &text) {
    auto it = std::find_if(text.begin(), text.end(), [](unsigned char c) { return c >= 128; });
    size_t start = it == text.end() ? 0 : size_t(it - text.begin());
    start = start > 6 ? start - 6 : 0;
    std::string preview = start ? "…" : "";
    for (size_t i = start, count = 0; i < text.size(); ++i) {
        unsigned char c = text[i];
        if ((c & 0xc0) != 0x80 && ++count > 28) { preview += "…"; break; }
        preview += c < 32 || c == 127 ? ' ' : char(c);
    }
    return preview.empty() ? msg_id("(empty)") : preview;
}

static std::string sample(std::string_view bytes, Encoding encoding) {
    Buffer decoded;
    return decoded.decode(bytes, encoding) ? text_sample(decoded.text) : std::string{};
}

// Validate the complete output, including the retained parts of the target.
// Only the splice and its two separator slices go into TextArea history.
static void prepare_insertion(FileJob &job, Buffer &source) {
    auto &target = job.buffer;
    const auto first = std::min(job.anchor, job.cursor), last = std::max(job.anchor, job.cursor);
    if (last > target.text.size() || source.text.size() > SzpontUI::max_text_bytes ||
        target.text.size() - (last - first) > SzpontUI::max_text_bytes - source.text.size()) {
        job.error = "Insertion would exceed the 2 MiB editor limit.";
        return;
    }
    const auto begin = target.text.begin() + first, end = target.text.begin() + last;
    size_t line = std::count(target.text.begin(), begin, '\n');
    size_t removed = std::count(begin, end, '\n');
    auto &edit = job.insertion.replacement;
    edit.metadata.before = target.endings.substr(line, removed);
    if (edit.metadata.before == source.endings && target.text.compare(first, last - first, source.text) == 0) {
        job.error = "Selection already matches the file. No changes made.";
        return;
    }
    target.text.replace(first, last - first, source.text);
    target.endings.replace(line, removed, source.endings);
    std::string bytes;
    bool unsupported;
    if (!target.serialize(bytes, job.error, &unsupported)) {
        if (unsupported) job.error = message_part(job.error) + msg_id(" Switch the target to UTF-8 and retry.");
        return;
    }
    job.insertion.ranges.push_back({uint32_t(first), uint32_t(last)});
    edit.text = std::move(source.text);
    edit.lengths.push_back(uint32_t(edit.text.size()));
    edit.metadata.after = std::move(source.endings);
    target = {};
}

static void discard_stage(const char *name, const ProfileWrite &profile) {
    if (!profile.staged.filesystem || profile.published.filesystem) return;
    with_profile_lock(name, [&](const Directory &dir, const file_version_t &lease) {
        auto lock = dir.path + "/" + name + ".lock";
        if (!same_generation(dir.id, profile.folder) || !same_version(profile.owner, lease)) return false;
        ProfileWrite checked = profile;
        return inspect_profile(dir, dir.path + "/" + name, lease, checked) &&
               checked.state == RecoveryState::Unpublished && forget_intent(dir, name, checked) &&
               dir.publish(profile.temporary, nullptr, profile.staged, nullptr, &lock, &lease);
    }, false);
}

static void discard_publication(const Publication &pending) {
    Directory dir(folder(pending.target.path));
    std::string diagnostic;
    if (reconcile(dir, pending, diagnostic) != StoreResult::NotPublished) return;
    if (dir.publish(pending.temporary, nullptr, pending.staged)) fsync(dir.fd);
    if (pending.archive) discard_stage("versions", *pending.archive);
}

namespace {
constexpr size_t page_bytes = 32768;
constexpr auto stale_preview = "Source changed or unavailable. Reload (Ctrl+R) to read it again.";

// grep names the endian order even for unsigned UTF-16. Reject a
// contradictory signature rather than silently switching interpretation.
static bool match_encoding(std::string_view bytes, Encoding &input) {
    if (single_byte(input)) return true;
    if (Utf16::has_bom(bytes))
        return input == (bytes.front() == '\xff' ? Encoding::Utf16LE : Encoding::Utf16BE);
    if (input == Encoding::Utf16LE) input = Encoding::Utf16RawLE;
    if (input == Encoding::Utf16BE) input = Encoding::Utf16RawBE;
    return true;
}

struct PageReader {
    Document &doc;
    Preview &pages;
    size_t size;
    int fd{-1};

    explicit PageReader(Document &d) : doc(d), pages(*d.preview), size(d.identity.st_size) {
        struct stat st{};
        file_version_t version{};
        int opened;
        if (open_snapshot(doc.path, opened, st, version) == FileResult::Ok) {
            if (same_file(st, doc.identity) && same_version(version, doc.version) && st.st_size == doc.identity.st_size)
                fd = opened;
            else close(opened);
        }
    }
    ~PageReader() { if (fd >= 0) close(fd); }

    bool valid() const {
        file_version_t now{};
        return fd >= 0 && !fversion(fd, &now) && same_version(doc.version, now) &&
               attached(folder(doc.path), doc.parent) && !szpont_lversion(doc.path.c_str(), &now) &&
               same_version(doc.version, now);
    }

    // Read past the nominal cut only to complete a code point or CRLF.
    bool read(PageMark from, Buffer &out, PageMark &next, std::string &error, FileJob *opening = nullptr) {
        if (!valid()) { error = stale_preview; return false; }
        std::string bytes(std::min(page_bytes + 4, size - from.offset), '\0');
        for (size_t done = 0; done < bytes.size();) {
            auto n = pread(fd, bytes.data() + done, bytes.size() - done, from.offset + done);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = stale_preview; return false; }
            done += n;
        }
        if (!valid()) { error = stale_preview; return false; }
        auto encoding = doc.baseline.encoding;
        if (!from.offset && opening && opening->verified_position && !match_encoding(bytes, encoding)) {
            error = "Encoding differs from the reviewed match.";
            return false;
        }
        if (!from.offset && !single_byte(encoding) && !raw_utf16(encoding) && Utf16::has_bom(bytes))
            encoding = bytes[0] == '\xff' ? Encoding::Utf16LE : Encoding::Utf16BE;
        const bool wide = raw_utf16(encoding) || encoding == Encoding::Utf16LE || encoding == Encoding::Utf16BE;
        const size_t step = wide ? 2 : 1;
        auto unit = [&](size_t i) -> unsigned {
            auto a = static_cast<unsigned char>(bytes[i]);
            if (!wide) return a;
            auto b = static_cast<unsigned char>(bytes[i+1]);
            return little_utf16(encoding) ? a + 256*b : b + 256*a;
        };
        size_t cut = bytes.size();
        if (cut > page_bytes + 3) {
            cut = page_bytes;
            // Prefer complete lines, but a single huge line must still make progress.
            for (size_t i = cut; i > page_bytes * 3 / 4; i -= step) {
                if (unit(i-step) == '\n' || unit(i-step) == '\r') { cut = i; break; }
            }
            if (unit(cut-step) == '\r' && unit(cut) == '\n') cut += step;
            else if (wide && (unit(cut-2) & 0xfc00) == 0xd800) cut += 2;
            else if (!wide && !single_byte(encoding))
                while (cut < bytes.size() && SzpontUI::Utf8::continuation(bytes[cut])) ++cut;
            bytes.resize(cut);
        }
        if (from.offset && wide && !raw_utf16(encoding)) bytes.insert(0, little_utf16(encoding) ? "\xff\xfe" : "\xfe\xff");
        bool ok;
        if (from.offset && !wide && !single_byte(encoding)) {
            ok = SzpontUI::Utf8::valid(bytes);
            if (ok) out = normalize_lines(bytes, encoding); // Interior U+FEFF is content.
        } else ok = out.decode(bytes, encoding);
        if (opening && (opening->preview_encoding || (!ok && !opening->interpretation))) {
            opening->windows_preview = sample(bytes, Encoding::Windows1250);
            opening->iso_preview = sample(bytes, Encoding::Iso88592);
            opening->preview_encoding = !opening->windows_preview.empty() || !opening->iso_preview.empty();
            if (opening->preview_encoding) return false;
        }
        if (!ok) { error = "Invalid text in preview. Check the encoding (Format → Reopen as…)."; return false; }
        next = {from.offset + cut, from.line + out.endings.size(), out.endings.empty() ? from.column : 0,
                from.logical + out.text.size(), from.number + 1};
        for (size_t i = out.text.rfind('\n') + 1; i < out.text.size(); i = SzpontUI::Utf8::next_grapheme(out.text, i))
            next.column += out.text[i] == '\t' ? 4 - next.column % 4 : 1;
        if (next.offset < size && next.number > pages.index.back().number && !(next.number % pages.stride)) {
            pages.index.push_back(next);
            if (pages.index.size() >= 4096) {
                pages.stride *= 2;
                for (size_t i = 1; i < 2048; ++i) pages.index[i] = pages.index[2*i];
                pages.index.resize(2048);
            }
        }
        return true;
    }
};

PreviewPosition position(const PageMark &mark) { return {mark.line, mark.column}; }

// Snap a column inside a tab to its leading edge, just like Go to.
size_t page_offset(const PageMark &at, std::string_view text, PreviewPosition target) {
    auto [line, column] = position(at);
    for (size_t i = 0; i <= text.size() && line <= target.first;) {
        if (line == target.first && column == target.second) return i;
        if (i == text.size()) break;
        if (text[i] == '\n') { ++line; column = 0; }
        else {
            column += text[i] == '\t' ? 4 - column % 4 : 1;
            if (line == target.first && column > target.second) return i;
        }
        i = SzpontUI::Utf8::next_grapheme(text, i);
    }
    return text.npos;
}

void trim_page(Buffer &page, size_t first, size_t last) {
    page.text.resize(last);
    page.endings.resize(std::count(page.text.begin(), page.text.end(), '\n'));
    page.endings.erase(0, std::count(page.text.begin(), page.text.begin() + first, '\n'));
    page.text.erase(0, first);
}

// Logical offsets count normalized UTF-8 bytes, even for a selection spanning
// several pages of UTF-16. Only the worker's private sparse index can grow.
void edit_range(FileJob &job) {
    const size_t first = job.anchor, end = job.cursor;
    if (end <= first || end - first > SzpontUI::max_text_bytes) {
        job.error = "Select a non-empty range up to 2 MiB, or use Export.";
        return;
    }
    Document source = *job.base;
    PageReader reader(source);
    auto at = reader.pages.first;
    if (at.logical > first) at = {};
    for (const auto &mark : reader.pages.index) {
        if (mark.logical > first) break;
        if (mark.logical > at.logical) at = mark;
    }
    auto &out = job.buffer;
    out.encoding = source.baseline.encoding;
    out.preferred = source.baseline.preferred;
    out.text.reserve(end - first);
    while (at.logical < end) {
        if (job.cancelled->load()) return;
        if (at.offset >= reader.size) { job.error = stale_preview; return; }
        Buffer page;
        PageMark next;
        if (!reader.read(at, page, next, job.error)) return;
        if (next.logical > first) {
            trim_page(page, std::max(first, at.logical) - at.logical, std::min(end, next.logical) - at.logical);
            out.text += page.text;
            out.endings += page.endings;
        }
        at = next;
    }
    prefer_common_ending(out);
    // Preserve a literal interior U+FEFF if it becomes the first character.
    if (out.encoding == Encoding::Utf8 && out.text.compare(0, 3, "\xef\xbb\xbf") == 0)
        out.encoding = Encoding::Utf8Bom;
    if (!out.valid_edit(job.error)) return;
    if (!reader.valid() || source.inspect().change != DiskChange::Unchanged) job.error = stale_preview;
}

// Count, publish and verify with identical clipping, BOM and encoding rules.
enum class RangePass { Measure, Write, Verify };
bool stream_range(PageReader &reader, RangeExport &range, int fd, RangePass pass,
                  size_t &total, std::string &error) {
    const bool verify = pass == RangePass::Verify;
    PageMark at;
    for (const auto &mark : reader.pages.index) {
        if (position(mark) > range.first) break;
        at = mark;
    }
    total = 0;
    range.scanned = at.offset;
    range.bytes = 0;
    range.verifying = verify;
    while (at.offset < reader.size) {
        if (range.state == RangeExport::Cancelled) { error = "Export cancelled."; return false; }
        Buffer page;
        PageMark next;
        if (!reader.read(at, page, next, error)) return false;
        range.scanned = next.offset;
        if (position(next) > range.first) {
            bool final = position(next) >= range.end;
            size_t first = position(at) < range.first ? page_offset(at, page.text, range.first) : 0;
            size_t last = final ? page_offset(at, page.text, range.end) : page.text.size();
            if (first == page.text.npos || last == page.text.npos || first > last) break;
            trim_page(page, first, last);
            if (range.utf8) page.encoding = Encoding::Utf8;
            if (!total && page.encoding == Encoding::Utf8 && page.text.compare(0, 3, "\xef\xbb\xbf") == 0)
                page.encoding = Encoding::Utf8Bom;
            std::string bytes;
            if (!page.text.empty() && !page.serialize(bytes, error, nullptr, total != 0)) return false;
            if (pass == RangePass::Measure) total += bytes.size();
            else for (size_t done = 0; done < bytes.size();) {
                char check[8192];
                size_t left = bytes.size() - done;
                auto n = verify ? pread(fd, check, std::min(left, sizeof(check)), total) :
                                  write(fd, bytes.data() + done, left);
                if (n < 0 && errno == EINTR) continue;
                if (n <= 0) return report_save_error(n ? errno : EIO, verify ? "Verification failed" : "Export failed", error);
                if (verify && std::memcmp(check, bytes.data() + done, n)) {
                    error = "Export verification failed. Destination kept.";
                    return false;
                }
                done += n;
                total += n;
            }
            range.bytes = total;
            if (final && total) return true;
            if (final) break;
        }
        at = next;
    }
    error = "Empty range or line/column outside the document.";
    return false;
}

StoreResult publish_export(FileJob &job, ExportProgress &progress, const Directory &dir,
                           const std::string &temporary, const file_version_t &staged,
                           const file_version_t &parent, unsigned long epoch);

StoreResult export_range(FileJob &job) {
    auto &error = job.error;
    auto &range = *job.range;
    const auto &target = *job.selection;
    const auto &path = target.path;
    Directory dir(folder(path));
    struct stat original{};
    if (range.state == RangeExport::Cancelled) {
        error = "Export cancelled.";
        return StoreResult::NotPublished;
    }
    if (!dir.valid() || !same_generation(dir.id, target.parent) || path == job.base->path || target.conflict()) {
        error = "Destination changed or protected. Choose another file.";
        return StoreResult::Conflict;
    }
    if (target.version && (same_generation(*target.version, job.base->version) ||
        lstat(path.c_str(), &original) || !S_ISREG(original.st_mode) || same_file(original, job.base->identity) ||
        replacement_conflict(original) != Conflict::None || access(path.c_str(), W_OK) || target.conflict())) {
        error = "Destination changed or protected. Choose another file.";
        return StoreResult::Conflict;
    }
    job.document = *job.base;
    PageReader reader(job.document);
    if (!reader.valid() || job.base->inspect().change != DiskChange::Unchanged) {
        error = stale_preview;
        return StoreResult::Conflict;
    }
    if (!job.approved_bytes) {
        error = "Measure the range again before exporting.";
        return StoreResult::Rejected;
    }
    if (int code = staging_error(dir, *job.approved_bytes)) {
        report_save_error(code, "Cannot stage export", error);
        return StoreResult::Rejected;
    }
    std::string temporary;
    int fd = dir.temporary(temporary, ".szpontedit-");
    if (fd < 0) {
        report_save_error(errno, "Export creation failed", error);
        return StoreResult::Rejected;
    }
    file_version_t parent{}, source_parent{}, staged{};
    const auto source_folder = folder(job.base->path);
    auto prepare = [&]() {
        if (fversion(dir.fd, &parent) || !dir.valid() || szpont_lversion(source_folder.c_str(), &source_parent) ||
            !same_generation(source_parent, job.base->parent) || target.conflict()) {
            error = "Source or destination folder changed.";
            return false;
        }
        size_t written, verified;
        if (!stream_range(reader, range, fd, RangePass::Write, written, error)) return false;
        struct stat st{};
        if (target.version) {
            if (fstat(fd, &st) || !same_ownership(st, original) || st.st_nlink != 1) {
                error = "Cannot preserve ownership. Export to a new file.";
                return false;
            }
            if (fchmod(fd, original.st_mode & 0777))
                return report_save_error(errno, "Setting permissions failed", error);
        }
        if (fsync(fd) || fversion(fd, &staged) || fstat(fd, &st))
            return report_save_error(errno, "Export sync failed", error);
        if (st.st_nlink != 1 || size_t(st.st_size) != written ||
            (target.version && !same_metadata(st, original))) {
            error = "Export size, ownership or permissions changed. Destination kept.";
            return false;
        }
        if (!stream_range(reader, range, fd, RangePass::Verify, verified, error)) return false;
        if (written != verified || written != *job.approved_bytes) { error = "Export size mismatch."; return false; }
        return true;
    };
    bool ok = prepare();
    if (!ok) fversion(fd, &staged);
    if (close(fd) && ok) ok = report_save_error(errno, "Export close failed", error);
    auto discard = [&]() {
        if (staged.filesystem) dir.publish(temporary, nullptr, staged);
        return StoreResult::NotPublished;
    };
    if (!ok) return discard();

    auto epoch = szpont_tree_epoch();
    file_version_t now{};
    if (!dir.valid() || target.conflict() || !reader.valid() || job.base->inspect().change != DiskChange::Unchanged ||
        szpont_lversion(source_folder.c_str(), &now) || !same_version(now, source_parent)) {
        error = "Source or destination changed. Export stopped.";
        return discard();
    }
    return publish_export(job, range, dir, temporary, staged, parent, epoch);
}

StoreResult publish_export(FileJob &job, ExportProgress &progress, const Directory &dir,
                           const std::string &temporary, const file_version_t &staged,
                           const file_version_t &parent, unsigned long epoch) {
    const auto &target = *job.selection;
    const auto &path = target.path;
    auto &error = job.error;
    auto discard = [&]() {
        dir.publish(temporary, nullptr, staged);
        return StoreResult::NotPublished;
    };
    file_version_t now{};
    auto running = ExportProgress::Running;
    if (job.superseded() || !progress.state.compare_exchange_strong(running, ExportProgress::Publishing)) {
        error = "Export cancelled.";
        return discard();
    }
    if (szpont_publish_sibling(temporary.c_str(), path.c_str(), &staged,
                              target.version ? &*target.version : nullptr, &parent, epoch)) {
        // A failed rename can already have taken effect. Inspect both names
        // under a stable directory version, without loading either file.
        int cause = errno;
        file_version_t before{}, leaf{}, stage{};
        bool stable = dir.valid() && !fversion(dir.fd, &before);
        bool remains = !szpont_lversion(temporary.c_str(), &stage);
        bool gone = !remains && errno == ENOENT;
        bool published = !szpont_lversion(path.c_str(), &leaf) && same_version(staged, leaf);
        stable = stable && !fversion(dir.fd, &now) && same_version(before, now) && dir.valid();
        if (stable && remains && same_version(stage, staged) && !published) {
            report_save_error(cause, "Export publication failed", error);
            return discard();
        }
        if (!stable || !gone || !published) {
            error = msg_id("Export outcome unknown. Check before retrying: ") + path;
            return StoreResult::InspectPending;
        }
    }
    if (fsync(dir.fd) || !dir.valid()) {
        error = msg_id("Export published, folder sync unconfirmed: ") + path;
        return StoreResult::SyncPending;
    }
    return StoreResult::Saved;
}

// Keep the original bytes for files0. Only the UI escapes control characters.
std::string collection_problem(CollectionEntry &entry, const CollectionExport &plan) {
    const auto &doc = *entry.document;
    entry.metadata.clear();
    entry.record = doc.path;
    if (doc.path.empty()) return "Needs a file name";
    if (doc.path.front() != '/' || doc.path.size() >= PATH_MAX || doc.path.find('\0') != std::string::npos)
        return "Invalid path";
    const auto inspection = doc.inspect();
    switch (inspection.change) {
    case DiskChange::Unchanged: break;
    case DiskChange::Deleted: return "Deleted";
    case DiskChange::Folder: return "Folder changed or unavailable";
    case DiskChange::Unavailable: return "Unavailable";
    default: return "Changed on disk";
    }
    if (plan.versioned) {
        if (entry.unsaved || doc.preview || doc.dirty(doc.baseline)) return "Save and recalculate, or remove this document";
        // SZPOS1 identifies the byte order, but the reader consumes a leading
        // signature. An unsigned document starting with that scalar would shift.
        if ((raw_utf16(doc.baseline.encoding) && Utf16::has_bom(doc.saved)) ||
            (doc.baseline.encoding == Encoding::Utf8 && doc.saved.compare(0, 3, "\xef\xbb\xbf") == 0))
            return "Encoding differs from the reviewed match.";
        entry.metadata = position_metadata(doc.baseline.encoding, inspection.version);
        if (entry.metadata.empty()) return "Invalid position encoding or file version";
    }
    if (!plan.folder.empty()) {
        auto prefix = plan.folder;
        if (prefix.back() != '/') prefix += '/';
        if (doc.path.compare(0, prefix.size(), prefix)) return "Outside base folder";
        auto relative = doc.path.substr(prefix.size());
        // Reject traversal and intermediate symlinks rather than emitting a
        // seemingly portable path which actually depends on another tree.
        for (size_t start = 0; start < relative.size();) {
            auto end = relative.find('/', start);
            if (end == std::string::npos) break;
            auto component = relative.substr(start, end - start);
            struct stat st{};
            if (component.empty() || component == ".." ||
                lstat(doc.path.substr(0, prefix.size() + end).c_str(), &st) || !S_ISDIR(st.st_mode))
                return "Not a portable path";
            start = end + 1;
        }
        entry.record = std::move(relative);
    }
    return {};
}

template<class Check>
StoreResult export_bytes(FileJob &job, ExportProgress &progress, const std::string &bytes, Check check) {
    const auto &picked = *job.selection;
    Directory dir(folder(picked.path));
    if (!dir.valid() || !same_generation(dir.id, picked.parent) || picked.conflict()) {
        job.error = "Destination changed or unavailable.";
        return StoreResult::Conflict;
    }
    Destination target;
    target.path = picked.path;
    target.parent = picked.parent;
    target.state = FileResult::Missing;
    if (picked.version) {
        target.version = *picked.version;
        target.state = FileResult::Ok;
        if (lstat(target.path.c_str(), &target.expected) || !S_ISREG(target.expected.st_mode) ||
            replacement_conflict(target.expected) != Conflict::None || access(target.path.c_str(), W_OK) || picked.conflict()) {
            job.error = "Destination changed or protected.";
            return StoreResult::Conflict;
        }
    }
    Publication stage;
    auto result = prepare_file(dir, target, bytes, {}, stage, job.error);
    if (result != StoreResult::NotPublished) return result;
    // Bind the final inspection pass and conditional rename to one tree epoch.
    auto epoch = szpont_tree_epoch();
    file_version_t parent{};
    if (fversion(dir.fd, &parent) || !dir.valid() || picked.conflict() || !check()) {
        dir.publish(stage.temporary, nullptr, stage.staged);
        if (job.error.empty()) job.error = "Base or destination changed. Review again.";
        return StoreResult::Conflict;
    }
    return publish_export(job, progress, dir, stage.temporary, stage.staged, parent, epoch);
}

StoreResult export_collection(FileJob &job) {
    auto &plan = *job.collection;
    auto &progress = *plan.progress;
    auto reject = [&](const char *message) {
        job.error = message;
        return StoreResult::Conflict;
    };
    auto base_valid = [&]() {
        if (plan.folder.empty()) return true;
        if (plan.positions.empty()) return attached(plan.folder, plan.parent);
        // Apply the importer's no-symlink rule also to the base itself.
        // Staging inside the project may advance its directory change counter.
        SzpontDesktop::OpenCollectionRoot root;
        return root.prepare(plan.folder.c_str(), true) && root.path() == plan.folder &&
               same_generation(root.version(), plan.parent);
    };
    if (!base_valid()) return reject("Base folder changed. Choose it again.");
    if (!job.selection) {
        for (auto &entry : plan.tabs) {
            if (progress.state == ExportProgress::Cancelled) return reject("Export cancelled.");
            auto selected = plan.positions.find(entry.owner);
            if (!plan.positions.empty() && selected == plan.positions.end()) continue;
            entry.problem = collection_problem(entry, plan);
            if (selected != plan.positions.end() && entry.problem.empty())
                entry.problem = resolve_positions(entry, selected->second, progress);
        }
        return StoreResult::NotPublished;
    }
    const auto &picked = *job.selection;
    if (plan.versioned && plan.positions.empty()) return reject("Position list changed. Review again.");
    if (plan.order.empty() || plan.order.size() > session_limit) return reject("Invalid collection size.");
    const auto leaf = picked.path.substr(picked.path.rfind('/') + 1);
    for (const auto &entry : plan.tabs) {
        const auto &doc = *entry.document;
        if (doc.path == picked.path || (picked.version && same_generation(doc.version, *picked.version)) ||
            (same_generation(doc.parent, picked.parent) && doc.path.substr(doc.path.rfind('/') + 1) == leaf) ||
            (doc.unresolved && doc.unresolved->target.path == picked.path))
            return reject("Destination is an open document. Choose another file.");
    }
    std::vector<CollectionEntry *> selected;
    std::string bytes;
    PositionsSize size(plan.versioned, &bytes);
    for (auto owner : plan.order) {
        auto it = std::find_if(plan.tabs.begin(), plan.tabs.end(), [owner](auto &e) { return e.owner == owner; });
        if (it == plan.tabs.end() || it->unsaved || it->record.empty() || !it->problem.empty())
            return reject("Review unsaved or unavailable documents first.");
        for (auto *prior : selected)
            if (same_generation(it->document->version, prior->document->version)) return reject("Duplicate document.");
        if (plan.positions.empty()) {
            bytes += it->record;
            bytes += '\0';
        } else {
            auto selection = plan.positions.find(owner);
            if (selection == plan.positions.end() || selection->second.base != it->document ||
                selection->second.revision != it->revision || !size.add(*it))
                return reject("Invalid or oversized position selection. Review again.");
        }
        selected.push_back(&*it);
    }
    if (progress.state == ExportProgress::Cancelled) return reject("Export cancelled.");
    if (!plan.positions.empty() && job.approved_bytes != bytes.size()) return reject("Position list changed. Review again.");
    return export_bytes(job, progress, bytes, [&]() {
        if (!base_valid()) return false;
        for (auto *entry : selected) {
            if (progress.state == ExportProgress::Cancelled) { job.error = "Export cancelled."; return false; }
            auto previous = entry->record;
            auto metadata = entry->metadata;
            entry->problem = collection_problem(*entry, plan);
            if (!entry->problem.empty() || previous != entry->record || metadata != entry->metadata) {
                job.error = "Document changed. Refresh the preview.";
                return false;
            }
        }
        return true;
    });
}

void page_job(FileJob &job) {
    auto &doc = job.document;
    doc = *job.base;
    PageReader reader(doc);
    auto &p = *doc.preview;
    auto at = p.first;
    const auto origin = at.logical + job.cursor;
    const auto target = at.number - (job.backwards && at.number ? 1 : 0);
    if (job.start_line) {
        if (!job.start_column) job.start_column = 1;
        for (const auto &mark : p.index) {
            if (mark.line >= job.start_line || (mark.line == job.start_line-1 && mark.column >= job.start_column)) break;
            at = mark;
        }
    } else if (!job.find) {
        if (job.backwards && !at.number) { job.error = "First page."; return; }
        at = job.backwards ? p.index[target / p.stride] : p.next;
        if (at.offset == reader.size) { job.error = "Last page."; return; }
    }
    bool wrapped = false, found = false;
    const auto original = p.first;
    std::vector<SzpontUI::TextArea::Match> hits;
    for (;;) {
        if (job.cancelled && job.cancelled->load()) return;
        Buffer page;
        PageMark next;
        if (!reader.read(at, page, next, job.error)) return;
        if (job.find) {
            // A match belongs to the page containing its first byte. One
            // successor covers even a 4096-byte decomposed Polish query.
            if (next.offset < reader.size) {
                Buffer tail;
                PageMark end;
                if (!reader.read(next, tail, end, job.error)) return;
                page.text += tail.text;
                page.endings += tail.endings;
            }
            job.find(page.text, 0, page.text.size(), hits);
            bool matched = false;
            for (auto hit : hits) {
                if (at.logical + hit.start >= next.logical) break;
                bool before = job.backwards ? at.logical + hit.end <= origin : at.logical + hit.start < origin;
                if (before != (job.backwards != wrapped)) continue;
                job.anchor = hit.start;
                job.cursor = hit.end;
                matched = true;
                if (!job.backwards) break;
            }
            if (matched) {
                found = true;
                if (at.logical + job.cursor <= next.logical) {
                    page.text.resize(next.logical - at.logical);
                    page.endings.resize(next.line - at.line);
                }
                doc.baseline = std::move(page);
                p.first = at;
                p.next = next;
                if (!job.backwards || !wrapped) return;
            }
            if (job.backwards && !wrapped && at.number) {
                auto prior = p.index[(at.number - 1) / p.stride];
                while (prior.number + 1 < at.number) {
                    if (job.cancelled && job.cancelled->load()) return;
                    if (!reader.read(prior, page, prior, job.error)) return;
                }
                at = prior;
                continue;
            }
            if (!wrapped && (job.backwards || next.offset == reader.size)) {
                wrapped = true;
                // Include a match starting on the preceding page and
                // ending after the cursor when wrapping backwards.
                at = job.backwards && original.number ? p.index[(original.number-1) / p.stride] : PageMark{};
                continue;
            }
            if ((wrapped && !job.backwards && at.number >= original.number) || next.offset == reader.size) {
                if (!found) job.error = "No match found.";
                return;
            }
        } else if (job.start_line) {
            auto i = page_offset(at, page.text, {job.start_line-1, job.start_column-1});
            if (i < page.text.size() || (i == page.text.size() && next.offset == reader.size)) {
                job.anchor = job.cursor = i;
                doc.baseline = std::move(page);
                p.first = at;
                p.next = next;
                return;
            }
            if (next.line >= job.start_line || next.offset == reader.size) {
                job.error = "Line or column outside the document.";
                return;
            }
        } else if (!job.backwards || at.number == target) {
            doc.baseline = std::move(page);
            p.first = at;
            p.next = next;
            return;
        }
        at = next;
    }
}
} // namespace

namespace {
bool consume(std::string_view &input, std::string_view prefix) {
    if (input.substr(0, prefix.size()) != prefix) return false;
    input.remove_prefix(prefix.size());
    return true;
}

bool patch_range(std::string_view &header, size_t &start, size_t &count) {
    auto number = [&](size_t &value) {
        auto result = std::from_chars(header.data(), header.data() + header.size(), value);
        if (result.ec != std::errc{} || value > 65536) return false;
        header.remove_prefix(result.ptr - header.data());
        return true;
    };
    count = 1;
    if (!number(start) || (consume(header, ",") && !number(count))) return false;
    if (count && !start) return false;
    if (count) --start; // Empty ranges already name the gap after N lines.
    return count <= 65536 - start;
}

bool patch_text(const Buffer &buffer, std::string &out, std::string &error, bool keep_bom = true) {
    if (buffer.encoding == Encoding::Utf8 || (keep_bom && buffer.encoding == Encoding::Utf8Bom))
        return buffer.serialize(out, error);
    Buffer unicode = buffer;
    unicode.encoding = Encoding::Utf8;
    return unicode.serialize(out, error);
}

constexpr std::string_view patch_stamp = "\tSzpontEdit snapshot ";
std::string patch_identity(const Buffer &buffer, const std::string &expanded) {
    return std::string(patch_stamp) + encoding_name(buffer.encoding) + ":" + std::to_string(fingerprint(expanded));
}

bool patch_line(ChangeFragment &fragment, char op, Line line, size_t &rows, size_t limit = 32768) {
    auto data = line.text;
    do {
        if (++rows > limit) return false;
        std::string row{op, ' '};
        for (int col = 0; col < 40 && !data.empty(); ++col) {
            unsigned char c = data.front();
            auto next = SzpontUI::Utf8::next(data, 0);
            if (c < 32) row += SzpontUI::Utf8::encode(0x2400 + c);
            else row.append(data.substr(0, next));
            data.remove_prefix(next);
        }
        if (data.empty()) row += line.ending ? std::string("  [") + ending_name(line.ending) + "]" : "  [EOF]";
        else row += " ↪";
        fragment.rows.push_back(std::move(row));
    } while (!data.empty());
    return true;
}

bool patch_row(ChangeFragment &fragment, char op, std::string_view data, size_t &rows) {
    char ending = 0;
    if (data.back() == '\n') {
        data.remove_suffix(1);
        ending = Buffer::lf;
        if (!data.empty() && data.back() == '\r') {
            data.remove_suffix(1);
            ending = Buffer::crlf;
        }
    }
    return patch_line(fragment, op, {data, ending}, rows);
}
} // namespace

// Count payload records before looking for another header: a replacement
// of "-- old" by "++ new" looks exactly like a pair of file headers.
static bool read_patch(FileJob &job) {
    std::string bytes;
    if (!patch_text(job.document.baseline, bytes, job.error, false)) return false;
    std::string_view input(bytes);
    auto line = [&](std::string_view &out) {
        auto end = input.find('\n');
        if (end == input.npos) return false;
        out = input.substr(0, end);
        input.remove_prefix(end + 1);
        return true;
    };
    auto plan = std::make_unique<ProjectPatch>();
    size_t count = 0;
    bool git = false;
    while (!input.empty()) {
        std::string_view old, next, header;
        if (consume(input, "diff --git ")) {
            git = true;
            if (!line(header) || (consume(input, "index ") && !line(header))) return false;
        }
        auto start = input;
        if (plan->files.size() >= session_limit || !line(old) || !consume(old, "--- ") ||
            !line(next) || !consume(next, "+++ ")) return false;
        do {
            size_t a, b, removed, added;
            if (++count > 2048 || !line(header) || !consume(header, "@@ -") || !patch_range(header, a, removed) ||
                !consume(header, " +") || !patch_range(header, b, added) || !consume(header, " @@")) return false;
            while (removed || added) {
                if (!line(header) || header.empty()) return false;
                char op = header.front();
                if (op != ' ' && op != '-' && op != '+') return false;
                if (op != '+') { if (!removed) return false; --removed; }
                if (op != '-') { if (!added) return false; --added; }
                consume(input, "\\ No newline at end of file\n");
            }
        } while (input.substr(0, 3) == "@@ ");
        // Preserve the single-tab workflow, including opaque export labels.
        if (input.empty() && plan->files.empty() && !git) return job.patch->parse(job);
        old = old.substr(0, old.find('\t'));
        next = next.substr(0, next.find('\t'));
        if (old.substr(0, 2) == "a/" && next.substr(0, 2) == "b/") {
            old.remove_prefix(2);
            next.remove_prefix(2);
        }
        if (old != next || old.empty() || old.front() == '/' || old.back() == '/' || old.size() > 4095 ||
            old.find('\\') != old.npos || !session_path("/" + std::string(old)) ||
            std::any_of(old.begin(), old.end(), [](unsigned char c) { return c < 32 || c == 127; }) ||
            std::any_of(plan->files.begin(), plan->files.end(), [&](const auto &f) { return f.relative == old; })) {
            job.error = "Invalid, renamed or duplicate patch path.";
            return false;
        }
        auto &file = plan->files.emplace_back();
        file.relative = old;
        file.section = start.substr(0, start.size() - input.size());
        file.patch.reverse = job.patch->reverse;
    }
    if (plan->files.empty()) return false;
    job.project_patch = std::move(plan);
    job.buffer = {};
    return true;
}

bool ProjectPatch::attached_to_root() const {
    if (!session_path(root) || !attached(root, directory)) return false;
    const auto prefix = root == "/" ? root : root + "/";
    for (const auto &file : files) {
        if (!file.base || file.base->path != prefix + file.relative || !session_path(file.base->path) ||
            !attached(file.base->path, file.base->version)) return false;
        const auto &path = file.base->path;
        for (auto slash = path.find('/', root.size() + 1); slash != path.npos; slash = path.find('/', slash + 1)) {
            struct stat st{};
            if (lstat(path.substr(0, slash).c_str(), &st) || !S_ISDIR(st.st_mode)) return false;
        }
    }
    return true;
}

bool ProjectPatch::prepare(FileJob &job) {
    if (!attached_to_root() || job.document.inspect().change != DiskChange::Unchanged) {
        job.error = "Patch, folder or document changed. Review again.";
        return false;
    }
    size_t rows = 0;
    for (size_t i = 0; i < files.size(); ++i) {
        auto &file = files[i];
        FileJob part(Operation::CompareDocument, file.generation, file.revision);
        part.document.baseline.encoding = job.document.baseline.encoding;
        part.buffer = file.before;
        if (!file.patch.parse(part, file.section)) {
            job.error = part.error.empty() ? "Invalid, mismatched or oversized unified diff." : part.error;
            return false;
        }
        file.section.clear();
        file.first = job.fragments.size();
        for (auto &fragment : part.fragments) {
            if ((rows += fragment.rows.size()) > 32768) { job.error = "Patch exceeds comparison or size limits."; return false; }
            fragment.source = i;
            job.fragments.push_back(std::move(fragment));
        }
    }
    return true;
}

bool ProjectPatch::apply(FileJob &job) {
    if (!attached_to_root() || job.document.inspect().change != DiskChange::Unchanged) {
        job.error = "Patch, folder or document changed. Review again.";
        return false;
    }
    bool any = false;
    for (auto &file : files) {
        FileJob part(Operation::ApplyDocument, file.generation, file.revision);
        for (size_t i = 0; i < file.patch.hunks.size(); ++i) {
            auto &fragment = job.fragments.at(file.first + i);
            if (fragment.selected) ++file.selected;
            part.fragments.push_back(std::move(fragment));
        }
        if (!file.selected) continue;
        part.buffer = file.before;
        if (!file.patch.apply(part)) { job.error = part.error; return false; }
        file.after = std::move(part.buffer);
        any = true;
    }
    return any;
}

bool UnifiedPatch::parse(FileJob &job, std::string_view section) {
    // Re-expand separators after decoding. The native diff emits the UTF-8
    // BOM as part of the first record, and always uses LF for its own syntax.
    std::string bytes;
    const bool project = !section.empty();
    if (!project && !patch_text(job.document.baseline, bytes, job.error, false)) return false;
    std::string_view input = project ? section : std::string_view(bytes);
    auto record = [&](std::string_view &line) {
        auto end = input.find('\n');
        if (end == input.npos) return false;
        line = input.substr(0, end);
        input.remove_prefix(end + 1);
        return true;
    };
    // Names are opaque labels. Only the picker snapshot is ever opened.
    std::string_view header, stamps[2];
    constexpr std::string_view marker = "\tSzpontEdit UTF-8 logical lines";
    for (auto prefix : {"--- ", "+++ "}) {
        if (!record(header) || !consume(header, prefix) || header.empty()) return false;
        auto stamp = header.find(patch_stamp);
        if (stamp != header.npos) stamps[*prefix == '+'] = header.substr(stamp);
        bool marked = header.size() > marker.size() && header.substr(header.size() - marker.size()) == marker;
        if (*prefix == '-') logical_lines = marked;
        else if (marked != logical_lines) return false;
    }
    if (logical_lines) {
        preserve_eof = true;
        if (reverse) { job.error = "Logical patches preserve target separators and cannot be reversed exactly."; return false; }
        if (job.document.baseline.encoding != Encoding::Utf8 || input.find('\r') != input.npos) {
            job.error = "Expected a UTF-8 patch with LF records.";
            return false;
        }
    }
    const bool stamped = !stamps[0].empty() || !stamps[1].empty();
    // Plain LF project diffs often come from a normalized checkout. Keep
    // each destination's actual separator map and encoding in that case.
    if (project && !stamped && input.find('\r') == input.npos) logical_lines = true;
    if (logical_lines) target = job.buffer.text;
    else if (!patch_text(job.buffer, target, job.error)) return false;
    if (stamped &&
        (stamps[!reverse].empty() || stamps[reverse] != patch_identity(job.buffer, target))) {
        job.error = "Patch snapshot mismatch. Check the direction, encoding and document version.";
        return false;
    }

    const auto format = logical_lines ? msg_id(" · keep ") + job.buffer.format() : std::string{};
    size_t old = 0, updated = 0, offset = 0, logical = 1, rows = 0;
    bool new_eof = false;
    auto mismatch = [&]() {
        job.error = msg_id("Patch context mismatch at line ") + std::to_string(logical) + msg_id(". Buffer kept.");
        return false;
    };
    auto advance = [&](size_t end) {
        while (offset < end) {
            char c = target[offset++];
            if (c == '\n' || (c == '\r' && (offset == end || target[offset] != '\n'))) ++logical;
        }
    };
    while (!input.empty()) {
        size_t a, b, removed, added;
        if (new_eof || hunks.size() >= 2048 || !record(header) || !consume(header, "@@ -") ||
            !patch_range(header, a, removed) || !consume(header, " +") ||
            !patch_range(header, b, added) || !consume(header, " @@") ||
            (!header.empty() && header.front() != ' ')) return false;
        if (reverse) { std::swap(a, b); std::swap(removed, added); }
        if (a < old || b < updated || a - old != b - updated ||
            (!hunks.empty() && a == old && (!project || !removed || hunks.back().begin == hunks.back().end))) return false;
        bool conflict = offset && target[offset - 1] != '\n';
        for (; old < a; ++old) {
            auto end = target.find('\n', offset);
            if (end == target.npos) { conflict = true; advance(target.size()); old = a; break; }
            advance(end + 1);
        }
        updated = b;
        auto &hunk = hunks.emplace_back();
        hunk.begin = offset;
        hunk.line = logical;
        auto &fragment = job.fragments.emplace_back();
        fragment.selected = stamped && !project;
        fragment.title = msg_id(reverse ? "Reverse" : "Forward") + "  -" + std::to_string(a + (removed != 0)) +
            "," + std::to_string(removed) + " +" + std::to_string(b + (added != 0)) + "," + std::to_string(added) + format;
        size_t reuse = logical - 1, tag_start = 0;
        // In reverse order the additions precede the deletions. Assign tags
        // once both sides of each changed run have been consumed.
        auto finish_run = [&]() {
            while (tag_start < hunk.endings.size() && reuse < logical - 1)
                hunk.endings[tag_start++] = job.buffer.endings[reuse++];
        };
        bool changed = false, inserting = false;
        while (old < a + removed || updated < b + added) {
            std::string_view line;
            if (!record(line) || line.empty()) return false;
            char op = line.front();
            if (op != ' ' && op != '-' && op != '+') return false;
            if (op == '-' && inserting) return false;
            inserting = op == '+';
            if (reverse && op != ' ') op = op == '+' ? '-' : '+';
            changed |= op != ' ';
            // Include the physical LF after the payload unless diff added it
            // solely to separate an unterminated record from its marker.
            bool eof = consume(input, "\\ No newline at end of file\n");
            std::string_view data(line.data() + 1, eof ? line.size() - 1 : line.size());
            if (data.empty()) return false;
            if (op == ' ') finish_run();
            if (op != '+') {
                if (++old > a + removed) return false;
                if (target.compare(offset, data.size(), data) || (eof && offset + data.size() != target.size())) {
                    if (!project || stamped) return mismatch();
                    // Stay at the declared line coordinates; never search for
                    // a similar record elsewhere in the document.
                    conflict = true;
                    auto end = target.find('\n', offset);
                    advance(end == target.npos ? target.size() : end + 1);
                } else advance(offset + data.size());
            }
            if (op != '-') {
                if (new_eof || ++updated > b + added) return false;
                // A replacement inherits deleted separators in order. Extra
                // lines use the document default; context always keeps its tag.
                if (logical_lines && !eof) hunk.endings += job.buffer.preferred;
                if (op == ' ') {
                    if (logical_lines && !eof && !conflict) hunk.endings.back() = job.buffer.endings[logical - 2];
                    tag_start = hunk.endings.size();
                    reuse = logical - 1;
                }
                hunk.replacement.append(data);
                new_eof = eof;
            }
            if (!patch_row(fragment, op, data, rows)) return false;
        }
        finish_run();
        hunk.end = offset;
        hunk.ending_end = logical - 1;
        if (new_eof && offset != target.size()) conflict = true;
        if (!changed) return false;
        if (conflict || !target.compare(hunk.begin, offset - hunk.begin, hunk.replacement)) {
            if (!project || stamped) return mismatch();
            fragment.mismatch = true;
        }
    }
    if (!stamps[0].empty()) {
        // Verify the complete result before offering individual hunks. A
        // truncated patch may still end at a syntactically valid boundary.
        std::string complete;
        size_t cursor = 0;
        for (const auto &h : hunks) {
            complete.append(target, cursor, h.begin - cursor);
            complete += h.replacement;
            cursor = h.end;
        }
        complete.append(target, cursor);
        if (stamps[!reverse] != patch_identity(job.buffer, complete)) {
            job.error = "Incomplete or modified patch. Buffer kept.";
            return false;
        }
    }
    return !hunks.empty() && ((project && !stamped) || apply(job, true));
}

bool UnifiedPatch::apply(FileJob &job, bool preview) const {
    if (hunks.size() != job.fragments.size()) return false;
    size_t cursor = 0, first = 0, ending = 0;
    std::string result, tags;
    for (size_t i = 0; i < hunks.size(); ++i) {
        if (!preview && !job.fragments[i].selected) continue;
        if (job.fragments[i].mismatch) return false;
        auto &h = hunks[i];
        if (!first) first = h.line;
        result.append(target, cursor, h.begin - cursor);
        result += h.replacement;
        if (logical_lines) {
            tags.append(job.buffer.endings, ending, h.line - 1 - ending);
            tags += h.endings;
            ending = h.ending_end;
        }
        cursor = h.end;
    }
    result.append(target, cursor);
    if (!first) return false;
    Buffer out;
    if (logical_lines) {
        tags.append(job.buffer.endings, ending);
        // EOF belongs to the target, including when the last hunk deletes
        // the unterminated line and exposes a previous context separator.
        if (preserve_eof && !target.empty() && !result.empty()) {
            if (target.back() == '\n' && result.back() != '\n') {
                result += '\n';
                tags += job.buffer.endings.back();
            } else if (target.back() != '\n' && result.back() == '\n') {
                result.pop_back();
                tags.pop_back();
            }
        }
        out.text = std::move(result);
        out.endings = std::move(tags);
        out.encoding = job.buffer.encoding;
    } else {
        std::string_view content(result);
        if (job.buffer.encoding == Encoding::Utf8Bom && !consume(content, "\xef\xbb\xbf")) {
            job.error = "Patch would remove the document BOM.";
            return false;
        }
        out = normalize_lines(content, job.buffer.encoding);
    }
    if (out.text == job.buffer.text && out.endings == job.buffer.endings) {
        job.error = "No changes after preserving the document format.";
        return false;
    }
    out.preferred = job.buffer.preferred;
    out.converted = job.buffer.converted;
    std::string encoded;
    bool unsupported = false;
    if (!out.serialize(encoded, job.error, &unsupported)) {
        if (!unsupported) return false;
        // Keep unrelated hunks selectable. Only the selected result must
        // round-trip through the target code page before committing the edit.
        if (!preview) {
            job.error = message_part(job.error) + msg_id(" Change the document encoding first. Buffer kept.");
            return false;
        }
        job.error.clear();
    }
    if (!preview) {
        job.start_line = first;
        job.buffer = std::move(out);
    }
    return true;
}

namespace {
// Raw unified diff counts physical LF records. Keep CR (including a bare
// CR), BOM and unterminated payloads inside the records compared by changes().
bool patch_records(std::string_view bytes, Lines &lines) {
    while (!bytes.empty()) {
        if (lines.size() == 65536) return false;
        auto end = bytes.find('\n');
        lines.push_back({bytes.substr(0, end), end == bytes.npos ? char(0) : Buffer::lf});
        if (end == bytes.npos) break;
        bytes.remove_prefix(end + 1);
    }
    return true;
}

bool build_patch(const std::string &before, const std::string &after, std::string &bytes) {
    Lines old, local;
    std::vector<Edit> edits;
    if (!patch_records(before, old) || !patch_records(after, local) || !changes(old, local, 1, edits)) return false;
    auto emit = [&](char op, const Line &line) {
        bytes += op;
        bytes.append(line.text);
        bytes += '\n';
        if (!line.ending) bytes += "\\ No newline at end of file\n";
    };
    auto range = [](size_t start, size_t end) {
        return std::to_string(start + (end != start)) + "," + std::to_string(end - start);
    };
    size_t a = 0, b = 0;
    for (size_t i = 0; i < edits.size();) {
        size_t group = i;
        const auto &first = edits[i++];
        b += first.start - a;
        a = first.start;
        size_t end = first.end, next = b + first.inserted;
        // Merge overlapping context windows, keeping at least one untouched
        // record between independently selectable hunks in either direction.
        while (i < edits.size() && edits[i].start <= end + 6) {
            next += edits[i].start - end + edits[i].inserted;
            end = edits[i++].end;
        }
        size_t left = std::min<size_t>(3, a), right = std::min<size_t>(3, old.size() - end);
        bytes += "@@ -" + range(a - left, end + right) + " +" + range(b - left, next + right) + " @@\n";
        for (size_t j = a - left; j < a; ++j) emit(' ', old[j]);
        while (group < i) {
            while (a < edits[group].start) { emit(' ', old[a++]); ++b; }
            // Consecutive replacements must emit all '-' before any '+'.
            size_t inserted = 0;
            do {
                const auto &edit = edits[group++];
                while (a < edit.end) emit('-', old[a++]);
                inserted += edit.inserted;
            } while (group < i && edits[group].start == a);
            for (size_t j = 0; j < inserted; ++j) emit('+', local[b++]);
        }
        for (size_t j = 0; j < right; ++j) emit(' ', old[end + j]);
        if (bytes.size() > SzpontUI::max_text_bytes) return false;
    }
    return !edits.empty();
}

// Select logical edits before adding diff context. In particular, a skipped
// insertion must not shift later base ranges or leak into their context.
bool select_patch(FileJob &job, const std::string &before, const std::string &after) {
    const auto &doc = *job.base;
    Lines old, local;
    std::vector<Edit> edits;
    if (!split_lines(doc.baseline, old) || !split_lines(job.buffer, local) ||
        !changes(old, local, 1, edits) || edits.empty()) return false;
    PatchSelection plan{job.revision, fingerprint(before), fingerprint(after), doc.version, {}};
    size_t a = 0, b = 0;
    for (const auto &edit : edits) {
        b += edit.start - a;
        // Keep an EOF separator change together with an adjacent append or
        // deletion: separating them could put an unterminated line mid-file.
        if (!plan.parts.empty() && edit.start == a &&
            ((a && !old[a - 1].ending) || (b && !local[b - 1].ending))) {
            plan.parts.back().end = edit.end;
            plan.parts.back().inserted += edit.inserted;
        } else plan.parts.push_back({edit.start, edit.end, b, edit.inserted, true});
        a = edit.end;
        b += edit.inserted;
    }
    size_t rows = 0;
    if (!job.patch_selection) {
        for (const auto &part : plan.parts) {
            auto &f = job.fragments.emplace_back();
            f.selected = true;
            f.title = "−" + std::to_string(part.start + (part.end != part.start)) + "," + std::to_string(part.end - part.start) +
                      "  +" + std::to_string(part.local + (part.inserted != 0)) + "," + std::to_string(part.inserted);
            for (size_t i = part.start; i < part.end; ++i)
                if (!patch_line(f, '-', old[i], rows)) return false;
            for (size_t i = part.local; i < part.local + part.inserted; ++i)
                if (!patch_line(f, '+', local[i], rows)) return false;
        }
        job.patch_selection = std::move(plan);
        return true;
    }
    const auto &chosen = *job.patch_selection;
    if (chosen.revision != plan.revision || !same_version(chosen.version, plan.version) ||
        chosen.original != plan.original || chosen.modified != plan.modified || chosen.parts.size() != plan.parts.size())
        return false;
    Buffer out;
    out.encoding = doc.baseline.encoding;
    out.preferred = doc.baseline.preferred;
    auto &result = job.fragments.emplace_back();
    auto append = [&](const Lines &lines, size_t begin, size_t end) {
        for (size_t i = begin; i < end; ++i) {
            const auto &line = lines[i];
            if (!patch_line(result, ' ', line, rows, 131072)) return false;
            out.text.append(line.text);
            if (line.ending) { out.text += '\n'; out.endings += line.ending; }
        }
        return true;
    };
    size_t cursor = 0, count = 0;
    for (size_t i = 0; i < plan.parts.size(); ++i) {
        const auto &p = plan.parts[i], &pick = chosen.parts[i];
        if (p.start != pick.start || p.end != pick.end || p.local != pick.local || p.inserted != pick.inserted) return false;
        if (!pick.selected) continue;
        if (!append(old, cursor, p.start) || !append(local, p.local, p.local + p.inserted)) return false;
        cursor = p.end;
        ++count;
    }
    if (!count || !append(old, cursor, old.size()) || !out.valid_edit(job.error)) return false;
    result.title = std::to_string(count) + " / " + std::to_string(plan.parts.size()) + " · " + out.format();
    if (result.rows.empty()) result.rows.emplace_back("  [EOF]");
    job.buffer = std::move(out);
    return true;
}

void preview_patch(FileJob &job) {
    const auto &doc = *job.base;
    const auto &base = doc.baseline;
    std::string saved, before, after;
    if (doc.path.empty() || doc.preview || doc.unresolved || doc.sync_pending || doc.publication_barrier ||
        !doc.version.filesystem || !doc.parent.filesystem || !S_ISREG(doc.identity.st_mode) ||
        job.inspection.change == DiskChange::Folder || job.inspection.change == DiskChange::Unavailable ||
        !base.serialize(saved, job.error) || saved != doc.saved ||
        !(doc.inspect() == job.inspection)) {
        job.error = "No verified baseline or review expired. Compare again or save a copy.";
        return;
    }
    if (base.encoding != job.buffer.encoding || !job.buffer.serialize(saved, job.error) ||
        !patch_text(base, before, job.error) || !patch_text(job.buffer, after, job.error)) {
        if (job.error.empty()) job.error = "A patch cannot change encoding. Save a copy.";
        return;
    }
    if (before == after) { job.error = "No local file changes to export."; return; }
    bool choosing = !job.patch_selection;
    if (!select_patch(job, before, after)) {
        if (job.error.empty()) job.error = "Selection expired or preview limit exceeded. Compare again.";
        return;
    }
    if (choosing || !patch_text(job.buffer, after, job.error)) return;
    std::string bytes = "--- a/document" + patch_identity(base, before) + "\n+++ b/document" +
                        patch_identity(job.buffer, after) + "\n";
    if (!build_patch(before, after, bytes)) { job.error = "Patch exceeds comparison or size limits."; return; }
    for (bool reverse : {false, true}) {
        FileJob check(Operation::CompareDocument, job.generation, job.revision);
        check.buffer = reverse ? job.buffer : base;
        auto &expected = reverse ? base : job.buffer;
        UnifiedPatch patch;
        patch.reverse = reverse;
        bool valid = check.document.baseline.decode(bytes) && patch.parse(check);
        if (!valid || !patch.apply(check) || check.buffer.text != expected.text ||
            check.buffer.endings != expected.endings || check.buffer.encoding != expected.encoding) {
            job.error = "Patch cannot reproduce both versions exactly. Check encoding, separators and preview limits.";
            return;
        }
    }
    if (!(doc.inspect() == job.inspection)) {
        job.error = "Document changed during preview. Compare again (F7).";
        return;
    }
    job.patch_bytes = std::make_shared<const std::string>(std::move(bytes));
}

StoreResult export_patch(FileJob &job) {
    const auto &doc = *job.base;
    const auto &picked = *job.selection;
    auto current = [&]() { return doc.inspect() == job.inspection && !job.superseded(); };
    if (!job.patch_bytes || job.approved_bytes != job.patch_bytes->size() || picked.path == doc.path || !current() ||
        (same_generation(doc.parent, picked.parent) &&
         picked.path.substr(picked.path.rfind('/') + 1) == doc.path.substr(doc.path.rfind('/') + 1)) ||
        (picked.version && (same_generation(*picked.version, doc.version) ||
                            same_generation(*picked.version, job.inspection.version)))) {
        job.error = "Review expired or destination is the document. Check both files.";
        return StoreResult::Conflict;
    }
    ExportProgress progress;
    return export_bytes(job, progress, *job.patch_bytes, current);
}
} // namespace

size_t SaveBatch::recovery_cost(const Document &doc, const Buffer &buffer) {
    size_t total = 0;
    for (size_t part : {buffer.text.size(), buffer.endings.size(), doc.saved.size(), doc.baseline.text.size()}) {
        if (part > size_t(-1) - total) return size_t(-1);
        total += part;
    }
    return total;
}

std::string SaveBatch::Results::summary() const {
    auto text = std::to_string(saved) + (saved == 1 ? msg_id(" revision saved") : msg_id(" revisions saved"));
    if (copies) text += ", " + std::to_string(copies) + (copies == 1 ? msg_id(" separate copy") : msg_id(" separate copies"));
    if (resolved) text += ", " + std::to_string(resolved) + msg_id(" resolved");
    if (skipped) text += ", " + std::to_string(skipped) + msg_id(" skipped");
    return text;
}

SaveBatch::~SaveBatch() {
    if (lock >= 0) close(lock);
}

bool SaveBatch::acquire(bool loading, std::string &error) {
    // Keep a nonblocking account lease through review and the last save.
    // A second window must neither claim the drafts nor replace the plan.
    std::string path;
    if (portable) {
        if (!attached(rescue_folder, rescue_parent)) return recovery_error(error, "rescue folder", EAGAIN);
        path = (rescue_folder == "/" ? "" : rescue_folder) + "/.szpontedit-rescue";
        if (!loading && !mkdir(path.c_str(), 0700) && !SzpontUI::sync_parent_directory(path))
            return recovery_error(error, "rescue folder sync");
    } else if (!private_path(path)) return recovery_error(error, "batch folder");
    directory = std::make_shared<Directory>(path);
    auto &dir = *directory;
    if (!dir.valid() || !dir.private_folder()) return recovery_error(error, "batch folder", EACCES);
    lock = openat(dir.fd, "save-batch.lock", O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (lock < 0 || !private_file(lock)) return recovery_error(error, "batch lock");
    if (flock(lock, LOCK_EX | LOCK_NB)) {
        if (!loading) error = "Another window owns the save queue.";
        return false;
    }
    if (fversion(lock, &lease) || !attached(path + "/save-batch.lock", lease) ||
        !recover_profile(dir, "save-batch", lease, pending)) return recovery_error(error, "batch journal");
    pending = {};
    int fd = openat(dir.fd, "save-batch", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT || recovery_error(error, "batch open");
    std::string bytes;
    bool ok = read_manifest(fd, expected, 8 + sizeof(unsigned long), manifest_limit, bytes);
    const bool legacy = !bytes.compare(0, 8, "SZEDBAT1");
    ok = ok && verify_manifest(bytes, legacy ? "SZEDBAT1" : "SZEDBAT2");
    close(fd);
    file_version_t observed{};
    if (!ok || szpont_lversion((path + "/save-batch").c_str(), &observed) || !same_version(observed, expected))
        return recovery_error(error, "batch manifest", EIO);
    if (!loading) {
        if (bytes.size() == 8) return true;
        error = portable ? "Interrupted rescue here. Open it with Ctrl+Alt+R or choose another folder." :
                           "An interrupted save is awaiting review. Reopen SzpontEdit first.";
        return false;
    }
    std::string_view rest(bytes.data() + 8, bytes.size() - 8);
    std::vector<Entry> parsed;
    while (!rest.empty()) {
        if (rest.size() < sizeof(Record) || parsed.size() == session_limit) return recovery_error(error, "batch size", EINVAL);
        Entry e;
        auto &r = e.record;
        std::memcpy(&r, rest.data(), sizeof(r));
        rest.remove_prefix(sizeof(r));
        std::string_view name(r.session, sizeof(r.session));
        if (r.length > rest.size() || r.length > 4096 ||
            r.encoding > unsigned(Encoding::Utf16RawBE) || r.ending > 255 ||
            std::string_view("LWC").find(char(r.ending)) == name.npos || r.saved > 1 || r.skipped > 1 || r.copy > 1 ||
            (!portable && (!r.inode || name.substr(0, 8) != "session-" ||
            name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789", 8) != name.npos ||
            std::any_of(parsed.begin(), parsed.end(), [&](const Entry &old) {
                return !std::memcmp(old.record.session, r.session, sizeof(r.session));
            }))))
            return recovery_error(error, "batch entry", EINVAL);
        e.path = rest.substr(0, r.length);
        if (!e.path.empty() && !valid_name(e.path)) return recovery_error(error, "batch path", EINVAL);
        rest.remove_prefix(r.length);
        if (!legacy) {
            BatchJournal::Extension ext{};
            if (rest.size() < sizeof(ext)) return recovery_error(error, "batch header", EINVAL);
            std::memcpy(&ext, rest.data(), sizeof(ext));
            rest.remove_prefix(sizeof(ext));
            if (ext.destination > 4096 || ext.destination > rest.size() || ext.image > rest.size() - ext.destination ||
                (ext.flags & ~ext.known)) return recovery_error(error, "batch image", EINVAL);
            e.destination = rest.substr(0, ext.destination);
            if (!e.destination.empty() && !valid_name(e.destination)) return recovery_error(error, "destination", EINVAL);
            e.parent = ext.parent;
            e.staged = ext.staged;
            e.uncertain = ext.flags & ext.uncertain;
            e.recreation = ext.flags & ext.recreate;
            e.splitting = ext.flags & ext.split;
            e.recheck = ext.flags & ext.recheck;
            if (e.recheck && (portable || r.copy || r.saved || r.skipped || e.recreation || e.splitting ||
                e.staged.filesystem || !r.target.links || !r.target.version.filesystem || e.path.empty()))
                return recovery_error(error, "batch link review", EINVAL);
            if (e.splitting && (e.recreation || r.target.links <= 1 || !r.target.version.filesystem ||
                (e.staged.filesystem && same_generation(e.staged, r.target.version))))
                return recovery_error(error, "batch split", EINVAL);
            if ((e.recreation || e.splitting) && (portable || r.copy || e.path.empty() || e.destination != e.path ||
                !e.parent.filesystem || !same_generation(e.parent, r.target.parent)))
                return recovery_error(error, "batch destination", EINVAL);
            e.image = rest.substr(ext.destination, ext.image);
            rest.remove_prefix(ext.destination + ext.image);
        }
        parsed.push_back(std::move(e));
    }
    entries = std::move(parsed);
    committed = !entries.empty();
    return true;
}

bool SaveBatch::write(std::string &error, bool clear) {
    if (clear) {
        if (!committed || failed || std::any_of(entries.begin(), entries.end(), [](const Entry &e) {
            return !e.record.saved && !e.record.skipped;
        })) return true;
        // A crash before the unlink barrier can only resurrect a terminal
        // manifest. Never unlink a replacement belonging to another lease.
        const auto path = directory->path + "/save-batch";
        const auto owner = path + ".lock";
        if (!directory->publish(path, nullptr, expected, nullptr, &owner, &lease) || fsync(directory->fd))
            return recovery_error(error, "batch retirement");
        committed = false;
        return true;
    }
    failed = true;
    if (pending.folder.filesystem) {
        if (!resume_profile(*directory, "save-batch", lease, pending)) return recovery_error(error, "batch sync");
        expected = pending.published;
        pending = {};
    }
    std::string bytes("SZEDBAT2");
    for (auto &e : entries) {
        e.record.length = e.path.size();
        bytes.append(reinterpret_cast<const char *>(&e.record), sizeof(e.record));
        bytes += e.path;
        BatchJournal::Extension ext{e.image.size(), e.destination.size(), e.parent, e.staged};
        ext.flags = (e.uncertain ? ext.uncertain : 0) | (e.recreation ? ext.recreate : 0) |
                    (e.splitting ? ext.split : 0) | (e.recheck ? ext.recheck : 0);
        bytes.append(reinterpret_cast<const char *>(&ext), sizeof(ext));
        bytes += e.destination;
        bytes += e.image;
    }
    if (bytes.size() > manifest_limit + 8) return recovery_error(error, "batch size", EFBIG);
    if (!publish_profile(*directory, "save-batch", bytes, expected, lease, pending))
        return recovery_error(error, "batch update");
    expected = pending.published;
    pending = {};
    committed = true;
    failed = false;
    return true;
}

void SaveBatch::prepare(std::string &error) {
    rescue_only = needs_review = false;
    issue = {};
    // Freeze before touching HOME: even the first checkpoint may fail on
    // the same exhausted volume as the originals.
    for (auto &e : entries) {
        const auto &buffer = e.draft->buffer;
        auto &r = e.record;
        r.target = SessionBase::capture(*e.base);
        e.path = e.base->path;
        r.text = fingerprint(buffer.text);
        r.metadata = fingerprint(buffer.metadata());
        r.encoding = unsigned(buffer.encoding);
        r.ending = buffer.preferred;
        e.image = BatchJournal::freeze(*e.base, buffer);
        e.choice = Choice::Resume;
    }
    auto emergency = [&](SavePhase phase = SavePhase::Batch) {
        size_t bytes = 0;
        for (auto &e : entries) bytes += e.image.size();
        issue.account(phase, errno, bytes);
        rescue_only = needs_review = true;
        for (auto &e : entries) e.problem = message_part(error) + msg_id(" · Rescue to another folder");
        error.clear();
    };
    if (!acquired) {
        if (lock >= 0) close(std::exchange(lock, -1));
        if (!acquire(false, error)) return emergency();
        acquired = true;
    }
    for (auto &e : entries) {
        if (!e.store) continue; // A previous attempt already checkpointed this revision.
        const auto &buffer = e.draft->buffer;
        auto &r = e.record;
        if (!e.store->checkpoint(*e.base, buffer, error)) {
            error = (e.base->path.empty() ? msg_id("Untitled") : e.base->path) + ": " + message_part(error);
            return emergency(SavePhase::Recovery);
        }
        auto name = e.store->session_name();
        if (name.size() != sizeof(r.session)) {
            recovery_error(error, "batch session", EINVAL);
            return;
        }
        std::memcpy(r.session, name.data(), sizeof(r.session));
        r.inode = e.store->session_inode();
        e.store.reset();
    }
    select(error);
    if (!error.empty() && !pending.journal.filesystem && !committed) emergency();
}

void SaveBatch::preflight() {
    struct Target {
        Entry *entry;
        file_version_t parent, file;
        std::string leaf;
        bool staged{};
    };
    struct Space {
        uint64_t filesystem, unit, available, free_nodes, blocks{}, nodes{};
    };
    std::vector<Target> targets;
    std::vector<Space> volumes;
    for (auto &e : entries) {
        e.problem.clear();
        if (e.record.saved || e.record.skipped || !e.base || !e.draft || e.choice == Choice::Review || e.choice == Choice::Keep) continue;
        // A skipped row can be re-enabled directly through the name picker.
        std::string bytes;
        e.output_bytes.reset();
        if (e.draft->buffer.serialize(bytes, e.problem)) e.output_bytes = bytes.size();
        if (e.choice == Choice::Skip) { e.problem.clear(); continue; }
        if (e.choice != Choice::Copy) e.can_split = false;
        if (!e.output_bytes) continue;
        const auto &doc = *e.base;
        const bool copy = e.choice == Choice::Copy;
        const bool recreate = e.choice == Choice::Recreate;
        const bool split = e.choice == Choice::Split;
        if (split && (e.path != doc.path || e.record.target.compare(doc) != DiskChange::Unchanged ||
                      e.image != BatchJournal::freeze(doc, e.draft->buffer))) {
            e.problem = "Split approval expired. Review the linked document again (F7).";
            continue;
        }
        if (!copy) e.can_recreate = false;
        const auto intent = copy ? nullptr : doc.unresolved;
        std::string path = e.selection ? e.selection->path : intent ? intent->target.path : doc.path;
        if (path.empty() || (copy && !e.selection)) {
            e.problem = copy ? "Choose a new name for the copy." : "Choose a filename before saving.";
            continue;
        }
        normalize_path(path);
        Directory dir(folder(path));
        if (!dir.valid() || access(dir.path.c_str(), W_OK | X_OK)) {
            e.problem = "Folder unavailable or not writable.";
            continue;
        }
        Destination disk(path);
        auto &target = targets.emplace_back(Target{&e, dir.id, disk.version, path.substr(path.rfind('/') + 1)});
        if (!same_generation(dir.id, disk.parent) || !dir.valid() ||
            (e.selection && !same_generation(dir.id, e.selection->parent))) {
            e.problem = "Destination folder changed or unavailable.";
            continue;
        }
        if (intent && intent->splits_link()) {
            std::string reason;
            auto state = reconcile(dir, *intent, reason);
            if (state == StoreResult::SyncPending && !split && bytes == intent->contents) continue;
            e.can_split = state == StoreResult::NotPublished && path == e.path && doc.can_split(disk) &&
                e.record.target.compare(doc) == DiskChange::Unchanged && bytes == intent->contents &&
                intent->submitted.text == e.draft->buffer.text &&
                intent->submitted.metadata() == e.draft->buffer.metadata() &&
                (!e.splitting || !e.staged.filesystem || same_version(e.staged, intent->staged));
            if (!e.can_split) e.problem = "Prepared split changed. Review or save a copy.";
            else if (!split) e.problem = "Confirm Split or save a copy.";
            continue;
        }
        if (split && (intent || e.selection || path != e.path || !doc.can_split(disk))) {
            e.problem = "File, links or folder changed. Review again or save a copy.";
            continue;
        }
        if (intent && intent->recreates()) {
            std::string reason;
            auto state = reconcile(dir, *intent, reason);
            e.can_recreate = state == StoreResult::NotPublished && bytes == intent->contents && path == e.path &&
                             same_generation(dir.id, e.record.target.parent);
            if (state == StoreResult::SyncPending && !recreate && bytes == intent->contents) continue;
            if (!e.can_recreate) e.problem = "Prepared recreation changed. Review or save a copy.";
            else if (!recreate) e.problem = "Deleted · Confirm Recreate or save a copy.";
            continue;
        }
        if (intent) {
            std::string reason;
            auto state = reconcile(dir, *intent, reason);
            if (state == StoreResult::InspectPending) e.problem = reason;
            else if (bytes != intent->contents) e.problem = "Finish the earlier revision first.";
            continue; // The temporary inode already exists.
        }
        if (!e.selection && (recreate || disk.state == FileResult::Missing)) {
            e.can_recreate = path == e.path && same_generation(dir.id, e.record.target.parent) &&
                disk.state == FileResult::Missing && doc.can_recreate(doc.inspect());
            if (!e.can_recreate || !recreate) {
                e.problem = e.can_recreate ? "Deleted · Choose Recreate, copy or skip." :
                                            "Cannot recreate: name or original folder changed.";
                continue;
            }
        } else if (e.selection) {
            if (e.selection->version || disk.state != FileResult::Missing || path == doc.path ||
                (doc.unresolved && path == doc.unresolved->target.path)) {
                e.problem = "Choose a new, unused filename.";
                continue;
            }
            if (auto reason = e.selection->conflict()) {
                e.problem = reason;
                continue;
            }
        } else {
            if (!same_generation(dir.id, doc.parent) || !same_folder_metadata(dir.path, doc.parent_info.identity)) {
                e.problem = "Original folder or its permissions changed.";
                continue;
            }
            const bool sync = doc.sync_pending;
            if (!sync && disk.state == FileResult::Ok && disk.expected.st_nlink != doc.identity.st_nlink) {
                e.problem = "Link count changed. Review again or save a copy.";
                continue;
            }
            const auto conflict = classify(disk, doc.saved, &doc.identity, sync);
            if (conflict == Conflict::MultipleLinks && doc.can_split(disk) &&
                e.record.target.compare(doc) == DiskChange::Unchanged) {
                e.can_split = true;
                if (!split) {
                    e.problem = "Split only this name, save a copy or skip.";
                    continue;
                }
            } else if (report_conflict(conflict, Phase::OpenDocument, e.problem)) continue;
            if (!same_version(disk.version, doc.version)) {
                e.problem = "File version changed on disk.";
                continue;
            }
            if (sync) {
                if (bytes != doc.saved) e.problem = "Sync the earlier revision first.";
                continue;
            }
            if (disk.expected.st_uid != geteuid() || disk.expected.st_gid != getegid()) {
                e.problem = "Saving would change file ownership.";
                continue;
            }
        }
        struct statfs fs{};
        if (fstatfs(dir.fd, &fs) || (!fs.f_frsize && !fs.f_bsize)) {
            e.problem = "Cannot check free space in this folder.";
            continue;
        }
        if (fs.f_flags & ST_RDONLY) {
            e.problem = "Read-only filesystem.";
            continue;
        }
        // SzpontOS ramfs reports zero totals because it has no fixed pools.
        if (!fs.f_blocks && !fs.f_files && fs.f_type == 0x858458f6) continue;
        // Charge each sibling separately, without crediting the old inode.
        auto volume = std::find_if(volumes.begin(), volumes.end(), [&](const Space &v) {
            return v.filesystem == dir.id.filesystem;
        });
        if (volume == volumes.end()) {
            volumes.push_back({dir.id.filesystem, fs.f_frsize ? fs.f_frsize : fs.f_bsize,
                               fs.f_bavail, fs.f_ffree});
            volume = volumes.end() - 1;
        }
        volume->available = std::min(volume->available, fs.f_bavail);
        volume->free_nodes = std::min(volume->free_nodes, fs.f_ffree);
        volume->blocks += bytes.size() / volume->unit + (bytes.size() % volume->unit != 0);
        ++volume->nodes;
        target.staged = true;
    }
    for (auto &t : targets) {
        for (auto &other : targets) {
            if (&t == &other) continue;
            // Distinct directory entries may share an inode. Only guarded
            // splits can target both; the first rename revokes the others.
            const bool aliases = t.entry->can_split && other.entry->can_split && same_version(t.file, other.file);
            if ((same_generation(t.parent, other.parent) && t.leaf == other.leaf) ||
                (!aliases && t.file.filesystem && same_generation(t.file, other.file))) {
                t.entry->problem = msg_id("Duplicate save destination. ") + message_part(t.entry->problem);
                break;
            }
        }
        if (!t.staged || !t.entry->problem.empty()) continue;
        for (const auto &v : volumes) {
            if (v.filesystem != t.parent.filesystem) continue;
            if (v.blocks > v.available) t.entry->problem = msg_id("Not enough disk space: ") +
                std::to_string(v.blocks) + msg_id(" blocks needed, ") + std::to_string(v.available) + msg_id(" free. ");
            if (v.nodes > v.free_nodes) t.entry->problem += msg_id("Not enough inodes: ") +
                std::to_string(v.nodes) + msg_id(" needed, ") + std::to_string(v.free_nodes) + msg_id(" free.");
        }
    }
    for (auto &e : entries) {
        if (e.choice == Choice::Split && !e.can_split) e.choice = Choice::Recheck;
        if (e.choice == Choice::Recheck && e.problem.empty())
            e.problem = "Last name left. Choose Original to save, copy or skip.";
    }
    needs_review = std::any_of(entries.begin(), entries.end(), [](const Entry &e) { return !e.problem.empty(); });
}

bool SaveBatch::confirm_creation(Entry &e, const Buffer &buffer, std::string &error) {
    if ((!e.record.copy && !e.recreation && !e.splitting) || !e.staged.filesystem || e.destination.empty()) return false;
    Directory parent(folder(e.destination));
    std::string contents, reason;
    if (!parent.valid() || !same_generation(parent.id, e.parent) || !e.record.target.boot ||
        (e.record.target.boot != boot_token() && !(e.parent.filesystem & (1UL << 63))) ||
        fsync(parent.fd) || !buffer.serialize(contents, reason)) return false;
    Destination copy(e.destination);
    if (copy.state != FileResult::Ok || !same_generation(copy.parent, e.parent) ||
        !same_version(copy.version, e.staged) || copy.before != contents) return false;
    if (e.splitting && (copy.expected.st_nlink != 1 || copy.expected.st_mode != e.record.target.mode ||
        copy.expected.st_uid != e.record.target.uid || copy.expected.st_gid != e.record.target.gid)) return false;
    e.record.saved = 1;
    e.state = State::Saved;
    e.image.clear();
    e.uncertain = false;
    write(error);
    return true;
}

// Reserve the suffix before clipping the stem, never inside a UTF-8 sequence.
static std::string rescue_name(std::string_view leaf, size_t limit, unsigned number) {
    std::string suffix = number == 1 ? "" : " (" + std::to_string(number) + ")";
    size_t dot = leaf.rfind('.');
    if (dot && dot != leaf.npos && leaf.size() - dot + suffix.size() + 4 <= limit) {
        suffix += leaf.substr(dot);
        leaf = leaf.substr(0, dot);
    }
    size_t n = std::min(leaf.size(), limit - suffix.size());
    while (n && n < leaf.size() && SzpontUI::Utf8::continuation(leaf[n])) --n;
    return std::string(leaf.substr(0, n)) + suffix;
}

// Both the picker and the last pre-publication check use the journal's
// revision, even if the tab has since been edited or closed.
static bool rescue_size(SaveBatch::Entry &e, Recovery &pin) {
    e.copy_problem.clear();
    e.output_bytes.reset();
    if (e.image.empty() && e.draft && !e.base) e.image = BatchJournal::freeze(e.draft->document, e.draft->buffer);
    if (!BatchJournal::thaw(e, pin) || fingerprint(pin.buffer.text) != e.record.text ||
        unsigned(pin.buffer.encoding) != e.record.encoding || unsigned(pin.buffer.preferred) != e.record.ending ||
        fingerprint(pin.buffer.metadata()) != e.record.metadata) {
        if (e.copy_problem.empty()) e.copy_problem = "Pinned revision unavailable";
        return false;
    }
    e.output_bytes = pin.buffer.serialized_size(e.copy_problem);
    return e.output_bytes.has_value();
}

// Before navigation the destination strings are unknown. Once a folder is
// pinned include every full path and round each simultaneous file separately.
static size_t rescue_workspace(const SaveBatch &plan, std::string_view prefix, size_t unit) {
    size_t manifest = 16; // Magic and checksum.
    for (const auto &e : plan.entries) {
        manifest += sizeof(SaveBatch::Record) + sizeof(BatchJournal::Extension) + e.path.size();
        if (e.included && !e.record.saved && !e.record.skipped) {
            manifest += e.image.size();
            if (!prefix.empty()) manifest += prefix.size() + e.copy_name.size();
        } else manifest += e.destination.size() + (plan.committed ? e.image.size() : 0);
    }
    auto units = [unit](size_t n) { return n / unit + (n % unit != 0); };
    return (plan.committed ? 1 : 2) * units(manifest) +
           units(intent_magic.size() + sizeof(ProfileIntent) + sizeof(unsigned long));
}

void SaveBatch::rescue(FileJob &job) {
    if (job.op == Operation::MeasureRescue) {
        for (size_t i = 0; i < entries.size(); ++i) {
            auto &e = entries[i];
            if (!e.included || e.record.saved || e.record.skipped) continue;
            Recovery pin;
            if (!rescue_size(e, pin)) { job.error = e.copy_problem; return; }
            job.output_bytes += *e.output_bytes;
            if (job.path.empty()) {
                job.batch_index = i;
                job.path = e.path.empty() ? "Untitled-" + std::to_string(i + 1) + ".txt" :
                    rescue_name(e.path.substr(e.path.rfind('/') + 1), NAME_MAX, 2);
                if (!e.copy_name.empty() && e.copy_name.find('/') == e.copy_name.npos &&
                    e.copy_name != "." && e.copy_name != "..") job.path = e.copy_name;
            }
        }
        if (job.path.empty()) job.error = "Include at least one pending document.";
        // Only a portable journal is guaranteed to share the chosen volume.
        // The staged sibling becomes the output by rename, not by copying.
        if (rescue_only) job.workspace_bytes = rescue_workspace(*this, {}, 1);
        return;
    }
    const bool publish = job.op == Operation::PublishRescue;
    ready_to_copy = false;
    capacity.clear();
    Directory dir(rescue_folder);
    struct statfs fs{};
    const auto prefix = rescue_folder == "/" ? rescue_folder : rescue_folder + "/";
    if (!dir.valid() || !same_generation(dir.id, rescue_parent) || access(dir.path.c_str(), W_OK | X_OK) ||
        fstatfs(dir.fd, &fs) || (fs.f_flags & ST_RDONLY) || (!fs.f_frsize && !fs.f_bsize)) {
        job.error = "Folder changed, inaccessible or read-only. Choose another folder.";
        return;
    }
    size_t overhead = rescue_only ? sizeof("/.szpontedit-rescue/.save-batch-XXXXXX") : sizeof("/.szpontedit-XXXXXX");
    if (dir.path.size() + overhead > PATH_MAX || (fs.f_namelen && fs.f_namelen < 18)) {
        job.error = "Folder path too long for staging. Choose a shorter path.";
        return;
    }
    const size_t limit = std::min<size_t>({PATH_MAX - 1 - prefix.size(), fs.f_namelen ? fs.f_namelen : NAME_MAX, NAME_MAX});
    const auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    uint64_t blocks = 0, nodes = 0;
    bool valid = true;
    std::vector<std::string> names;
    auto reserved = [&](const std::string &path) {
        return std::any_of(entries.begin(), entries.end(), [&](const Entry &other) {
            const auto *doc = other.base ? other.base.get() : other.draft ? &other.draft->document : nullptr;
            return other.path == path || (doc && doc->unresolved && doc->unresolved->target.path == path);
        });
    };
    for (size_t i = 0; i < entries.size(); ++i) {
        auto &e = entries[i];
        e.copy_problem.clear();
        if (e.record.saved || e.record.skipped || !e.included) continue;
        Recovery pin;
        if (!rescue_size(e, pin)) {
            valid = false;
            continue;
        }
        if (e.uncertain && e.record.copy) {
            if (confirm_creation(e, pin.buffer, job.error)) {
                if (!job.error.empty()) return;
                continue;
            }
            Directory old(folder(e.destination));
            if (!old.valid() || !same_generation(old.id, e.parent) || Destination(e.destination).state != FileResult::Missing) {
                e.copy_problem = "Previous copy unconfirmed. Check its destination first.";
                valid = false;
                continue;
            }
        }
        if (job.automatic && !publish && job.selection && job.batch_index == i) {
            e.copy_name = job.selection->path.substr(job.selection->path.rfind('/') + 1);
        } else if (job.automatic && !publish) {
            std::string leaf = e.path.empty() ? "Untitled-" + std::to_string(i + 1) + ".txt" : e.path.substr(e.path.rfind('/') + 1);
            if (e.record.copy && !e.destination.empty() && same_generation(e.parent, dir.id))
                leaf = e.destination.substr(e.destination.rfind('/') + 1);
            for (unsigned n = 1; n <= 10000; ++n) {
                e.copy_name = rescue_name(leaf, limit, n);
                if (reserved(prefix + e.copy_name) || std::find(names.begin(), names.end(), e.copy_name) != names.end()) continue;
                file_version_t existing{};
                if (szpont_lversion((prefix + e.copy_name).c_str(), &existing)) break;
            }
        }
        const auto &name = e.copy_name;
        const auto path = prefix + name;
        if (name.empty() || name == "." || name == ".." || name.size() > limit || name.find('/') != name.npos || !valid_name(path))
            e.copy_problem = "Invalid or too long filename";
        else if ((rescue_only && name == ".szpontedit-rescue") || reserved(path) || std::find(names.begin(), names.end(), name) != names.end())
            e.copy_problem = "Duplicate or original name";
        else if (auto reason = SzpontUI::FilePicker::SaveTarget{path, dir.id, std::nullopt}.conflict()) e.copy_problem = reason;
        names.push_back(name);
        valid &= e.copy_problem.empty();
        blocks += *e.output_bytes / unit + (*e.output_bytes % unit != 0);
        ++nodes;
    }
    // A portable queue needs its private directory, lease, current and
    // next manifest and the publication intent on this same volume.
    if (nodes && (rescue_only || (directory && directory->id.filesystem == dir.id.filesystem))) {
        const bool create_directory = rescue_only && !portable;
        blocks += rescue_workspace(*this, prefix, unit) + (create_directory ? 1 : 0);
        nodes += (committed ? 2 : 3) + (create_directory ? 2 : 0);
    }
    const bool unlimited = !fs.f_blocks && !fs.f_files && fs.f_type == 0x858458f6;
    capacity = std::to_string(blocks) + "/" + (unlimited ? "∞" : std::to_string(fs.f_bavail)) + msg_id(" blocks · ") +
               std::to_string(nodes) + "/" + (unlimited ? "∞" : std::to_string(fs.f_ffree)) + msg_id(" inodes (needed/free)");
    if (!unlimited && (blocks > fs.f_bavail || nodes > fs.f_ffree)) job.error = "Insufficient space. Exclude items or change folder.";
    if (!valid || !nodes || !job.error.empty()) return;
    if (!publish) { ready_to_copy = true; return; }

    if (rescue_only && !portable) {
        if (lock >= 0) close(std::exchange(lock, -1));
        pending = {};
        expected = {};
        portable = true;
        if (!acquire(false, job.error)) {
            portable = false;
            return;
        }
    }

    // Commit all approved names before staging the first sibling. Never bind
    // to the current editor buffer: it may already contain a later revision.
    for (auto &e : entries) {
        if (!committed && !e.included) {
            e.record.skipped = 1;
            e.recreation = e.splitting = e.recheck = false;
            e.image.clear();
        }
        if (e.record.saved || e.record.skipped || !e.included) continue;
        e.destination = prefix + e.copy_name;
        e.recreation = e.splitting = e.recheck = false;
        e.parent = dir.id;
        e.record.copy = 1;
        e.staged = {};
        e.uncertain = false;
    }
    if (!write(job.error)) {
        if (!committed && !portable && !pending.journal.filesystem) {
            rescue_only = true;
            job.error = message_part(job.error) + msg_id(". Recheck to use a journal in the rescue folder (Ctrl+Alt+R).");
        }
        return;
    }
    RecoveryStore store;
    job.rescue = true;
    for (job.batch_index = 0; job.batch_index < entries.size(); ++job.batch_index) {
        auto &e = entries[job.batch_index];
        if (e.record.saved || e.record.skipped || !e.included) continue;
        Recovery pin;
        Destination target(e.destination);
        if (!BatchJournal::thaw(e, pin) || target.state != FileResult::Missing || !same_generation(dir.id, target.parent)) {
            e.copy_problem = "Destination changed. Recheck before retrying.";
            break;
        }
        if (pin.document.save(target, pin.buffer, e.copy_problem, store, true, false, job) != StoreResult::Saved) break;
        complete(job);
        if (!job.batch_error.empty()) { job.error = job.batch_error; break; }
    }
}

void SaveBatch::inspect() {
    Allowance allowance;
    for (auto &e : entries) {
        auto &r = e.record;
        e.state = r.saved ? State::Saved : r.skipped ? State::Skipped : State::Unavailable;
        if (r.skipped || (r.saved && r.copy)) continue;
        if (portable) {
            // A removable journal never grants access to account sessions
            // or authority to replace an original path.
            auto pin = std::make_unique<Recovery>();
            std::string error;
            if (!BatchJournal::thaw(e, *pin) || r.text != fingerprint(pin->buffer.text) ||
                r.metadata != fingerprint(pin->buffer.metadata()) || !r.copy ||
                folder(e.destination) != rescue_folder || confirm_creation(e, pin->buffer, error)) continue;
            e.cost = recovery_cost(pin->document, pin->buffer);
            if (!allowance.take(e.cost)) continue;
            pin->detach();
            e.draft = std::move(pin);
            e.store = std::make_shared<RecoveryStore>();
            e.state = State::Pending;
            e.choice = Choice::Keep;
            continue;
        }
        auto store = std::make_shared<RecoveryStore>();
        auto draft = std::make_unique<Recovery>();
        std::string diagnostic;
        Document disk;
        disk.path = e.path;
        bool readable = !r.saved && !e.path.empty() && load_file(e.path, disk.saved, disk.identity, disk.version, disk.parent,
                                                      nullptr, &disk.parent_info) == FileResult::Ok;
        const bool reboot = r.target.boot != boot_token();
        const std::string session(r.session, sizeof(r.session));
        const bool claimed = store->claim(*draft, diagnostic, readable ? &disk : nullptr, false,
                                          reboot ? &r.target : nullptr, session, r.inode);
        if (!claimed) {
            // Never bypass a live lease. A retired session, on the other
            // hand, no longer owns the immutable batch revision.
            const char *home = std::getenv("HOME");
            if (r.saved || e.image.empty() || !home ||
                !original_absent(std::string(home) + "/.szpontedit-recovery/" + session)) continue;
        }
        auto matches = [&](const Buffer &b) {
            return r.text == fingerprint(b.text) && r.metadata == fingerprint(b.metadata()) &&
                   r.encoding == unsigned(b.encoding) && r.ending == unsigned(b.preferred);
        };
        const auto matches_split = [&](const Publication &intent) {
            return !e.splitting || (intent.splits_link() && intent.target.path == e.path &&
                same_generation(intent.target.parent, e.parent) && same_version(intent.target.version, r.target.version) &&
                intent.target.expected.st_nlink == r.target.links &&
                same_version(intent.staged, e.staged));
        };
        if (!r.saved && !e.image.empty()) {
            auto frozen = std::make_unique<Recovery>();
            if (!BatchJournal::thaw(e, *frozen) || !matches(frozen->buffer) ||
                fingerprint(frozen->document.saved) != r.target.hash) continue;
            const auto intent = draft->document.unresolved;
            const bool submitted = intent && matches_split(*intent) && matches(intent->submitted) && intent->target.path ==
                (e.destination.empty() ? e.path : e.destination);
            // Prefer the session's intent when available so its lease and
            // recovery slots are retired along with the completed save.
            if ((!(e.recreation || e.splitting) || !submitted || draft->publication != StoreResult::SyncPending) &&
                confirm_creation(e, frozen->buffer, diagnostic)) continue;
            // A missing pathname normally detaches a loose recovery. Rebind
            // only the pinned batch image to an independently verified parent.
            if (!readable && !r.copy && !e.path.empty() && r.target.boot &&
                (!reboot || (r.target.parent.filesystem & (1UL << 63)))) {
                Directory parent(folder(e.path));
                auto &original = frozen->document;
                if (parent.valid() && same_generation(parent.id, original.parent)) {
                    original.parent_info.capture(parent.fd);
                    const auto &info = original.parent_info;
                    const auto &id = info.identity;
                    e.can_recreate = id.st_ino == r.target.folder_inode && id.st_mode == r.target.folder_mode &&
                        id.st_uid == r.target.folder_uid && id.st_gid == r.target.folder_gid &&
                        info.type == r.target.type && info.volume == r.target.volume &&
                        original.can_recreate(original.inspect()) && !access(parent.path.c_str(), W_OK | X_OK) &&
                        (!intent || (submitted && intent->recreates() && draft->publication == StoreResult::NotPublished));
                    if (e.can_recreate && claimed && !intent && draft->detached_path == e.path && matches(draft->buffer)) {
                        draft->document = original;
                        draft->detached_path.clear();
                    }
                }
            }
            if (!claimed || draft->buffer.text != frozen->buffer.text ||
                draft->buffer.metadata() != frozen->buffer.metadata() ||
                (!submitted && (draft->document.path != e.path || draft->document.saved != frozen->document.saved))) {
                // Do not overwrite a newer loose draft with the older batch
                // image, even if it is the same file and the same tab.
                if (submitted && draft->publication == StoreResult::SyncPending && intent->archived) {
                    Directory parent(folder(intent->target.path));
                    if (parent.valid() && !fsync(parent.fd) && reconcile(parent, *intent, diagnostic) == StoreResult::SyncPending) {
                        r.saved = 1;
                        e.state = State::Saved;
                        e.image.clear();
                        write(diagnostic);
                        continue;
                    }
                }
                store = std::make_shared<RecoveryStore>();
                draft = std::move(frozen);
                e.fork_draft = true;
                if (readable && r.target.compare(disk) == DiskChange::Unchanged) {
                    draft->document.identity = disk.identity;
                    draft->document.parent = disk.parent;
                    draft->document.version = disk.version;
                    draft->document.parent_info = disk.parent_info;
                } else if (!e.can_recreate) {
                    if (!readable || reboot || !same_generation(disk.parent, r.target.parent)) draft->detach();
                    else draft->document.parent_info = disk.parent_info;
                }
            }
        }
        auto &doc = draft->document;
        auto &buffer = draft->buffer;
        const auto intent = doc.unresolved;
        const bool exact = matches(buffer);
        // Rename may have succeeded before the completion record was durable.
        // Only confirm the directory barrier here; never re-run publication.
        if (diagnostic.empty() && intent && matches_split(*intent) && intent->archived &&
            draft->publication == StoreResult::SyncPending && exact &&
            (e.image.empty() || intent->target.path == (e.destination.empty() ? e.path : e.destination)) &&
            intent->submitted.text == buffer.text && intent->submitted.metadata() == buffer.metadata()) {
            Directory parent(folder(intent->target.path));
            if (parent.valid() && !fsync(parent.fd) &&
                reconcile(parent, *intent, diagnostic) == StoreResult::SyncPending) {
                e.state = State::Saved;
                e.path = intent->target.path;
                if (!r.saved) {
                    r.saved = 1;
                    e.image.clear();
                    std::string error;
                    if (!write(error)) {
                        e.store = std::move(store);
                        continue;
                    }
                }
                // A crash after the manifest update but before retirement
                // must not also offer this same revision as a loose draft.
                store->remove(diagnostic);
                e.store = std::move(store);
                continue;
            }
        }
        if (r.saved) continue; // A newer draft belongs to ordinary recovery.
        e.cost = recovery_cost(doc, buffer);
        // The single in-flight intent is additional to the accepted tab budget.
        if (!allowance.take(e.cost)) continue;
        // Session headers omit timestamps and can predate a sibling's rename.
        // Restore metadata only from the exact journal and disk snapshots.
        const bool prepared_split = intent && intent->splits_link() && matches_split(*intent) &&
            draft->publication == StoreResult::NotPublished && same_version(intent->target.version, disk.version) &&
            same_generation(intent->target.parent, disk.parent) && same_metadata(intent->target.expected, disk.identity);
        if (((e.recheck && !intent) || prepared_split) && readable && exact && doc.path == e.path && doc.saved == disk.saved &&
            doc.same_identity(disk) && r.target.compare(disk) == DiskChange::Unchanged &&
            e.image == BatchJournal::freeze(doc, buffer)) {
            doc.identity = disk.identity;
            doc.version = disk.version;
            doc.parent = disk.parent;
            doc.parent_info = disk.parent_info;
            draft->disk.reset();
        }
        const bool unchanged = e.path.empty() ? doc.path.empty() && draft->detached_path.empty() :
            readable && doc.path == e.path && r.target.compare(disk) == DiskChange::Unchanged &&
            doc.saved == disk.saved && !draft->disk;
        if (intent && !r.copy) e.destination = intent->target.path;
        e.can_split = exact && unchanged && !r.copy && r.target.links > 1 && diagnostic.empty() &&
            doc.can_split(Destination(e.path)) && (!intent || (intent->splits_link() &&
            draft->publication == StoreResult::NotPublished && intent->submitted.text == buffer.text &&
            intent->submitted.metadata() == buffer.metadata() &&
            (!e.splitting || !e.staged.filesystem || same_version(e.staged, intent->staged))));
        if (exact && unchanged && !e.splitting && !e.can_split && !e.recreation && !e.uncertain &&
            (r.copy || (r.target.links <= 1 && (!intent || !intent->splits_link()))) &&
            !e.fork_draft && diagnostic.empty() && (!intent ||
            (draft->publication == StoreResult::NotPublished && intent->submitted.text == buffer.text &&
             intent->submitted.metadata() == buffer.metadata()))) {
            e.state = State::Pending;
            e.choice = e.recheck ? Choice::Keep : r.copy ? Choice::Copy : Choice::Resume;
        } else {
            if (readable || e.path.empty()) e.state = State::Changed;
            e.choice = e.can_split ? Choice::Keep : e.can_recreate ? Choice::Skip : Choice::Review;
        }
        draft->disk.reset(); // Compare always obtains a fresh image through F7.
        e.store = std::move(store);
        e.draft = std::move(draft);
    }
}

void SaveBatch::select(std::string &error) {
    issue = {};
    for (auto &e : entries) {
        if (e.record.saved || !e.base || !e.draft || e.choice == Choice::Skip ||
            (!e.fork_draft && e.choice != Choice::Review && e.choice != Choice::Keep)) continue;
        if (!e.store->checkpoint(*e.base, e.draft->buffer, error)) return;
        auto name = e.store->session_name();
        if (name.size() != sizeof(e.record.session)) {
            recovery_error(error, "batch session", EINVAL);
            return;
        }
        std::memcpy(e.record.session, name.data(), sizeof(e.record.session));
        e.record.inode = e.store->session_inode();
        e.fork_draft = false;
        if (e.choice == Choice::Review || e.choice == Choice::Keep) {
            e.base.reset();
            e.draft.reset();
        }
    }
    preflight();
    // Once the user has opted in, preserve the pinned revisions even when
    // the second capacity/permission check stops the plan before staging.
    if (needs_review && (committed || std::none_of(entries.begin(), entries.end(), [](const Entry &e) {
        return e.choice == Choice::Recreate || e.choice == Choice::Split;
    }))) return;
    for (auto &entry : entries) {
        if (entry.record.saved || entry.record.skipped || entry.fork_draft ||
            (committed && !entry.base && entry.choice == Choice::Skip)) continue;
        const bool recreate = entry.choice == Choice::Recreate;
        const bool split = entry.choice == Choice::Split;
        if (recreate != entry.recreation || split != entry.splitting) {
            entry.staged = {};
            entry.uncertain = false;
        }
        entry.recreation = recreate;
        entry.splitting = split;
        if (!needs_review || entry.choice != Choice::Recheck) entry.recheck = false;
        if (recreate || split) {
            entry.destination = entry.path;
            entry.parent = entry.record.target.parent;
            if (entry.base->unresolved) entry.staged = entry.base->unresolved->staged;
        } else if (entry.selection) {
            entry.destination = entry.selection->path;
            entry.parent = entry.selection->parent;
        } else if (entry.base && !entry.base->unresolved) {
            entry.destination.clear();
            entry.parent = {};
        }
        entry.record.skipped = entry.choice == Choice::Skip || entry.choice == Choice::Review || entry.choice == Choice::Keep;
        entry.record.copy = entry.choice == Choice::Copy;
        if (entry.record.skipped && !needs_review) entry.image.clear();
    }
    if (needs_review) {
        write(error);
        // The live picker can still undo a skip before the plan passes.
        for (auto &e : entries) if (e.base) e.record.skipped = 0;
        return;
    }
    if (!write(error)) return;
    // Only a second split on the same object can reopen live review.
    // Keep pending inputs for the next preflight (including space checks).
    bool aliases = false;
    for (const auto &e : entries) {
        if (e.record.saved || e.record.skipped || !e.splitting) continue;
        for (const auto &other : entries) {
            if (&other == &e) break;
            if (!other.record.saved && !other.record.skipped && other.splitting &&
                same_generation(e.record.target.version, other.record.target.version)) aliases = true;
        }
    }
    for (auto &e : entries) {
        if (aliases && !e.record.saved && !e.record.skipped) continue;
        e.draft.reset();
        e.base.reset();
    }
}

// Explicit Resume can adopt a merged buffer or a new document baseline.
// Bind it before the save creates an intent in the rolling recovery store.
bool SaveBatch::bind_revision(FileJob &job) {
    auto &entry = entries.at(job.batch_index);
    auto &r = entry.record;
    if (entry.recheck || entry.choice == Choice::Recheck) {
        job.result = StoreResult::Conflict;
        job.error = "Link count changed. Review again or save a copy.";
        return false;
    }
    if (r.saved || r.skipped) {
        job.error = "Queue entry already completed.";
        errno = EALREADY;
        return false;
    }
    const auto &doc = *job.base;
    const bool split = !job.rescue && entry.choice == Choice::Split;
    if (job.split_link || split) {
        const bool prepared = doc.unresolved && doc.unresolved->splits_link() &&
            doc.unresolved->target.path == entry.path && same_generation(doc.unresolved->target.parent, entry.parent) &&
            same_version(doc.unresolved->target.version, r.target.version) &&
            doc.unresolved->target.expected.st_nlink == r.target.links &&
            same_version(entry.staged, doc.unresolved->staged) &&
            doc.unresolved->submitted.text == job.buffer.text &&
            doc.unresolved->submitted.metadata() == job.buffer.metadata();
        // Once the rename succeeds the old inode is no longer at this path.
        // Only allow finish_publication to verify the successor and sync it.
        if (prepared && entry.splitting && job.path == entry.destination &&
            same_generation(entry.parent, job.target->parent) &&
            same_version(entry.staged, job.target->version) && job.target->before == doc.unresolved->contents) {
            job.document.publication_barrier = true;
            return true;
        }
        if (!split || !entry.splitting || !entry.can_split || (!job.split_link && !prepared) ||
            entry.path != job.path || entry.destination != job.path || !doc.can_split(*job.target) ||
            !same_version(r.target.version, job.target->version) || r.target.links != job.target->expected.st_nlink ||
            !same_generation(entry.parent, job.target->parent) || r.target.compare(doc) != DiskChange::Unchanged ||
            r.revision != job.revision || r.inode != job.store->session_inode() ||
            entry.image != BatchJournal::freeze(doc, job.buffer) || job.superseded()) {
            job.result = StoreResult::Conflict;
            job.error = "Split approval expired. Review the linked document again (F7).";
            return false;
        }
        // A generic Resume must never adopt a different revision for a split.
        return !failed || write(job.error);
    }
    const bool recreating = !job.rescue && (job.recreate || (entry.choice == Choice::Recreate &&
        doc.unresolved && doc.unresolved->recreates()));
    if (recreating && (entry.choice != Choice::Recreate || !entry.recreation || job.path != entry.path ||
        !same_generation(entry.parent, job.target->parent) || !same_generation(entry.parent, doc.parent))) {
        job.error = "Recreation requires confirmation for the original folder.";
        return false;
    }
    if (!failed && !entry.splitting && entry.recreation == recreating && r.copy == job.rescue &&
        r.revision == job.revision && r.inode == job.store->session_inode() &&
        r.text == fingerprint(job.buffer.text) && r.metadata == fingerprint(job.buffer.metadata()) &&
        entry.path == doc.path && same_version(r.target.version, doc.version) &&
        (entry.destination.empty() ? entry.path : entry.destination) == job.path) return true;
    // A merge on Resume can grow the accepted image. Keep the previous
    // journal recoverable if the new revision no longer fits alongside it.
    const size_t cost = recovery_cost(doc, job.buffer);
    Allowance allowance;
    for (const auto &other : entries) {
        if (other.record.saved || other.record.skipped) continue;
        if (!allowance.take(&other == &entry ? cost : other.cost)) {
            job.error = "Revision exceeds batch recovery space. Skip and save separately.";
            return false;
        }
    }
    if (!job.store->checkpoint(doc, job.buffer, job.error)) {
        job.issue.account(SavePhase::Recovery, errno, cost);
        return false;
    }
    entry.cost = cost;
    const auto name = job.store->session_name();
    if (name.size() != sizeof(r.session)) return recovery_error(job.error, "batch session", EINVAL);
    std::memcpy(r.session, name.data(), sizeof(r.session));
    r.inode = job.store->session_inode();
    r.target = SessionBase::capture(doc);
    r.revision = job.revision;
    r.text = fingerprint(job.buffer.text);
    r.metadata = fingerprint(job.buffer.metadata());
    r.encoding = unsigned(job.buffer.encoding);
    r.ending = job.buffer.preferred;
    r.copy = job.rescue;
    entry.recreation = recreating;
    entry.splitting = false;
    entry.path = doc.path;
    entry.destination = job.path;
    entry.parent = job.target->parent;
    entry.image = BatchJournal::freeze(doc, job.buffer);
    entry.staged = recreating && doc.unresolved ? doc.unresolved->staged : file_version_t{};
    return write(job.error);
}

bool SaveBatch::stage_creation(FileJob &job, const Publication &attempt, std::string &error) {
    auto &entry = entries.at(job.batch_index);
    entry.destination = attempt.target.path;
    entry.parent = attempt.target.parent;
    entry.staged = attempt.staged;
    entry.uncertain = true;
    entry.record.copy = job.rescue;
    entry.recreation = attempt.recreates();
    entry.splitting = attempt.splits_link();
    return write(error);
}

void SaveBatch::recheck_aliases(const Entry &published) {
    const auto &old = published.record.target;
    for (auto &e : entries) {
        auto &r = e.record;
        if (r.saved || r.skipped || !e.splitting || !same_generation(old.version, r.target.version)) continue;
        needs_review = true;
        e.choice = Choice::Recheck;
        e.can_split = false;
        e.problem = "File, links or folder changed. Review again or save a copy.";
        // Never retarget a prepared temporary file. A fresh approval can
        // only cover the expected one-link decrement and identical bytes.
        if (e.staged.filesystem || !e.base || !e.draft || e.base->unresolved ||
            !same_version(old.version, r.target.version) || old.links != r.target.links) continue;
        Destination now(e.path);
        const auto &before = *e.base;
        if (now.state != FileResult::Ok || !same_generation(now.version, old.version) ||
            !same_generation(now.parent, r.target.parent) || !same_folder_metadata(folder(e.path), before.parent_info.identity) ||
            !same_file(now.expected, before.identity) || !same_ownership(now.expected, before.identity) ||
            now.expected.st_mode != old.mode || now.expected.st_nlink != old.links - 1 || now.before != before.saved ||
            now.expected.st_mtim.tv_sec != old.modified.tv_sec || now.expected.st_mtim.tv_nsec != old.modified.tv_nsec) continue;
        auto next = std::make_shared<Document>(before);
        next->identity = now.expected;
        next->version = now.version;
        next->parent = now.parent;
        r.target = SessionBase::capture(*next);
        e.base = std::move(next);
        e.splitting = false;
        e.recheck = true;
        e.can_split = e.base->can_split(now);
        e.problem = r.target.links == 1 ? "Last name left. Choose Original to save, copy or skip." :
                                         "Link count changed. Confirm Split again or save a copy.";
    }
}

void SaveBatch::complete(FileJob &job) {
    auto &entry = entries.at(job.batch_index);
    if (job.op == Operation::SkipBatch) {
        if (entry.uncertain) return;
        entry.record.skipped = 1;
    } else {
        entry.record.saved = 1;
        entry.uncertain = false;
        if (!job.rescue) entry.path = job.document.path;
        entry.state = State::Saved;
        if (entry.splitting && !job.rescue) recheck_aliases(entry);
    }
    if (job.op == Operation::Save || job.op == Operation::SkipBatch) {
        entry.draft.reset();
        entry.base.reset();
    }
    entry.image.clear();
    if (!write(job.batch_error)) {
        job.issue = {errno, SavePhase::Batch, directory->path, directory->id, pending.bytes.size()};
        if (job.op == Operation::Save) job.issue.publication = PublicationState::Durable;
    }
}

namespace {
// The journal is written before the first visible rename. Its phase can be
// inferred from the two guarded names, including a crash inside publication.
struct MoveRecord {
    file_version_t source{}, parent{}, destination{}, copy{};
    struct stat from_folder{}, to_folder{};
    unsigned long boot{}, hash{}, length{};
    char suffix[6]{};

    bool copying() const { return parent.filesystem != destination.filesystem; }
    std::string stage(const MoveRequest &m) const {
        return folder(m.to) + "/.szpontedit-" + std::string(suffix, sizeof(suffix));
    }
    bool read(const Directory &dir, MoveRequest &m) {
        int fd = openat(dir.fd, "move", O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
        if (fd < 0) return errno == ENOENT;
        std::string bytes;
        bool ok = read_checked(fd, m.journal, "SZEDMOV1", sizeof(*this) + 8192, bytes);
        close(fd);
        if (!ok || bytes.size() <= 8 + sizeof(*this)) return false;
        std::memcpy(this, bytes.data() + 8, sizeof(*this));
        bytes.erase(0, 8 + sizeof(*this));
        if (length >= bytes.size() || !boot || !source.filesystem || !copy.filesystem ||
            parent.filesystem != source.filesystem || destination.filesystem != copy.filesystem ||
            !S_ISDIR(from_folder.st_mode) || !S_ISDIR(to_folder.st_mode) ||
            (!copying() && !same_version(source, copy)) ||
            (copying() && std::string_view(suffix, sizeof(suffix)).find_first_not_of(
                "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789") != std::string_view::npos)) return false;
        m.from = bytes.substr(0, length);
        m.to = bytes.substr(length);
        return session_path(m.from) && session_path(m.to) && m.from != m.to;
    }
    bool write(const Directory &dir, const file_version_t &lease, MoveRequest &m) {
        length = m.from.size();
        std::string bytes("SZEDMOV1");
        bytes.append(reinterpret_cast<const char *>(this), sizeof(*this));
        bytes += m.from + m.to;
        ProfileWrite p;
        if (!publish_profile(dir, "move", bytes, {}, lease, p)) return false;
        m.journal = p.published;
        return true;
    }
};

void move_document(FileJob &job) {
    auto &m = job.move;
    auto fail = [&](MoveResult result, const std::string &message) {
        m.result = result;
        job.error = message;
        return true; // Handled; the account lock may be released.
    };
    auto conflict = [&] { return fail(MoveResult::Conflict, "Move conflict: file or folder changed. Buffer kept."); };
    bool ok = with_profile_lock("move", [&](const Directory &dir, const file_version_t &lease) {
        MoveRecord record{};
        MoveRequest pending;
        if (!record.read(dir, pending)) return fail(MoveResult::Conflict, "Cannot verify the pending move journal.");
        if (job.op == Operation::CheckMove) {
            m = std::move(pending);
            if (m.journal.filesystem) job.path = original_absent(m.from) ? m.to : m.from;
            return true;
        }
        const bool resume = m.journal.filesystem;
        if (!same_version(m.journal, pending.journal) || (resume && (m.from != pending.from || m.to != pending.to)))
            return fail(MoveResult::Conflict, "Move queue changed. Choose Rename / Move again.");
        const auto journal = dir.path + "/move", lock = journal + ".lock";
        auto clear = [&] { return dir.publish(journal, nullptr, m.journal, nullptr, &lock, &lease) && !fsync(dir.fd); };
        if (resume && m.keep) {
            // A crash before publication may have left only the hidden stage.
            // Never remove either visible name, or a substitute for the stage.
            if (record.copying() && record.boot == boot_token() && original_absent(m.to)) {
                Directory target(folder(m.to));
                file_version_t original{};
                if (same_generation(target.id, record.destination) &&
                    !szpont_lversion(m.from.c_str(), &original) && same_version(original, record.source) &&
                    target.publish(record.stage(m), nullptr, record.copy)) fsync(target.fd);
            }
            if (!clear()) return fail(MoveResult::SyncPending, "Files kept. Move journal cleanup unconfirmed.");
            m.result = MoveResult::Kept;
            return true;
        }
        const auto &base = *job.base;
        if (base.preview || base.sync_pending || base.unresolved || !base.version.filesystem ||
            replacement_conflict(base.identity) != Conflict::None)
            return fail(MoveResult::Conflict, "Move requires a regular, single-link document with no pending save.");
        if (!resume) {
            if (!job.selection || job.selection->version || job.selection->conflict()) return conflict();
            m.from = base.path;
            m.to = job.selection->path;
            if (!session_path(m.from) || !session_path(m.to) || m.from == m.to) return conflict();
        }
        Directory from(folder(m.from)), to(folder(m.to));
        if (!from.valid() || !to.valid() || same_generation(dir.id, from.id) || same_generation(dir.id, to.id))
            return conflict();
        if (!resume) {
            if (!same_generation(base.parent, from.id) || !same_version(job.selection->parent, to.id) ||
                base.inspect().change != DiskChange::Unchanged || !original_absent(m.to)) return conflict();
            record.source = record.copy = base.version;
            record.parent = from.id;
            record.destination = to.id;
            record.hash = fingerprint(base.saved);
            record.boot = boot_token();
            if (!record.boot || fstat(from.fd, &record.from_folder) || fstat(to.fd, &record.to_folder)) return conflict();
        }
        const bool source_tab = base.path == m.from && same_version(base.version, record.source) &&
                                same_generation(base.parent, record.parent);
        const bool target_tab = base.path == m.to && same_version(base.version, record.copy) &&
                                same_generation(base.parent, record.destination);
        if ((!source_tab && !target_tab) || fingerprint(base.saved) != record.hash ||
            (record.boot != boot_token() && (!(record.parent.filesystem >> 63) || !(record.destination.filesystem >> 63))) ||
            !same_generation(from.id, record.parent) || !same_generation(to.id, record.destination)) return conflict();
        if (base.dirty(job.buffer) && !job.store->checkpoint(base, job.buffer, job.recovery_error))
            return fail(MoveResult::Failed, msg_id("Move stopped: ") + message_part(job.recovery_error));

        const bool cross = record.copying();
        std::string stage;
        if (!resume && cross) {
            // Copy the immutable encoded disk bytes, never the unsaved widget.
            Destination metadata;
            metadata.path = m.to;
            metadata.state = FileResult::Ok;
            metadata.expected = base.identity;
            metadata.parent = to.id;
            Publication prepared;
            auto result = prepare_file(to, metadata, base.saved, {}, prepared, job.error);
            if (result != StoreResult::NotPublished) {
                m.result = result == StoreResult::Conflict ? MoveResult::Conflict : MoveResult::Failed;
                return true;
            }
            stage = prepared.temporary;
            record.copy = prepared.staged;
            std::memcpy(record.suffix, stage.data() + stage.size() - sizeof(record.suffix), sizeof(record.suffix));
            if (fsync(to.fd) || fversion(to.fd, &record.destination)) {
                to.publish(stage, nullptr, record.copy);
                return fail(MoveResult::Failed, "Cannot sync staged copy. Source kept.");
            }
        } else if (cross) stage = record.stage(m);
        auto running = ExportProgress::Running;
        if (!job.range->state.compare_exchange_strong(running, ExportProgress::Publishing)) {
            if (!resume && cross) to.publish(stage, nullptr, record.copy);
            return fail(MoveResult::Cancelled, "Move cancelled. Documents unchanged.");
        }
        if (!resume && !record.write(dir, lease, m)) {
            if (cross) to.publish(stage, nullptr, record.copy);
            return fail(MoveResult::Failed, "Cannot persist move journal. Source kept.");
        }
        auto matches = [](const std::string &path, const file_version_t &expected) {
            file_version_t now{};
            return !szpont_lversion(path.c_str(), &now) && same_version(now, expected);
        };
        auto guarded = [&] {
            return dir.valid() && dir.private_folder() && matches(lock, lease) && matches(journal, m.journal) &&
                   from.valid() && to.valid() && same_folder_metadata(from.path, record.from_folder) &&
                   same_folder_metadata(to.path, record.to_folder);
        };
        // The epoch binds the other parent and all path lookups to the
        // filesystem's locked version check. A null target token means absent.
        if (!resume || original_absent(m.to)) {
            int cause = EAGAIN;
            for (int i = 0; i < 4; ++i) {
                auto epoch = szpont_tree_epoch();
                if (!source_tab || !guarded() || !matches(from.path, from.id) ||
                    !matches(to.path, resume ? to.id : record.destination) || !original_absent(m.to) ||
                    base.inspect().change != DiskChange::Unchanged) break;
                int rc = cross ? szpont_publish_sibling(stage.c_str(), m.to.c_str(), &record.copy, nullptr,
                                                        resume ? &to.id : &record.destination, epoch)
                               : szpont_publish_tree(m.from.c_str(), m.to.c_str(), &record.source, &to.id, epoch);
                cause = rc ? errno : 0;
                if (cause != EAGAIN || epoch == szpont_tree_epoch()) break;
            }
            if (cause && !matches(m.to, record.copy)) {
                if (!resume && matches(m.from, record.source) && (!cross || to.publish(stage, nullptr, record.copy))) clear();
                if (cause == EAGAIN || cause == EEXIST || cause == ENOENT) return conflict();
                return fail(MoveResult::Failed, msg_id("Move failed: ") + system_diagnostic(cause));
            }
        }
        auto partial = [&] { return fail(MoveResult::Partial, "Move incomplete. Rename / Move: retry or keep both files."); };
        auto sync_pending = [&] { return fail(MoveResult::SyncPending, "Move durability unconfirmed. Retry Rename / Move."); };
        if (!guarded() || !matches(m.to, record.copy)) return partial();
        const bool published_durably = !fsync(to.fd);
        if (!published_durably && cross && !original_absent(m.from)) return sync_pending();
        auto &next = job.document;
        next.path = m.to;
        if (!cross && source_tab) {
            job.inspection = next.follow_move(base, to.id, nullptr, job.error);
            if (!job.error.empty() || job.inspection.change != DiskChange::Unchanged) return partial();
        } else {
            next = base;
            next.path = m.to;
            if (load_file(m.to, next.saved, next.identity, next.version, next.parent, nullptr, &next.parent_info) != FileResult::Ok ||
                !same_metadata(next.identity, base.identity) || next.saved != base.saved) return partial();
        }
        if (!same_generation(next.parent, to.id) || !same_version(next.version, record.copy)) return partial();
        if (cross && !original_absent(m.from)) {
            if (!source_tab || !published_durably) return partial();
            for (int i = 0; i < 4; ++i) {
                auto epoch = szpont_tree_epoch();
                if (!guarded() || !matches(from.path, from.id) || next.inspect().change != DiskChange::Unchanged ||
                    base.inspect().change != DiskChange::Unchanged) return partial();
                if (!szpont_publish_sibling(m.from.c_str(), nullptr, &record.source, nullptr, &from.id, epoch)) break;
                if (errno != EAGAIN || epoch == szpont_tree_epoch()) break;
            }
        }
        if (!original_absent(m.from) || !guarded() || next.inspect().change != DiskChange::Unchanged) return partial();
        const bool durable = published_durably && !fsync(from.fd) && from.valid() && to.valid();
        if (source_tab) {
            m.rebound = std::make_shared<Document>(std::move(next));
            job.store->moved(job.base, m.rebound);
            if (base.dirty(job.buffer) && !job.store->publish(*m.rebound, job.buffer, job.recovery_error))
                return fail(MoveResult::Partial, msg_id("Moved; draft update failed. ") + message_part(job.recovery_error));
        }
        if (!durable || !clear()) return sync_pending();
        m.result = MoveResult::Moved;
        return true;
    });
    if (!ok) fail(MoveResult::Failed, "Cannot access the private move journal.");
}
} // namespace

RevealRequest::~RevealRequest() {
    if (input >= 0) close(input);
}

void RevealRequest::prepare(std::string &error) {
    // Prepare the whole payload before exec: no pipe backpressure or partial list.
    constexpr size_t max_bytes = 512 * 1024; // xdg-open --files0-from limit
    std::string bytes;
    for (auto &entry : entries) {
        if (entry.problem) continue;
        const auto &doc = *entry.document;
        const auto &path = doc.path;
        if (path.empty()) entry.problem = "Document has no file name";
        else if (path.front() != '/' || path.size() >= PATH_MAX || path.find('\0') != path.npos)
            entry.problem = "Invalid document path";
        else if (doc.unresolved || doc.sync_pending || doc.publication_barrier)
            entry.problem = "Save resolution pending";
        else switch (doc.inspect().change) {
        case DiskChange::Unchanged: break;
        case DiskChange::Deleted: entry.problem = "File was deleted"; break;
        case DiskChange::Unavailable: entry.problem = "File is unavailable"; break;
        case DiskChange::Folder: entry.problem = "Folder changed or is unavailable"; break;
        default: entry.problem = "Disk change needs review"; break;
        }
        if (entry.problem) continue;
        if (path.size() + 1 > max_bytes - bytes.size()) {
            error = "Selection too large for xdg-open. Choose fewer documents.";
            return;
        }
        bytes += path;
        bytes += '\0';
        ++ready;
    }
    if (bytes.empty()) return;

    input = memfd_create("szpontedit-reveal", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    auto fail = [&]() { error = "Cannot prepare file locations for xdg-open."; };
    if (input < 0) return fail();
    if (input == STDIN_FILENO) {
        int copy = fcntl(input, F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
        if (copy < 0) return fail();
        close(input);
        input = copy;
    }
    for (size_t offset = 0; offset < bytes.size();) {
        auto n = write(input, bytes.data() + offset, bytes.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail();
        offset += n;
    }
    constexpr unsigned long seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;
    if (fcntl(input, F_ADD_SEALS, seals) < 0 || lseek(input, 0, SEEK_SET) < 0) fail();
}

// Reuse a picker approval only for the exact snapshot it described. Once an
// intent exists, the two names in that intent supersede the picker token.
static bool resume_save(FileJob &job) {
    auto &issue = job.issue;
    const bool sync_only = issue.publication == PublicationState::SyncPending;
    issue.cause = 0;
    job.result = StoreResult::Conflict;
    job.error = "Destination changed. Review before saving again.";
    auto &expected = *job.target;
    Directory dir(folder(job.path));
    if (!dir.valid() || !same_generation(dir.id, expected.parent)) return false;
    if (job.batch) {
        auto &entry = job.batch->entries.at(job.batch_index);
        if (entry.record.saved || entry.record.skipped) return false;
    }
    const auto intent = job.rescue ? job.copy_intent : job.base->unresolved;
    if (intent) {
        bool changed = false;
        auto state = reconcile(dir, *intent, job.error, &changed);
        if (state == StoreResult::InspectPending) {
            if (job.rescue) return false;
            // Retire a superseded intent only after persisting the live draft.
            // Never treat an unreadable stage or a missing mount as a conflict.
            if (!changed && sync_only && !fsync(dir.fd)) {
                Destination now(job.path), stage(intent->temporary);
                changed = stage.state == FileResult::Missing && same_generation(now.parent, dir.id) &&
                    (now.state == FileResult::Missing || (now.state == FileResult::Ok && !same_version(now.version, intent->staged)));
            }
            if (!changed) return false;
            Document draft = *job.base;
            draft.unresolved.reset();
            draft.sync_pending = draft.publication_barrier = false;
            draft.recovered = true;
            if (!job.store->publish(draft, job.buffer, job.error)) {
                issue.account(SavePhase::Recovery, errno, SaveBatch::recovery_cost(draft, job.buffer));
                return false;
            }
            if (dir.publish(intent->temporary, nullptr, intent->staged)) fsync(dir.fd);
            if (intent->archive) discard_stage("versions", *intent->archive);
            job.detached_intent = true;
            job.document = std::move(draft);
            job.error = "Destination changed. Local draft kept.";
            return false;
        }
        if (sync_only && state != StoreResult::SyncPending) return false;
        if (job.rescue) {
            issue = {0, SavePhase::Publish, dir.path, dir.id, 0, PublicationState::Prepared};
            if (state == StoreResult::NotPublished && (job.superseded() || access(dir.path.c_str(), W_OK | X_OK))) {
                if (!job.superseded()) issue.cause = errno;
                job.error = "Document or write access changed. Review the copy destination.";
                return false;
            }
            if (state == StoreResult::NotPublished && !dir.publish(intent->temporary, job.path.c_str(), intent->staged)) {
                issue.cause = errno;
                job.result = StoreResult::Rejected;
                return false;
            }
            if (reconcile(dir, *intent, job.error) != StoreResult::SyncPending) return false;
            job.result = sync_document(dir, job.error, issue);
            if (job.result == StoreResult::Saved) {
                if (reconcile(dir, *intent, job.error) != StoreResult::SyncPending) job.result = StoreResult::Conflict;
                else if (job.batch) job.batch->complete(job);
            }
            return false;
        }
        job.selection.reset();
        job.reviewed.reset();
        job.split_link = job.recreate = false;
        job.external.reset();
    } else {
        if (sync_only && (job.rescue || !job.base->sync_pending || job.path != job.base->path)) return false;
        Destination now(job.path);
        if (!job.rescue && job.path != job.base->path && now.state == FileResult::Ok && same_generation(now.parent, expected.parent))
            job.compare_source = SzpontUI::FilePicker::OpenFile{job.path, now.version, now.parent};
        if (!same_generation(now.parent, expected.parent) || now.state != expected.state ||
            (now.state != FileResult::Missing && (now.state != FileResult::Ok || !same_version(now.version, expected.version) ||
             !same_file(now.expected, expected.expected) || !same_metadata(now.expected, expected.expected) || now.before != expected.before)))
            return false;
        if (job.path == job.base->path && !same_folder_metadata(dir.path, job.base->parent_info.identity)) return false;
        job.compare_source.reset();
        // Our own failed sibling creation changes the directory counter.
        // Refresh only that counter after checking identity and permissions.
        if (job.split_link && job.reviewed && same_generation(job.reviewed->parent, dir.id)) job.reviewed->parent = dir.id;
        if (job.recreate || job.split_link) job.target.reset(); // Re-run the guarded operation's own checks.
    }
    job.result = StoreResult::Rejected;
    job.error.clear();
    return true;
}

void FileJob::run() {
    if (superseded()) {
        result = StoreResult::Conflict;
        error = "Document changed. Choose the destination again.";
        return;
    }
    if (op == Operation::Save && resuming && !resume_save(*this)) return;
    if (external && !(base->inspect() == *external)) {
        if (op == Operation::Save) result = StoreResult::Conflict;
        error = "Disk changed again. Review disk changes again.";
        return;
    }
    if (discard_profile) {
        if (session) return session->stop_tracking();
        if (op == Operation::RecoverProfile || op == Operation::LoadPreferences) return;
        const bool defaults = op == Operation::SavePreferences || op == Operation::ResetPreferences;
        const char *name = defaults ? "preferences" : op == Operation::ClearVersions ? "versions" : "recent";
        discard_stage(name, profile);
        if (defaults) {
            FileJob reload(Operation::LoadPreferences, 0, 0);
            preferences = preferences_operation(reload) ? reload.preferences : previous_preferences;
        }
        return;
    }
    auto failed_profile = [&](const char *name) {
        if (profile.state == RecoveryState::Ready) profile.state = RecoveryState::Unpublished;
        if (error.empty()) {
            if (op == Operation::LoadPreferences || op == Operation::ListVersions || op == Operation::ListArchive ||
                op == Operation::ReadVersion || op == Operation::RestoreVersion || version_preview || op == Operation::ListRecent ||
                op == Operation::RefreshRecent)
                error = msg_id(name) + msg_id(": cannot read profile. ") + system_diagnostic(errno ? errno : EIO);
            else error = profile_error(name, profile.state, errno);
        }
    };
    switch (op) {
    case Operation::MeasureSave: {
        if (range) {
            document = *base;
            PageReader reader(document);
            if (!reader.valid() || base->inspect().change != DiskChange::Unchanged) error = stale_preview;
            else if (stream_range(reader, *range, -1, RangePass::Measure, output_bytes, error) &&
                     (!reader.valid() || base->inspect().change != DiskChange::Unchanged)) error = stale_preview;
            break;
        }
        if (const auto &attempt = base->unresolved)
            different_prepared = attempt->submitted.text != buffer.text || attempt->submitted.metadata() != buffer.metadata();
        bool unsupported;
        if (auto size = buffer.serialized_size(error, &unsupported)) output_bytes = *size;
        else if (unsupported) result = StoreResult::Unrepresentable;
        break;
    }
    case Operation::CheckSpace:
        error = issue.capacity();
        break;
    case Operation::RetryManifest:
        // The file is already durable. Only advance the manifest barrier.
        if (!batch->write(batch_error))
            issue = {errno, SavePhase::Batch, batch->directory->path, batch->directory->id,
                     batch->pending.bytes.size(), PublicationState::Durable};
        break;
    case Operation::CheckMove:
    case Operation::Move:
        return move_document(*this);
    case Operation::LoadBatch:
        if (batch->acquire(true, error)) {
            batch->inspect();
            if (batch->write(error, true) && !batch->committed) batch->entries.clear();
        }
        if (batch->portable && batch->entries.empty() && error.empty()) error = "No unfinished rescue found in this folder.";
        break;
    case Operation::MeasureRescue:
    case Operation::CheckRescue:
    case Operation::PublishRescue:
        batch->rescue(*this);
        break;
    case Operation::PrepareBatch:
        batch->prepare(error);
        if (!error.empty()) batch->issue.account(SavePhase::Batch, errno, batch->pending.bytes.size());
        break;
    case Operation::SelectBatch:
        batch->select(error);
        if (!error.empty()) batch->issue.account(SavePhase::Batch, errno, batch->pending.bytes.size());
        break;
    case Operation::SkipBatch:
        batch->complete(*this);
        break;
    case Operation::EndBatch:
        batch->write(batch_error, true);
        close(std::exchange(batch->lock, -1));
        break;
    case Operation::RecoverProfile:
        if (!with_profile_lock(path, [&](const Directory &dir, const file_version_t &lease) {
                return recover_profile(dir, path, lease, profile);
            }, false)) failed_profile(path.c_str());
        break;
    case Operation::EditRange:
        if (!base || !base->preview || !cancelled) { error = "No active preview."; break; }
        edit_range(*this);
        break;
    case Operation::Page:
        if (!base || !base->preview) { error = "No active preview."; break; }
        page_job(*this);
        if (base->inspect().change != DiskChange::Unchanged) error = stale_preview;
        break;
    case Operation::PreviewPatch:
        return preview_patch(*this);
    case Operation::ExportPatch:
        result = export_patch(*this);
        break;
    case Operation::Collection:
        result = export_collection(*this);
        break;
    case Operation::Reveal:
        return reveal->prepare(error);
    case Operation::Export: {
        if (!base || !base->preview || !selection || !range || range->first >= range->end)
            error = "Invalid preview range.";
        else result = export_range(*this);
        break;
    }
    case Operation::SearchTabs:
        search->run();
        break;
    case Operation::ListVersions:
    case Operation::ListArchive:
    case Operation::ReadVersion:
    case Operation::RestoreVersion:
    case Operation::ClearVersions:
        if (!RecoveryStore::versions(*this)) failed_profile("Versions");
        break;
    case Operation::StageNano:
        if (!nano_store->stage_nano(*this) && error.empty()) error = "Cannot prepare private nano recovery files.";
        break;
    case Operation::ReadNano: {
        buffer = *nano_base;
        const auto &before = nano_base->text;
        if (!nano_store->read_nano(buffer, start_line, start_column, error) && error.empty())
            error = "nano file changed while reading. Recovery kept.";
        // nano can report a successful exit after the user abandons a
        // failed in-place write. Never auto-import a possible short write.
        if (error.empty()) {
            struct statfs fs{};
            confirm = (buffer.text.size() < before.size() && !before.compare(0, buffer.text.size(), buffer.text)) ||
                      statfs(path.c_str(), &fs) || (fs.f_blocks && !fs.f_bavail);
        }
        break;
    }
    case Operation::ApplyDocument:
        if (project_patch) {
            if (!project_patch->apply(*this) && error.empty()) error = "Cannot apply the selected changes.";
        } else if (nano_base) {
            if (!nano_store->nano_current()) error = "nano result changed. Recovery kept.";
            else if (!assemble(*this) && error.empty()) error = "Resolve all conflicts and keep the merged file within 2 MiB.";
        } else if (selection_target) {
            if (!transfer(*this)) error = "Cannot apply the selected changes.";
            else {
                std::swap(buffer, *selection_target);
                prepare_insertion(*this, *selection_target);
            }
        } else if (!(patch ? patch->apply(*this) : transfer(*this)) && error.empty()) error = "Cannot apply the selected changes.";
        break;
    case Operation::LoadPreferences:
    case Operation::SavePreferences:
    case Operation::ResetPreferences:
        if (!preferences_operation(*this)) failed_profile("Defaults");
        else if (op != Operation::LoadPreferences) preferences = merged_preferences;
        break;
    case Operation::PreviewRelocation: {
        if (new_folder.size() > 1 && new_folder.back() == '/') new_folder.pop_back();
        file_version_t root{};
        if (session_path(new_folder)) {
            Directory dir(new_folder);
            if (dir.valid() && (!destination_parent.filesystem || same_generation(dir.id, destination_parent))) root = dir.id;
        }
        for (auto &item : relocations) item.inspect(path, new_folder, root);
        for (auto &item : relocations) {
            if (!item.preview) continue;
            for (const auto &other : relocations) {
                if (&other == &item || !other.preview || !item.preview->same_object(*other.preview)) continue;
                item.selected = item.moved = false;
                item.status = "Ambiguous — select only one alias";
                break;
            }
        }
        break;
    }
    case Operation::CommitRelocation: {
        // Preflight every selected image before staging a single layout. Do
        // not acquire recovery leases or keep a batch of decoded files in RAM.
        for (const auto &move : relocations) {
            auto slot = std::find_if(layout.begin(), layout.end(), [&](const auto &tab) {
                return !tab.pending && !tab.bookmarks_only && tab.path == move.original.path;
            });
            if (!move.preview || slot == layout.end() || std::any_of(layout.begin(), layout.end(), [&](const auto &tab) {
                if (&tab == &*slot || tab.bookmarks_only) return false;
                return tab.path == move.path || (tab.pending ? same_generation(tab.pending->version, move.preview->version)
                                                          : tab.base.same_object(*move.preview));
            })) {
                error = "Destination belongs to another tab. Review the selection.";
                break;
            }
            Document candidate;
            candidate.path = move.path;
            auto result = load_file(move.path, candidate.saved, candidate.identity, candidate.version,
                                    candidate.parent, nullptr, &candidate.parent_info);
            if ((result != FileResult::Ok && result != FileResult::TooLarge) || !move.matches(candidate)) {
                error = "File or folder changed. Preview again.";
                break;
            }
            if (result == FileResult::Ok && !candidate.baseline.decode(candidate.saved, slot->interpretation)) {
                error = msg_id("Cannot decode ") + move.path + msg_id(" with the saved encoding.");
                break;
            }
            *slot = move.original.relocated(move.path, *move.preview, move.moved);
        }
        if (error.empty() && !session->save(layout, &relocations)) {
            recovery_state = session->state();
            error = errno == EAGAIN ? "Session or directory changed. Preview again." :
                    profile_error("Session", recovery_state, errno);
        }
        break;
    }
    case Operation::LoadSession:
        if (!session->load(layout)) error = session->state() == RecoveryState::Ready ?
            "Cannot read saved session." : profile_error("Session", session->state(), errno);
        else if (session->state() != RecoveryState::Ready) {
            recovery_state = session->state();
            recovery_error = profile_error("Session", recovery_state, errno);
        }
        break;
    case Operation::ResolveSession:
        if (!session->resolve()) error = profile_error("Session", session->state(), errno);
        break;
    case Operation::ClearSession:
        if (!session->initialized()) session->load(layout);
        if (!session->initialized()) {
            error = profile_error("Session", session->state(), errno);
            break;
        }
        layout.clear();
        [[fallthrough]];
    case Operation::SaveSession:
        if (!session->save(layout)) error = profile_error("Session", session->state(), errno);
        break;
    case Operation::ListRecent:
    case Operation::RememberClosed:
    case Operation::ConsumeClosed:
    case Operation::RepairClosed:
    case Operation::RefreshRecent:
    case Operation::SetHistory:
    case Operation::Forget:
    case Operation::ClearRecent:
    case Operation::Remember:
    case Operation::RenameRecent:
    case Operation::UpdateVersion:
    case Operation::UpdatePosition:
        if (!recent_operation(*this)) failed_profile("Recent documents");
        break;
    case Operation::Merge:
        if (!reviewed || path != base->path || path != reviewed->path ||
            !same_generation(base->parent, reviewed->parent) ||
            (base->recovered && !base->same_identity(*reviewed) && !reviewed_disk(review, *base, *reviewed)) ||
            metadata_conflict(reviewed->identity, base->identity) != Conflict::None) {
            error = "File identity or permissions changed. Save a copy.";
            break;
        }
        if (!assemble(*this)) {
            if (error.empty()) error = "Resolve all conflicts and keep the merged file within 2 MiB.";
            break;
        }
        [[fallthrough]];
    case Operation::CompareDocument:
        if (op == Operation::CompareDocument && project_patch) {
            project_patch->prepare(*this);
            break;
        }
        if (op == Operation::CompareDocument && (source_tab || version_preview || nano_store || clipboard_scope != ClipboardScope::Disabled)) {
            if (clipboard_scope != ClipboardScope::Disabled && !prepare_clipboard(*this)) break;
            if (version_preview && !RecoveryStore::versions(*this)) { failed_profile("Versions"); break; }
            if (!compare_text(*this)) error = "Comparison exceeds line or complexity limits.";
            break;
        }
        [[fallthrough]];
    case Operation::Open:
    case Operation::Compare:
    case Operation::InsertDocument:
    case Operation::Reload: {
        const bool inserting = op == Operation::InsertDocument;
        if (op == Operation::Open || op == Operation::CompareDocument || inserting) {
            if (picked) path = picked->path;
            normalize_path(path);
        }
        document.path = path;
        auto state = load_file(path, document.saved, document.identity, document.version, document.parent,
                               picked ? &*picked : nullptr, &document.parent_info);
        bool large = !compare_source && state == FileResult::TooLarge && document.identity.st_size > off_t(SzpontUI::max_text_bytes) &&
                     !nano && !external && (op == Operation::Open || op == Operation::Reload);
        if (state == FileResult::TooLarge && !large) error = "The file exceeds the 2 MiB editor limit.";
        else if (state == FileResult::Missing) error = "The file no longer exists.";
        else if (state == FileResult::Unavailable) error = "File unavailable or access denied.";
        else if (state == FileResult::Changed || document.inspect().change != DiskChange::Unchanged)
            error = picked ? "File or folder changed. Select it again." : "File changed while reading. Try again.";
        else if (nano && (!same_generation(base->parent, document.parent) ||
                 !same_folder_metadata(folder(path), base->parent_info.identity) ||
                 !same_ownership(base->identity, document.identity)))
            error = "File ownership or folder changed. Review before reloading.";
        else if (!relocations.empty() && !relocations.front().matches(document))
            error = "Candidate changed since preview. Check again.";
        else if (previewed && match_base(*previewed, document) != 2)
            error = "File changed since the preview. Select it again.";
        else if (reviewed && !view && match_base(*reviewed, document) != 2)
            error = reopen ? "File or folder changed again. Open it again to review the new version."
                           : "Disk changed again. Review again (F7).";
        else if (op == Operation::Merge) {
            document.baseline = std::move(reviewed->baseline);
            document.sync_pending = base->sync_pending && same_version(base->version, document.version);
            document.publication_barrier = document.sync_pending && base->publication_barrier;
            if (document.inspect().change != DiskChange::Unchanged) error = "Disk changed during merge. Review again (F7).";
        } else {
            Encoding input = Encoding::Utf8;
            if (op == Operation::Reload && !entry.path.empty()) {
                inspection.change = entry.compare_location(document);
                if (inspection.change == DiskChange::Folder || inspection.change == DiskChange::Unavailable) {
                    error = "Folder changed or original still present. Move not verified.";
                    break;
                }
                confirm = inspection.change != DiskChange::Unchanged;
                if (!confirm && recent_encoding) input = *recent_encoding;
            }
            if (interpretation) input = *interpretation;
            else if (op == Operation::Open && recent_encoding && entry.matches(document)) input = *recent_encoding;
            else if (view && view->base.compare(document) == DiskChange::Unchanged) input = view->interpretation;
            else if (reopen && reopen->matches(document)) input = reopen->view.interpretation;
            else if (reviewed && !view) input = reviewed->baseline.encoding;
            else if (base && (op == Operation::Compare || (op == Operation::Reload && entry.path.empty())))
                input = base->baseline.encoding;
            if (large) {
                auto &pages = document.preview.emplace();
                document.baseline.encoding = verified_position || single_byte(input) || raw_utf16(input) ? input : Encoding::Utf8;
                PageReader reader(document);
                if (!reader.read({}, document.baseline, pages.next, error, this)) break;
                if (document.inspect().change != DiskChange::Unchanged) error = stale_preview;
            } else if (verified_position && !match_encoding(document.saved, input)) {
                error = "Encoding differs from the reviewed match.";
            } else if (preview_encoding || !document.baseline.decode(document.saved, input)) {
                if (inserting && (Utf16::has_bom(document.saved) || document.saved.compare(0, 3, "\xef\xbb\xbf") == 0)) {
                    error = "Invalid or oversized Unicode document.";
                    break;
                }
                if (preview_encoding || (!interpretation && (inserting || op == Operation::Open || op == Operation::CompareDocument ||
                                                            (op == Operation::Reload && !entry.path.empty())))) {
                    windows_preview = sample(document.saved, Encoding::Windows1250);
                    iso_preview = sample(document.saved, Encoding::Iso88592);
                    preview_encoding = !windows_preview.empty() || !iso_preview.empty();
                    if (preview_encoding) break; // Claim recovery only after approval and a fresh identity check.
                }
                error = "Invalid text for this encoding or over the 2 MiB editor limit.";
            }
        }
        if (previewed && !error.empty()) break;
        previewed.reset();
        if (inserting && error.empty()) {
            if (document.baseline.text.empty()) error = "Empty document. Nothing to insert.";
            else if (confirm) prepare_insertion(*this, document.baseline);
            else {
                insert_preview = text_sample(document.baseline.text);
                // Valid BOM-less UTF-8 can also be a legacy byte stream.
                if (document.baseline.encoding == Encoding::Utf8 &&
                    std::any_of(document.saved.begin(), document.saved.end(), [](unsigned char c) { return c >= 128; })) {
                    windows_preview = sample(document.saved, Encoding::Windows1250);
                    iso_preview = sample(document.saved, Encoding::Iso88592);
                }
            }
            if (document.inspect().change != DiskChange::Unchanged) error = "Source changed. Select it again.";
        }
        if (error.empty() && op == Operation::CompareDocument) {
            if (patch) {
                if (!read_patch(*this) && error.empty()) error = "Invalid, mismatched or oversized unified diff.";
            } else if (!compare_text(*this)) error = "Comparison exceeds line or complexity limits.";
            if (error.empty() && document.inspect().change != DiskChange::Unchanged)
                error = "File changed during comparison. Select it again.";
        }
        if (error.empty() && op == Operation::Compare) {
            reviewed.reset(); // The fresh image now owns the review version.
            const bool replaced = base->recovered && !base->same_identity(document) && !reviewed_disk(review, *base, document, true);
            if (!same_generation(base->parent, document.parent)) error = "Original folder changed. Save a copy.";
            else if (!compare_text(*this)) {
                fragments.clear();
                error = "Comparison exceeds line or complexity limits. Save a copy.";
            } else {
                inspection = base->inspect();
                if (document.inspect().change != DiskChange::Unchanged)
                    error = "Disk changed during comparison. Try again.";
                switch (metadata_conflict(document.identity, base->identity)) {
                case Conflict::None: break;
                case Conflict::Ownership: overwrite_blocked = "Ownership changed. Save a copy."; break;
                case Conflict::Permissions: overwrite_blocked = "Permissions changed. Save a copy."; break;
                case Conflict::MultipleLinks:
                    offer_split = base->same_identity(document) && !base->sync_pending && !base->unresolved &&
                                  document.identity.st_nlink > 1 && (document.identity.st_mode & 0222) &&
                                  !access(path.c_str(), W_OK) && !access(folder(path).c_str(), W_OK | X_OK);
                    overwrite_blocked = offer_split ? std::to_string(document.identity.st_nlink) +
                        msg_id(" hard links. Split saves only this name; other names keep the disk contents.")
                        : "Linked file replaced or not writable. Save a copy.";
                    break;
                default: overwrite_blocked = "Protected or linked file. Save a copy."; break;
                }
                if (replaced) {
                    offer_split = false;
                    overwrite_blocked = "Original file replaced. Save a copy.";
                }
            }
        }
        if (op == Operation::Open) {
            // Picker approval is for one exact disk image. Other opens can
            // still offer a detached recovery copy when the path is gone.
            auto approved = [&] {
                return same_version(picked->version, document.version) &&
                       same_generation(picked->parent, document.parent) &&
                       document.inspect().change == DiskChange::Unchanged;
            };
            if (picked) {
                if (!error.empty()) break;
                if (!approved()) {
                    error = "File or folder changed. Select it again.";
                    break;
                }
            }
            if (recent_source) {
                if (!error.empty()) break;
                if (recent_source->compare_location(document) != inspection.change) {
                    error = "Location changed again. Check Recent documents again.";
                    break;
                }
                if (!skip_position) {
                    entry = *recent_source;
                    entry.path = path;
                }
            } else if (reopen) {
                if (!error.empty()) break;
                // Do not claim recovery data for an unapproved replacement.
                if (!reviewed && !reopen->matches(document)) {
                    confirm = true;
                    break;
                }
            } else if (view) {
                // Missing session files are reviewed together. Leave their
                // leases available for a verified move or the orphan scan.
                if (!error.empty()) break;
                if (reviewed) {
                    // Approval is for one image only. Return a fresh decision
                    // instead of dropping this queue slot on a second change.
                    confirm = match_base(*reviewed, document) != 2;
                    if (confirm) inspection.change = DiskChange::Contents;
                    break;
                }
                inspection.change = view->base.compare(document);
                confirm = inspection.change != DiskChange::Unchanged;
                if (!confirm) {
                    document.draft_origin = view->draft_origin;
                    entry.path = path;
                    entry.line = view->line;
                    entry.column = view->column;
                }
            } else if (error.empty() && !skip_position) {
                FileJob lookup(Operation::ListRecent, generation, revision);
                if (recent_operation(lookup)) {
                    for (auto &item : lookup.recent) {
                        if (item.matches(document)) { entry = std::move(item); break; }
                    }
                }
                if (picked && !approved()) {
                    error = "File or folder changed. Select it again.";
                    break;
                }
            }
            if (!error.empty()) document.version = {};
            // Compare the selected disk images. Leave unrelated recovery drafts
            // unclaimed for a normal open instead of replacing either image.
            if (!workspace_open && !snapshot && !large && !compare_source) {
                snapshot = std::make_unique<Recovery>();
                if (!store->claim(*snapshot, recovery_error, &document, picked || reopen,
                                  view ? &view->base : nullptr)) snapshot.reset();
                if (view && snapshot && snapshot->review && snapshot->disk) confirm = false;
            }
            if (error.empty() && (document.inspect().change != DiskChange::Unchanged ||
                                  (!relocations.empty() && !relocations.front().matches(document)))) {
                error = "File changed while opening. Try again.";
                if (picked) snapshot.reset();
                else if (snapshot && !snapshot->document.path.empty()) snapshot->detach();
            }
        }
        break;
    }
    case Operation::Inspect:
        inspection = base->inspect();
        break;
    case Operation::FollowRename: {
        if (closed_mode && picked) {
            for (auto &item : relocations)
                if (item.slot == closed_id) item.inspect_candidate(&*picked);
            break;
        }
        if (!relocations.empty()) {
            if (new_folder.size() > 1 && new_folder.back() == '/') new_folder.pop_back();
            for (auto &item : relocations) {
                item.follow_folder(path, new_folder, destination_parent);
                if (!automatic && !confirm) item.rebound.reset(); // Keep just the preview until approval.
            }
            break;
        }
        document.path = picked ? picked->path : path;
        inspection = document.follow_move(*base, picked ? picked->parent : destination_parent,
                                          picked ? &*picked : nullptr, error);
        break;
    }
    case Operation::Save:
        if (base->preview) { error = "Read-only preview. Export the selection instead."; break; }
        if (recreate && (!external || external->change != DiskChange::Deleted || path != base->path ||
                         automatic || nano || selection || copy || reviewed || target || split_link)) {
            error = "Review the missing file again (Ctrl+F7).";
            result = StoreResult::Conflict;
            break;
        }
        if (split_link && (!reviewed || automatic || selection || copy || target ||
                           (batch && batch->entries.at(batch_index).choice != SaveBatch::Choice::Split) ||
                           !base->same_identity(*reviewed) || base->sync_pending)) {
            error = "Review the linked document again (F7).";
            result = StoreResult::Conflict;
            break;
        }
        if ((batch || nano || calc) && !selection && !base->unresolved && !same_folder_metadata(folder(path), base->parent_info.identity)) {
            result = StoreResult::Conflict;
            error = "Original folder or its permissions changed. Review before saving.";
            break;
        }
        if (automatic) {
            // A writable directory alone would allow replacing a read-only file.
            // The ordinary save path still checks bytes, metadata and versions
            // against this same base and conditionally publishes the stage.
            normalize_path(path);
            if (!base->can_autosave() || path != base->path || reviewed || selection || copy || target) {
                error = "Automatic save unavailable. Save manually.";
                break;
            }
            inspection = base->inspect();
            if (inspection.change != DiskChange::Unchanged) {
                result = StoreResult::Conflict;
                error = "Disk changed or unavailable. Review changes (F7).";
                break;
            }
            if (access(path.c_str(), W_OK) || access(folder(path).c_str(), W_OK | X_OK)) {
                issue = {errno, SavePhase::Stage, folder(path), base->parent};
                target = std::make_unique<Destination>(path);
                error = "Automatic save paused. File or folder is not writable.";
                break;
            }
        }
        if (selection) {
            if (const char *reason = selection->conflict()) {
                result = StoreResult::Conflict;
                error = msg_id(reason) + msg_id(" Choose the destination again.");
                break;
            }
        }
        // Keep the exact pre-prompt destination across the round trip.
        if (!target) {
            normalize_path(path);
            target = std::make_unique<Destination>(path);
            // The descriptor snapshot must agree with the picker even if the
            // name changed between preflight and opening the file.
            if (selection && (!same_generation(selection->parent, target->parent) ||
                (selection->version ? target->state != FileResult::Ok || !same_version(*selection->version, target->version)
                                    : target->state != FileResult::Missing))) {
                result = StoreResult::Conflict;
                auto reason = selection->conflict();
                error = reason ? reason : "Cannot verify the selected file. Choose the destination again.";
                break;
            }
            rescue = copy || (base->unresolved && selection);
            if (rescue && (target->state != FileResult::Missing || path == base->path ||
                           (base->unresolved && path == base->unresolved->target.path))) {
                error = "Choose a new filename for the independent copy.";
                break;
            }
            const bool inspecting = base->unresolved && path == base->unresolved->target.path;
            if (!inspecting && (copy || (base->recovered && path != base->path)) &&
                (path == base->path || target->state != FileResult::Missing)) {
                error = "Choose a new filename for the copy.";
                break;
            }
            if (!inspecting && path != base->path && target->state == FileResult::Ok) {
                confirm = true;
                break;
            }
        }
        if (reviewed && base->unresolved) {
            error = "Finish the pending save or save a copy first.";
            break;
        }
        if (reviewed) {
            // Only the worker's private baseline advances to the reviewed
            // version. save() checks the fresh target and publish checks it
            // again under the filesystem lock.
            if (path != base->path || path != reviewed->path || !same_generation(base->parent, reviewed->parent) ||
                (base->recovered && !base->same_identity(*reviewed)) ||
                metadata_conflict(reviewed->identity, base->identity) != (split_link ? Conflict::MultipleLinks : Conflict::None) ||
                target->state != FileResult::Ok || !same_version(target->version, reviewed->version) ||
                !same_metadata(target->expected, reviewed->identity) || target->before != reviewed->saved) {
                result = StoreResult::Conflict;
                error = "Disk changed again. Review before replacing.";
                break;
            }
            document = *reviewed;
            // Earlier saves in this folder advance its change counter. Only
            // refresh that counter after checking the reviewed directory and file.
            if (batch && split_link && same_generation(document.parent, target->parent))
                document.parent = target->parent;
            if (base->sync_pending && same_version(base->version, document.version)) {
                document.sync_pending = true;
                document.publication_barrier = base->publication_barrier;
            }
        } else document = *base;
        if (batch) {
            errno = 0;
            if (!batch->bind_revision(*this)) {
                if (issue.phase != SavePhase::Recovery)
                    issue = {errno, SavePhase::Batch, batch->directory->path, batch->directory->id, batch->pending.bytes.size()};
                break;
            }
        }
        result = document.save(*target, buffer, error, *store, rescue, split_link, *this, recreate);
        if (batch) {
            if (result == StoreResult::Saved) batch->complete(*this);
            else if (!rescue && (result == StoreResult::SyncPending || result == StoreResult::InspectPending)) {
                batch->entries.at(batch_index).uncertain = true;
                batch->write(batch_error);
            }
        }
        break;
    case Operation::Publish:
        if (base->preview) { error = "A preview cannot be a recovery snapshot."; break; }
        store->set_review(review);
        if (store->checkpoint(*base, buffer, error) && nano_store && !nano_store->nano_emergency())
            nano_store->remove(error);
        recovery_state = store->state();
        break;
    case Operation::Claim: {
        snapshot = std::make_unique<Recovery>();
        if (!store->claim(*snapshot, recovery_error)) snapshot.reset();
        else path = snapshot->detached_path.empty() ? snapshot->document.path : snapshot->detached_path;
        break;
    }
    case Operation::Remove:
        // A background retirement (e.g. after autosave) may outlive its
        // tab. Give transient failures one retry while we still own the lock.
        if (!store->remove(error) && store->state() != RecoveryState::Conflict)
            store->remove(error);
        if (error.empty() && base && base->unresolved) discard_publication(*base->unresolved);
        recovery_state = store->state();
        break;
    }
}

DocumentIO::DocumentIO() {
    fd_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (fd_ >= 0 && pthread_create(&thread_, nullptr, [](void *arg) -> void * {
            static_cast<DocumentIO *>(arg)->work();
            return nullptr;
        }, this) != 0) {
        close(fd_);
        fd_ = -1;
    }
}

DocumentIO::~DocumentIO() {
    stop();
    pthread_cond_destroy(&wake_);
    pthread_mutex_destroy(&mutex_);
}

void DocumentIO::submit(std::unique_ptr<FileJob> job) {
    Jobs jobs;
    jobs.push_back(std::move(job));
    submit(jobs);
}

void DocumentIO::submit(Jobs &jobs) {
    pthread_mutex_lock(&mutex_);
    while (!jobs.empty()) enqueue(jobs);
    pthread_cond_signal(&wake_);
    pthread_mutex_unlock(&mutex_);
}

void DocumentIO::enqueue(Jobs &jobs) {
    auto &job = jobs.front();
    if (job->op == Operation::SaveSession && !pending_.empty() && pending_.back()->op == Operation::SaveSession)
        pending_.pop_back();
    for (auto it = pending_.begin(); it != pending_.end();) {
        if (!job->owner || (*it)->owner != job->owner) { ++it; continue; }
        auto op = (*it)->op;
        bool obsolete = (op == Operation::Inspect && job->op == Operation::Inspect && !(*it)->external) ||
            (op == Operation::Page && (job->op == Operation::Page || job->op == Operation::Reload)) ||
            ((op == Operation::Compare || op == Operation::CompareDocument) &&
             (job->op == Operation::Compare || job->op == Operation::CompareDocument)) ||
            ((op == Operation::Open || op == Operation::Reload) &&
             (job->op == Operation::Open || job->op == Operation::Reload)) ||
            (op == Operation::Publish && !(*it)->nano_store && (*it)->store == job->store &&
             (job->op == Operation::Publish || job->op == Operation::Remove));
        if (obsolete) it = pending_.erase(it);
        else ++it;
    }
    pending_.splice(pending_.end(), jobs, jobs.begin());
}

void DocumentIO::work() {
    Jobs running;
    for (;;) {
        pthread_mutex_lock(&mutex_);
        while (pending_.empty() && !stopping_) pthread_cond_wait(&wake_, &mutex_);
        if (pending_.empty()) {
            pthread_mutex_unlock(&mutex_);
            return;
        }
        running.splice(running.end(), pending_, pending_.begin());
        pthread_mutex_unlock(&mutex_);
        running.front()->run();
        pthread_mutex_lock(&mutex_);
        done_.splice(done_.end(), running);
        pthread_mutex_unlock(&mutex_);
        while (eventfd_write(fd_, 1) < 0 && errno == EINTR) {}
    }
}

DocumentIO::Jobs DocumentIO::take() {
    eventfd_t count;
    while (eventfd_read(fd_, &count) < 0 && errno == EINTR) {}
    Jobs jobs;
    pthread_mutex_lock(&mutex_);
    jobs.swap(done_);
    pthread_mutex_unlock(&mutex_);
    return jobs;
}

void DocumentIO::stop() {
    if (fd_ < 0) return;
    pthread_mutex_lock(&mutex_);
    stopping_ = true;
    pthread_cond_signal(&wake_);
    pthread_mutex_unlock(&mutex_);
    pthread_join(thread_, nullptr);
    close(fd_);
    fd_ = -1;
}

} // namespace SzpontEdit
