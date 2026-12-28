#pragma once

#include "ViewerLocale.hpp"

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cstring>
#include <zlib.h>

namespace SzpontView {

// The lease spans the preview and every PNG rename. ProfileFile's shorter
// lock protects each atomic checkpoint, including its directory barrier.
class BatchExportJournal {
    using Profile = SzpontUI::ProfileIO::ProfileFile;
    const std::string prefix;
    std::string name;
    unsigned slot{};
    std::string group(unsigned i) const {
        return i ? prefix + "-" + std::to_string(i) : prefix;
    }
    int lease = -1;
    size_t record_bytes{};
    file_version_t base{}, guard{};
    std::string lock_path;

    static bool exact(file_version_t a, file_version_t b) {
        return a.filesystem == b.filesystem && a.inode == b.inode &&
               a.generation == b.generation && a.changes == b.changes;
    }
    static bool owned(int fd, struct stat &st) {
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_uid == getuid() &&
               !(st.st_mode & 0077) && st.st_nlink == 1;
    }
    bool attached() const {
        file_version_t current{};
        return !szpont_lversion(lock_path.c_str(), &current) && exact(current, guard);
    }
public:
    static constexpr size_t maximum = 24u << 20;
    // Orthogonal to the recipe version: paths carry their own directory
    // identity, and a redirected copy may still own its old private payload.
    static constexpr uint32_t routed = 0x80000000u;
    // PNG recipes with the same replacement tokens and retained slots as SPC1.
    static constexpr uint32_t replacements = 0x40000000u;
    static constexpr uint32_t legacy_pages = 0x31505053; // SPP1: one edited index
    static constexpr uint32_t pages_format = 0x32505053; // SPP2: optional frame per input
    explicit BatchExportJournal(bool originals = false, bool pages = false)
        : prefix((pages ? "szpontview-pages-" : originals ? "szpontview-originals-" : "szpontview-batch-") + std::to_string(getuid())), name(prefix) {}
    // Slot zero retains the original profile name. Never evict a group to
    // make room: it may hold the only copy of a replaced image.
    static constexpr unsigned groups = 16;
    unsigned index() const { return slot; }
    std::string backup(size_t row) const { return name + "-old-" + std::to_string(row); }
    std::string backup_path(size_t row) const {
        return SzpontUI::ProfileIO::profile_directory() + "/" + backup(row) + ".conf";
    }
    bool current() const {
        file_version_t v{};
        auto path = SzpontUI::ProfileIO::profile_directory() + "/" + name + ".conf";
        return attached() && base.filesystem && !szpont_lversion(path.c_str(), &v) && exact(v, base);
    }
    int select(bool vacant) {
        auto root = SzpontUI::ProfileIO::profile_directory();
        for (unsigned n = 1; n < groups; ++n) {
            unsigned i = (slot + n) % groups;
            file_version_t v{};
            bool missing = szpont_lversion((root + "/" + group(i) + ".conf").c_str(), &v);
            if (missing && errno != ENOENT) return errno;
            if (missing != vacant) continue;
            release();
            name = group(i);
            slot = i;
            return 0;
        }
        return vacant ? ENOSPC : ENOENT;
    }
    static bool read_bytes(int fd, std::string &data, size_t limit = maximum) {
        struct stat st{};
        if (!owned(fd, st) || st.st_size < 8 || st.st_size > off_t(limit)) return false;
        data.resize(st.st_size);
        for (size_t at = 0; at < data.size();) {
            auto n = read(fd, data.data() + at, data.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += n;
        }
        return true;
    }
private:
    bool matches(Profile &file, std::string *original = nullptr) const {
        using SzpontUI::ProfileRead;
        if (!attached() || file.open_locked(true) != ProfileRead::Loaded) return false;
        auto state = file.snapshot([&](int fd, const std::string &) {
            file_version_t token{};
            return !fversion(fd, &token) && exact(token, base) && (!original || read_bytes(fd, *original));
        });
        return state == (base.filesystem ? ProfileRead::Loaded : ProfileRead::Missing);
    }

public:
    enum class Failure : uint8_t { Clear, Space, Quota, Permission, Unsynced };
    static Failure classify(int error) {
        if (error == ENOSPC) return Failure::Space;
#ifdef EDQUOT
        if (error == EDQUOT) return Failure::Quota;
#else
        if (error == 122) return Failure::Quota; // Linux ABI, absent in older libc headers
#endif
        if (error == EACCES || error == EPERM || error == EROFS) return Failure::Permission;
        return Failure::Clear;
    }
    static const char *describe(Failure failure) {
        switch (failure) {
        case Failure::Space: return tr("No space left");
        case Failure::Quota: return tr("Disk quota exceeded");
        case Failure::Permission: return tr("Permission denied or read-only");
        case Failure::Unsynced: return tr("Sync unconfirmed");
        default: return "";
        }
    }
    bool sync_pending{};
    size_t size() const { return record_bytes; }
    void release() { if (lease >= 0) close(lease); lease = -1; }
    ~BatchExportJournal() { release(); }
    int load(std::string &bytes) {
        using namespace SzpontUI;
        release();
        base = {};
        record_bytes = 0;
        sync_pending = false;
        auto root = ProfileIO::profile_directory();
        if (root.empty()) return EACCES;
        if (!ProfileIO::make_directory(root)) return classify(errno) == Failure::Clear ? EACCES : errno;
        lock_path = root + "/." + name + ".lease";
        lease = open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
        struct stat st{};
        if (lease < 0) return errno;
        if (!owned(lease, st) || flock(lease, LOCK_EX | LOCK_NB) || fversion(lease, &guard) ||
            !guard.filesystem || !attached()) return EBUSY;
        Profile file(name);
        auto state = file.open_locked(false);
        if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &) {
            return !fversion(fd, &base) && base.filesystem && read_bytes(fd, bytes);
        });
        if (state == ProfileRead::Missing) return 0;
        if (state != ProfileRead::Loaded) return classify(errno) == Failure::Clear ? EIO : errno;
        record_bytes = bytes.size();
        return 0;
    }
    int store(const std::string &bytes, bool *unchanged, const std::function<bool()> &recheck = {},
              std::string *original = nullptr, file_version_t *published = nullptr) {
        using namespace SzpontUI;
        sync_pending = false;
        if (unchanged) *unchanged = true;
        if (bytes.size() > maximum) return EFBIG;
        Profile file(name);
        errno = 0;
        if (!matches(file, original)) return classify(errno) != Failure::Clear ? errno : EAGAIN;
        file_version_t next{};
        std::string error;
        int cause = 0;
        errno = 0;
        auto result = file.publish([&](FILE *out) {
            if (fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size() && !fflush(out) && !ferror(out)) return true;
            cause = errno;
            return false;
        }, {}, error, [&](int fd, const std::string &) {
            std::string check;
            return !fversion(fd, &next) && read_bytes(fd, check) && check == bytes && attached() && (!recheck || recheck());
        });
        if (result != ProfileSave::Saved) {
            // Failed means the old record survived. On an ambiguous commit
            // the new record may already refer to the staged image.
            if (unchanged) *unchanged = result == ProfileSave::Failed;
            sync_pending = result == ProfileSave::PublishedUnsynced;
            if (published && (sync_pending || result == ProfileSave::Indeterminate)) *published = next;
            if (!cause) cause = errno;
            return classify(cause) != Failure::Clear ? cause : EIO;
        }
        base = next;
        record_bytes = bytes.size();
        return 0;
    }
    // Keep the exact old encoding (including legacy records) until the new
    // directory entry is durable. Never roll back over another writer.
    int relink(const std::string &bytes, const std::function<bool()> &recheck) {
        std::string original;
        file_version_t published{};
        int error = store(bytes, nullptr, recheck, &original, &published);
        if (error && published.filesystem) {
            auto old = base;
            base = published;
            if (!current()) base = old;
            else if (store(original, nullptr)) sync_pending = true;
        }
        return error;
    }
    int forget() {
        Profile file(name);
        if (!base.filesystem || !matches(file)) return EAGAIN;
        auto root = SzpontUI::ProfileIO::profile_directory();
        auto path = root + "/" + name + ".conf";
        auto epoch = szpont_tree_epoch();
        file_version_t parent{};
        if (!attached() || szpont_lversion(root.c_str(), &parent) ||
            szpont_publish_sibling(path.c_str(), nullptr, &base, nullptr, &parent, epoch)) return errno ? errno : EAGAIN;
        base = {};
        record_bytes = 0;
        return SzpontUI::sync_parent_directory(path) ? 0 : EIO;
    }

    // Versioned little-endian scalars, never raw stat padding or UI state.
    struct Codec {
        std::string &bytes;
        bool reading;
        size_t offset{};
        template<class T> bool scalar(T &value) {
            if (!reading) bytes.append(reinterpret_cast<const char *>(&value), sizeof value);
            else {
                if (bytes.size() - offset < sizeof value) return false;
                memcpy(&value, bytes.data() + offset, sizeof value);
                offset += sizeof value;
            }
            return true;
        }
        bool token(file_version_t &v) {
            return scalar(v.filesystem) && scalar(v.inode) && scalar(v.generation) && scalar(v.changes);
        }
        bool text(std::string &s, size_t limit) {
            uint32_t n = s.size();
            if (!scalar(n) || n > limit) return false;
            if (reading) {
                if (bytes.size() - offset < n) return false;
                s.assign(bytes, offset, n);
                offset += n;
            } else bytes += s;
            return s.find('\0') == std::string::npos;
        }
        bool path(std::string &s, size_t limit = 255) {
            return text(s, limit) && (s.empty() || s.front() == '/');
        }
        bool finish() {
            uint32_t crc = crc32(0, reinterpret_cast<const Bytef *>(bytes.data()), reading ? offset : bytes.size());
            uint32_t stored = crc;
            return scalar(stored) && stored == crc && (!reading || offset == bytes.size());
        }
    };

    // A full volume can prevent even a failure checkpoint. Reserve a small
    // in-place diagnostic in the existing lease before writing any PNGs.
    // Never use it for publication decisions: a torn or stale note is ignored.
    bool note(uint32_t index, Failure failure) {
        if (!attached() || !base.filesystem) return false;
        std::string data;
        Codec io{data, false};
        io.token(base);
        io.scalar(index);
        io.scalar(failure);
        io.finish();
        auto n = pwrite(lease, data.data(), data.size(), 0);
        if (fversion(lease, &guard)) return false;
        return n == ssize_t(data.size()) && !fsync(lease) && attached();
    }
    Failure last_failure(uint32_t &index) const {
        std::string data;
        file_version_t version{};
        Failure failure{};
        Codec io{data, true};
        struct stat st{};
        if (owned(lease, st) && st.st_size <= 128 && !lseek(lease, 0, SEEK_SET) && read_bytes(lease, data) &&
            io.token(version) && exact(version, base) && io.scalar(index) && io.scalar(failure) &&
            failure <= Failure::Unsynced && io.finish()) return failure;
        return Failure::Clear;
    }
};
} // namespace SzpontView
