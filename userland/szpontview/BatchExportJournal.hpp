#pragma once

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
    const std::string name = "szpontview-batch-" + std::to_string(getuid());
    int lease = -1;
    file_version_t base{}, guard{};
    std::string lock_path;
    static constexpr size_t maximum = 24u << 20;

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
    static bool read_bytes(int fd, std::string &data) {
        struct stat st{};
        if (!owned(fd, st) || st.st_size < 8 || st.st_size > off_t(maximum)) return false;
        data.resize(st.st_size);
        for (size_t at = 0; at < data.size();) {
            auto n = read(fd, data.data() + at, data.size() - at);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            at += n;
        }
        return true;
    }
    bool matches(Profile &file) const {
        using SzpontUI::ProfileRead;
        if (!attached() || file.open_locked(true) != ProfileRead::Loaded) return false;
        auto state = file.snapshot([&](int fd, const std::string &) {
            file_version_t token{};
            return !fversion(fd, &token) && exact(token, base);
        });
        return state == (base.filesystem ? ProfileRead::Loaded : ProfileRead::Missing);
    }

public:
    void release() { if (lease >= 0) close(lease); lease = -1; }
    ~BatchExportJournal() { release(); }
    int load(std::string &bytes) {
        using namespace SzpontUI;
        auto root = ProfileIO::profile_directory();
        if (root.empty() || !ProfileIO::make_directory(root)) return EACCES;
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
        return state == ProfileRead::Loaded ? 0 : EIO;
    }
    int store(const std::string &bytes, bool *unchanged) {
        using namespace SzpontUI;
        if (bytes.size() > maximum) return EFBIG;
        Profile file(name);
        if (!matches(file)) return EAGAIN;
        file_version_t next{};
        std::string error;
        auto result = file.publish([&](FILE *out) {
            return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        }, {}, error, [&](int fd, const std::string &) {
            std::string check;
            return !fversion(fd, &next) && read_bytes(fd, check) && check == bytes && attached();
        });
        if (result != ProfileSave::Saved) {
            // Failed means the old record survived. On an ambiguous commit
            // the new record may already refer to the staged image.
            if (unchanged) *unchanged = result == ProfileSave::Failed;
            return errno == ENOSPC ? ENOSPC : EIO;
        }
        base = next;
        return 0;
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
        bool path(std::string &s, size_t limit = 255) {
            uint32_t n = s.size();
            if (!scalar(n) || n > limit) return false;
            if (reading) {
                if (bytes.size() - offset < n) return false;
                s.assign(bytes, offset, n);
                offset += n;
            } else bytes += s;
            return s.empty() || (s.front() == '/' && s.find('\0') == std::string::npos);
        }
        bool finish() {
            uint32_t crc = crc32(0, reinterpret_cast<const Bytef *>(bytes.data()), reading ? offset : bytes.size());
            uint32_t stored = crc;
            return scalar(stored) && stored == crc && (!reading || offset == bytes.size());
        }
    };
};
} // namespace SzpontView
