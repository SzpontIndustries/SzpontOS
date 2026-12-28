#pragma once

#include "DocumentLaunch.hpp"
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

// One pending export per account. The profile revision, not the menu serial,
// authorizes replacing or removing a checkpoint from a previous session.
class ClipboardExportRecovery {
    using Profile = SzpontUI::ProfileIO::ProfileFile;
    using Read = SzpontUI::ProfileRead;
    using Target = SzpontUI::FilePicker::SaveTarget;
    struct Header {
        unsigned long format, uid, id, png, phase, path_size, size, nonce;
        file_version_t folder, previous, staged;
    };
    static constexpr unsigned long format = 0x53435a4558500001UL;
    static constexpr size_t limit = 1024 * 1024;
    uid_t owner_{geteuid()};
    std::string dir_{SzpontUI::ProfileIO::profile_directory()};
    file_version_t revision_{};
    bool removed_{};

    bool attached() const {
        const char *home = getenv("HOME");
        struct stat st{};
        return owner_ == getuid() && owner_ == geteuid() && home && *home == '/' &&
               !lstat(home, &st) && S_ISDIR(st.st_mode) && st.st_uid == owner_ &&
               !dir_.empty() && dir_ == SzpontUI::ProfileIO::profile_directory();
    }

    static bool private_file(int fd, struct stat &st) {
        return !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_nlink == 1 &&
               st.st_uid == geteuid() && !(st.st_mode & 0077);
    }

    static bool valid(const Header &h, const std::string &path, const std::string &bytes) {
        return h.format == format && h.uid == geteuid() && h.id && h.id != SIZE_MAX && h.png <= 1 &&
               h.phase <= 2 && h.folder.filesystem && (!!h.phase == !!h.staged.filesystem) &&
               path.size() > 1 && path.size() < PATH_MAX && path.front() == '/' && path.back() != '/' &&
               path.find('\0') == path.npos && SzpontUI::Utf8::valid(path) && !bytes.empty() &&
               (h.png ? bytes.size() <= limit && !bytes.compare(0, 8, "\x89PNG\r\n\x1a\n") :
                bytes.size() <= limit / 4 && bytes.find('\0') == bytes.npos && SzpontUI::Utf8::valid(bytes));
    }

    static unsigned long digest(const Header &h, const std::string &path, const std::string &bytes) {
        using DocumentLaunch::checksum;
        auto hash = checksum(14695981039346656037UL, {reinterpret_cast<const char *>(&h), sizeof(h)});
        return checksum(checksum(hash, path), bytes);
    }

    bool current(Profile &file) const {
        auto state = file.snapshot([&](int fd, const std::string &) {
            file_version_t v{};
            struct stat st{};
            return private_file(fd, st) && !fversion(fd, &v) && DocumentLaunch::same_object(v, revision_) &&
                   v.changes == revision_.changes;
        });
        return state == (revision_.filesystem && !removed_ ? Read::Loaded : Read::Missing);
    }

public:
    struct Copy {
        size_t id{}, nonce{};
        bool png{}, committed{};
        std::string bytes;
        Target target;
        file_version_t staged{};
    };
    bool durable{};
    std::string name() const { return "clipboard-export-" + std::to_string(owner_); }

    Read load(Copy &out) {
        if (!attached()) return Read::Unreadable;
        Profile file(name());
        auto state = file.open_locked(false);
        if (state != Read::Loaded) return state;
        state = file.snapshot([&](int fd, const std::string &) {
            struct stat st{};
            Header h{};
            unsigned long sum{};
            auto take = [&](void *buffer, size_t size) {
                auto p = static_cast<char *>(buffer);
                while (size) {
                    auto n = read(fd, p, size);
                    if (n < 0 && errno == EINTR) continue;
                    if (n <= 0) return false;
                    p += n;
                    size -= n;
                }
                return true;
            };
            if (!private_file(fd, st) || fversion(fd, &revision_) || !take(&h, sizeof(h)) ||
                h.path_size >= PATH_MAX || h.size > limit ||
                st.st_size != off_t(sizeof(h) + h.path_size + h.size + sizeof(sum))) return false;
            out.target.path.resize(h.path_size);
            out.bytes.resize(h.size);
            if (!take(out.target.path.data(), h.path_size) || !take(out.bytes.data(), h.size) ||
                !take(&sum, sizeof(sum)) || sum != digest(h, out.target.path, out.bytes) ||
                !valid(h, out.target.path, out.bytes)) return false;
            out.id = h.id;
            out.png = h.png;
            out.target.parent = h.folder;
            if (h.previous.filesystem) out.target.version = h.previous;
            out.staged = h.staged;
            out.nonce = h.nonce;
            out.committed = h.phase == 2;
            return true;
        });
        if (!attached()) return Read::Unreadable;
        durable = state == Read::Loaded;
        return state;
    }

    bool lock(Profile &file) const {
        struct stat st{};
        return attached() && file.open_locked(true) == Read::Loaded && !lstat(dir_.c_str(), &st) &&
               S_ISDIR(st.st_mode) && st.st_uid == owner_ && !(st.st_mode & 0022) && current(file);
    }

    bool store(Profile &file, size_t id, bool png, const std::string &bytes, const Target &target,
               size_t nonce, file_version_t staged = {}, bool committed = false) {
        Header h{format, owner_, id, png, committed ? 2UL : staged.filesystem ? 1UL : 0UL,
                 target.path.size(), bytes.size(), nonce, target.parent, target.version.value_or(file_version_t{}), staged};
        if (!valid(h, target.path, bytes) || !attached() || !current(file)) return false;
        auto sum = digest(h, target.path, bytes);
        std::string error;
        file_version_t next{};
        auto result = file.publish([&](FILE *fp) {
            return fwrite(&h, sizeof(h), 1, fp) == 1 &&
                   fwrite(target.path.data(), 1, h.path_size, fp) == h.path_size &&
                   fwrite(bytes.data(), 1, h.size, fp) == h.size && fwrite(&sum, sizeof(sum), 1, fp) == 1;
        }, [&](const std::string &, int fd) {
            struct stat st{};
            return attached() && private_file(fd, st) && !fversion(fd, &next);
        }, error);
        if (result == SzpontUI::ProfileSave::Saved || result == SzpontUI::ProfileSave::PublishedUnsynced) {
            revision_ = next;
            removed_ = false;
        }
        if (result != SzpontUI::ProfileSave::Saved) return false;
        durable = true;
        return true;
    }

    bool erase(Profile &file) {
        if (!attached() || !current(file)) return false;
        auto path = dir_ + "/" + name() + ".conf";
        int dir = open(dir_.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return false;
        if (!removed_ && !szpont_publish_file(path.c_str(), nullptr, 0, &revision_, nullptr)) removed_ = true;
        bool ok = removed_ && !fsync(dir);
        return !close(dir) && ok;
    }

    bool installed() const { return revision_.filesystem != 0; }
    bool check() const try {
        Profile file(name());
        return !removed_ && lock(file);
    } catch (const std::bad_alloc &) { return false; }
};

} // namespace SzpontDesktop
