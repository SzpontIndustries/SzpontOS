/* SzpontCalc worksheet storage
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_merge.hpp"
#include "szpontcalc_locale.hpp"
#include <SzpontUI/Widgets/Controls.hpp>
#include <cerrno>
#include <cstdlib>
#include <fcntl.h>
#include <functional>
#include <spawn.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/wait.h>
#include <unistd.h>

namespace CalcDocument {
using Target = SzpontUI::FilePicker::SaveTarget;
enum class BindingConflict { None, Missing, Replaced, Unavailable, Modified };
constexpr size_t max_bytes = 1024 * 1024;
// Quoting may double a TSV field; UTF-16 adds two bytes per ASCII character.
constexpr size_t max_transfer_bytes = 4 * max_bytes + 2;
enum class TextEncoding { Auto, Utf8, Utf16LE, Utf16BE, Windows1250, Iso88592 };
inline const char *encoding_name(TextEncoding encoding) {
    switch (encoding) {
    case TextEncoding::Auto: return Msg::auto_bom_or_utf_8();
    case TextEncoding::Utf8: return "UTF-8";
    case TextEncoding::Utf16LE: return "UTF-16LE";
    case TextEncoding::Utf16BE: return "UTF-16BE";
    case TextEncoding::Windows1250: return "Windows-1250";
    case TextEncoding::Iso88592: return "ISO-8859-2";
    }
    return Msg::unknown_encoding();
}
constexpr size_t max_rows = 4096;
constexpr char header[] = "SzpontCalc 1";

// The original local worksheet stays intact until the preview is accepted.
// Rebuild the plan from its operands on recovery, never from a newer file.
struct MergeReview {
    file_version_t parent, version;
    Expressions disk;
    std::vector<Decision> decisions;
    std::string legacy_decisions; // SZCALC01–05 positional choices, migrated on recovery
};

struct Descriptor {
    int fd;
    explicit Descriptor(int value) : fd(value) {}
    Descriptor(const Descriptor &) = delete;
    Descriptor &operator=(const Descriptor &) = delete;
    Descriptor(Descriptor &&other) noexcept : fd(other.fd) { other.fd = -1; }
    Descriptor &operator=(Descriptor &&other) noexcept {
        std::swap(fd, other.fd);
        return *this;
    }
    ~Descriptor() { if (fd >= 0) close(fd); }
};

inline std::string folder(const std::string &path) {
    auto slash = path.rfind('/');
    return slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
}

inline bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

// Resolve the account setting on the I/O worker. The desktop helper also
// handles first login, XDG_CONFIG_HOME and disabled ($HOME) assignments.
struct TemplateFolder {
    std::string path;
    file_version_t version{};

    bool resolve() {
        const char *home = std::getenv("HOME");
        if (!home || *home != '/') return false;
        int pipes[2];
        if (pipe2(pipes, O_CLOEXEC)) return false;
        Descriptor input(pipes[0]), output(pipes[1]);
        posix_spawn_file_actions_t actions;
        if (posix_spawn_file_actions_init(&actions)) return false;
        char program[] = "/usr/bin/xdg-user-dir", key[] = "TEMPLATES";
        char *args[]{program, key, nullptr};
        pid_t pid;
        int error = posix_spawn_file_actions_adddup2(&actions, output.fd, STDOUT_FILENO);
        if (!error) error = posix_spawn(&pid, program, &actions, nullptr, args, environ);
        posix_spawn_file_actions_destroy(&actions);
        if (error) return false;
        output = Descriptor(-1);
        char line[257];
        size_t used = 0;
        while (used < sizeof(line)) {
            auto count = read(input.fd, line + used, sizeof(line) - used);
            if (count < 0 && errno == EINTR) continue;
            if (count < 0) used = 0;
            if (count <= 0) break;
            used += count;
        }
        input = Descriptor(-1);
        int status;
        while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return false;
        if (!WIFEXITED(status) || WEXITSTATUS(status) || used < 3 || used == sizeof(line)) return false;
        path.assign(line, used);
        if (path.front() != '/' || path.back() != '\n' || path.find_first_of("\r\n\0", 0, 3) != used - 1) return false;
        path.pop_back();
        struct stat st{};
        file_version_t root{};
        Descriptor dir(open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        return dir.fd >= 0 && !fstat(dir.fd, &st) && st.st_uid == geteuid() &&
               !fversion(dir.fd, &version) && !szpont_lversion(home, &root) && !same(root, version);
    }

    bool contains(const Target &file) const {
        return folder(file.path) == path && same(file.parent, version);
    }
};

inline bool current(const Target &target) {
    file_version_t parent{}, file{};
    return target.version && !szpont_lversion(folder(target.path).c_str(), &parent) && same(parent, target.parent) &&
           !szpont_lversion(target.path.c_str(), &file) && same(file, *target.version) &&
           file.changes == target.version->changes;
}

inline std::string failure(int code) {
    switch (code) {
    case ENOSPC: return Msg::no_space_left_free_space();
#ifdef EDQUOT
    case EDQUOT:
#else
    case 122: // Linux EDQUOT, not yet named in SzpontOS libc
#endif
        return Msg::quota_exceeded();
    case EROFS: return Msg::read_only_volume();
    case EACCES: case EPERM: return Msg::permission_denied_or_read_only();
    case EEXIST: case ENOENT: case EAGAIN: return Msg::file_or_folder_changed_check();
    default: return Msg::worksheet_i_o_failed_error() + std::to_string(code) + ").";
    }
}

// Charge each new inode separately, rounding each payload on its own volume.
// Existing names (including a leased archive) are never a source of credit.
class SavePlan {
    struct Volume { uint64_t filesystem, blocks{}, nodes{}; };
    std::vector<Volume> volumes_;
public:
    std::string add(int fd, const file_version_t &parent, size_t bytes) {
        struct statvfs fs{};
        if (fstatvfs(fd, &fs)) {
            // Unsupported statistics are advisory; stage and publish still
            // check every actual allocation, write and sync.
            if (errno == ENOSYS || errno == ENOTSUP) return {};
            return failure(errno);
        }
        if (fs.f_flag & ST_RDONLY) return failure(EROFS);
        auto it = std::find_if(volumes_.begin(), volumes_.end(), [&](const Volume &v) {
            return v.filesystem == parent.filesystem;
        });
        if (it == volumes_.end()) {
            volumes_.push_back({parent.filesystem});
            it = volumes_.end() - 1;
        }
        // Zero totals and all-ones counters denote unknown limits, not a
        // full filesystem. Check inode and data limits independently.
        ++it->nodes;
        auto nodes = fs.f_favail <= fs.f_files ? fs.f_favail : fs.f_ffree;
        if (fs.f_files && fs.f_files != UINT64_MAX && nodes <= fs.f_files && nodes < it->nodes)
            return Msg::no_inodes();
        auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
        if (unit && unit != UINT64_MAX) {
            auto blocks = bytes / unit + (bytes % unit != 0);
            if (blocks > UINT64_MAX - it->blocks) return failure(ENOSPC);
            it->blocks += blocks;
            if (fs.f_blocks && fs.f_blocks != UINT64_MAX && fs.f_bavail <= fs.f_blocks && fs.f_bavail < it->blocks)
                return failure(ENOSPC);
        }
        return {};
    }

    std::string add(const Target &file, size_t bytes) {
        Descriptor dir(open(folder(file.path).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        file_version_t id{};
        if (dir.fd < 0 || fversion(dir.fd, &id)) return failure(errno);
        if (!same(id, file.parent)) return failure(EAGAIN);
        return add(dir.fd, id, bytes);
    }
};

// Only plain paths and explicit reinspection lack an approved version.
inline std::string read_sheet(Target &target, std::string &bytes, size_t limit = max_bytes) {
    if (!target.version) {
        file_version_t version{};
        if (szpont_lversion(folder(target.path).c_str(), &target.parent) ||
            szpont_lversion(target.path.c_str(), &version)) return failure(errno);
        target.version = version;
    }
    if (!current(target)) return failure(EAGAIN);
    struct stat st{};
    if (lstat(target.path.c_str(), &st)) return failure(errno);
    if (!S_ISREG(st.st_mode)) return Msg::choose_a_regular_worksheet_file();
    Descriptor file(open(target.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
    file_version_t opened{};
    if (file.fd < 0 || fversion(file.fd, &opened) || fstat(file.fd, &st)) return failure(errno);
    if (!S_ISREG(st.st_mode) || !same(opened, *target.version) || opened.changes != target.version->changes ||
        !current(target))
        return failure(EAGAIN);
    if (st.st_size < 0 || st.st_size > static_cast<off_t>(limit)) return Msg::worksheet_exceeds_size_limit();
    bytes.resize(st.st_size);
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(file.fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return failure(n ? errno : EIO);
        pos += n;
    }
    if (fversion(file.fd, &opened)) return failure(errno);
    if (!same(opened, *target.version) || opened.changes != target.version->changes || !current(target))
        return failure(EAGAIN);
    return {};
}

inline int stage(int fd, const std::string &bytes, const struct stat *original, file_version_t &version) {
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : ENOSPC;
        pos += n;
    }
    struct stat st{};
    if (fstat(fd, &st)) return errno;
    if (original) {
        if (original->st_uid != st.st_uid || original->st_gid != st.st_gid) return EPERM;
        if (fchmod(fd, original->st_mode & 0777)) return errno;
    }
    if (fversion(fd, &version) || fsync(fd) || fstat(fd, &st)) return errno;
    if (st.st_nlink != 1 || st.st_size != static_cast<off_t>(bytes.size()) ||
        (original && (st.st_mode & 07777) != (original->st_mode & 0777))) return EIO;
    char buffer[8192];
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = pread(fd, buffer, sizeof(buffer), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return errno;
        if (!n || bytes.compare(pos, n, buffer, n)) return EIO;
        pos += n;
    }
    return 0;
}

inline std::string confirm_sync(const Target &target) {
    Descriptor parent(open(folder(target.path).c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    file_version_t id{};
    if (parent.fd < 0 || fversion(parent.fd, &id)) return failure(errno);
    if (!same(id, target.parent) || !current(target)) return failure(EAGAIN);
    if (fsync(parent.fd)) return Msg::published_folder_sync_failed_retry();
    return current(target) ? std::string{} : failure(EAGAIN);
}

// One-shot consent for the open worksheet only. Never persist this alongside
// a draft: a restored worksheet must ask again, even for the same inode.
struct LinkReview {
    enum class State { Inspect, Ask, Approved, Stale } state = State::Inspect;
    Target target;
    struct stat metadata{};

    bool matches(const Target &file, const file_version_t &parent, const struct stat &st) const {
        return file.path == target.path && same(parent, target.parent) && parent.changes == target.parent.changes &&
               file.version && target.version && same(*file.version, *target.version) &&
               file.version->changes == target.version->changes && metadata.st_nlink > 1 &&
               same_metadata(metadata, st);
    }

    static bool same_metadata(const struct stat &a, const struct stat &b) {
        return a.st_dev == b.st_dev && a.st_ino == b.st_ino && a.st_nlink == b.st_nlink &&
               a.st_mode == b.st_mode && a.st_uid == b.st_uid && a.st_gid == b.st_gid && a.st_size == b.st_size &&
               a.st_mtime == b.st_mtime && a.st_mtim.tv_nsec == b.st_mtim.tv_nsec &&
               a.st_ctime == b.st_ctime && a.st_ctim.tv_nsec == b.st_ctim.tv_nsec;
    }
};

using BeforePublish = std::function<std::string(Target, const file_version_t &)>;
using PlanExtras = std::function<std::string(SavePlan &)>;

inline std::string save_sheet(Target &target, const std::string &bytes, bool &published,
                              Descriptor *draft_lock = nullptr, LinkReview *links = nullptr,
                              const BeforePublish &preserve = {}, const PlanExtras &extras = {}) {
    published = false;
    const auto dir = folder(target.path);
    Descriptor parent(open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    file_version_t id{};
    if (parent.fd < 0 || fversion(parent.fd, &id)) return failure(errno);
    if (!same(id, target.parent)) return failure(EAGAIN);
    if (!draft_lock) {
        if (auto conflict = target.conflict()) return conflict;
    }
    const bool approved = links && links->state == LinkReview::State::Approved;
    if (approved && (!target.version || draft_lock)) return failure(EINVAL);
    struct stat original{};
    if (target.version) {
        if (!current(target)) return Msg::file_changed_reopen_it_or();
        if (lstat(target.path.c_str(), &original)) return failure(errno);
        if (approved && !links->matches(target, id, original)) {
            links->state = LinkReview::State::Stale;
            return failure(EAGAIN);
        }
        if (access(target.path.c_str(), W_OK)) return failure(errno);
        if (draft_lock && (original.st_uid != geteuid() || (original.st_mode & 0777) != 0600))
            return failure(EPERM);
        if (!S_ISREG(original.st_mode) || !original.st_nlink || !(original.st_mode & 0222) ||
            (original.st_mode & 07000)) return Msg::protected_file_use_save_as();
        if (original.st_nlink > 1 && !approved) {
            if (links && !draft_lock && current(target)) {
                links->target = target;
                links->target.parent = id;
                links->metadata = original;
                links->state = LinkReview::State::Ask;
            }
            return Msg::multiple_hard_links_use_save();
        }
    }
    SavePlan plan;
    auto problem = plan.add(parent.fd, id, bytes.size());
    if (problem.empty() && extras) problem = extras(plan);
    if (!problem.empty()) return problem;
    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return failure(errno);
    const auto leaf = ".szpontcalc-" + std::to_string(nonce);
    const auto temporary = (dir == "/" ? dir : dir + "/") + leaf;
    Descriptor staging(openat(parent.fd, leaf.c_str(), O_CREAT | O_EXCL | O_NOFOLLOW | O_RDWR | O_CLOEXEC, 0600));
    int fd = staging.fd;
    if (fd < 0) return failure(errno);
    file_version_t staged{};
    int error = draft_lock && (flock(fd, LOCK_EX | LOCK_NB) || fchmod(fd, 0600)) ? errno : 0;
    if (!error) error = stage(fd, bytes, target.version ? &original : nullptr, staged);
    if (error) fversion(fd, &staged);
    if (!draft_lock) {
        staging.fd = -1;
        if (close(fd) && !error) error = errno;
    }

    // Creating the sibling changes the directory counter. Refresh only that
    // counter, retaining the approved folder identity and destination version.
    auto publish = [&](const char *path, const file_version_t *expected) -> int {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (fversion(parent.fd, &id)) return errno;
            if (!same(id, target.parent)) return EAGAIN;
            if (path && expected) {
                struct stat now{};
                if (lstat(path, &now)) return errno;
                if (!LinkReview::same_metadata(original, now) || !current(target)) {
                    if (links) links->state = LinkReview::State::Stale;
                    return EAGAIN;
                }
            }
            // The sibling guard requires a single-name staging inode. The
            // destination can have aliases; only this directory entry moves.
            if (!szpont_publish_sibling(temporary.c_str(), path, &staged, expected, &id, epoch)) return 0;
            if (errno != EAGAIN) return errno;
        }
        return EAGAIN;
    };
    // The staged identity is known, but the old file is still authoritative.
    // Recheck both names during publication after the archive is durable.
    if (!error && preserve) {
        auto problem = preserve(target, staged);
        if (!problem.empty()) {
            publish(nullptr, nullptr);
            return problem;
        }
    }
    if (!error) error = publish(target.path.c_str(), target.version ? &*target.version : nullptr);
    if (error) {
        if (staged.filesystem) publish(nullptr, nullptr);
        return failure(error);
    }
    target.version = staged;
    published = true;
    // Lock the new inode before it becomes visible; only now drop the old lease.
    if (draft_lock) std::swap(staging.fd, draft_lock->fd);
    if (fsync(parent.fd)) return Msg::published_folder_sync_failed_retry();
    return current(target) ? std::string{} : failure(EAGAIN);
}
} // namespace CalcDocument
