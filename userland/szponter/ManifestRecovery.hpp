#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <climits>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace Szponter::DocumentManifest {

constexpr size_t max_bytes = 512 * 1024;
using Target = SzpontUI::FilePicker::SaveTarget;

inline bool valid(const std::string &path) {
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.back() == '/' ||
        path.find('\0') != path.npos) return false;
    for (size_t start = 1; start < path.size();) {
        auto end = path.find('/', start);
        auto part = std::string_view(path).substr(start, end - start);
        if (part.empty() || part == "." || part == "..") return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

inline std::string folder(const std::string &path) {
    auto slash = path.rfind('/');
    return path.substr(0, slash ? slash : 1);
}

inline bool matches(const file_version_t &a, const file_version_t &b, bool exact = true) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation && (!exact || a.changes == b.changes);
}

// One outstanding publication per account. The profile lock spans preparation,
// the guarded rename and both directory barriers, including during recovery.
enum class Placement { Prepared, Published, Removed, Conflict };
enum class RecoveryAction { Inspect, Sync, Clean, Forget };

struct Intent {
    std::string path, temp, root;
    file_version_t parent{}, previous{}, staged{}, base{}, profile{}, ticket{};
    unsigned long length{}, digest{};

    static unsigned long checksum(std::string_view data) {
        unsigned long value = 14695981039346656037UL;
        for (unsigned char c : data) value = (value ^ c) * 1099511628211UL;
        return value;
    }

    std::string encode() const {
        std::string data = "SZME1";
        auto put = [&](unsigned long n) {
            for (int i = 0; i < 64; i += 8) data.push_back(char(n >> i));
        };
        put(geteuid());
        for (auto id : {parent, previous, staged, base, profile}) {
            put(id.filesystem); put(id.inode); put(id.generation); put(id.changes);
        }
        put(length); put(digest);
        for (auto p : {&path, &temp, &root}) data.append(*p).push_back('\0');
        put(checksum(data));
        return data;
    }

    bool decode(const std::string &data) {
        if (data.size() < 5 + 5 * 32 + 4 * 8 + 3 || data.compare(0, 5, "SZME1")) return false;
        size_t pos = 5;
        auto get = [&] {
            unsigned long n = 0;
            for (int i = 0; i < 64; i += 8) n |= (unsigned long)(unsigned char)data[pos++] << i;
            return n;
        };
        if (get() != geteuid()) return false;
        for (auto id : {&parent, &previous, &staged, &base, &profile})
            *id = {get(), get(), get(), get()};
        length = get(); digest = get();
        for (auto p : {&path, &temp, &root}) {
            auto end = data.find('\0', pos);
            if (end == data.npos) return false;
            *p = data.substr(pos, end - pos);
            pos = end + 1;
        }
        auto prefix = path.substr(0, path.rfind('/') + 1) + ".sz-list-";
        return pos + 8 == data.size() && get() == checksum(std::string_view(data).substr(0, data.size() - 8)) &&
               valid(path) && valid(temp) && temp.rfind(prefix, 0) == 0 && temp.size() == prefix.size() + 6 &&
               folder(temp) == folder(path) && path != temp && length && length <= max_bytes &&
               (root.empty() || ((root == "/" || valid(root)) && base.filesystem)) &&
               staged.filesystem && staged.filesystem == parent.filesystem && !matches(staged, previous, false);
    }
};

class ManifestJournal {
    const std::string name = "szponter-export-" + std::to_string(geteuid());
    const std::string dir = SzpontUI::ProfileIO::profile_directory(), journal = dir + "/" + name + ".conf";
    SzpontUI::ProfileIO::ProfileFile file{name};

    static bool read_bytes(int fd, size_t limit, std::string &bytes) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() ||
            (st.st_mode & 077) || st.st_size <= 0 || size_t(st.st_size) > limit) return false;
        bytes.resize(st.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    static bool named(const std::string &path, const file_version_t &expected, bool exact = true) {
        file_version_t id{};
        if (szpont_lversion(path.c_str(), &id)) return !expected.filesystem && errno == ENOENT;
        return matches(id, expected, exact);
    }

    bool intact(const std::string &path) const {
        int fd = open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC | O_NOCTTY);
        if (fd < 0) return false;
        file_version_t id{};
        std::string bytes;
        bool ok = !fversion(fd, &id) && matches(id, entry.staged) && read_bytes(fd, entry.length, bytes) &&
                  bytes.size() == entry.length && Intent::checksum(bytes) == entry.digest &&
                  !fversion(fd, &id) && matches(id, entry.staged);
        return !close(fd) && ok && named(path, entry.staged);
    }

    int retire(Placement expected) {
        int fd = open(dir.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno;
        int rc = EAGAIN;
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t parent{};
            if (!epoch || fversion(fd, &parent) || !matches(parent, entry.profile, false) ||
                !attached() || placement() != expected) break;
            if (!szpont_publish_sibling(journal.c_str(), nullptr, &entry.ticket, nullptr, &parent, epoch)) {
                rc = fsync(fd) ? errno : 0;
                break;
            }
            rc = errno;
            if (rc != EAGAIN) break;
        }
        close(fd);
        return rc;
    }

public:
    Intent entry;

    bool attached() const {
        return named(dir, entry.profile, false) && named(journal, entry.ticket);
    }

    int open_record(bool preparing) {
        using SzpontUI::ProfileRead;
        auto state = file.open_locked(true);
        if (state != ProfileRead::Loaded) return errno ? errno : EIO;
        state = file.snapshot([&](int fd, const std::string &) {
            std::string data;
            return !fversion(fd, &entry.ticket) && read_bytes(fd, 3 * PATH_MAX + 256, data) && entry.decode(data);
        });
        if (state == ProfileRead::Missing) return preparing ? 0 : ENOENT;
        if (state != ProfileRead::Loaded || !attached()) return EINVAL;
        return preparing ? EBUSY : 0;
    }

    int prepare(const Target &target, const std::string &temp, file_version_t staged,
                std::string_view bytes, const std::string &root, file_version_t base) {
        entry.path = target.path;
        entry.parent = target.parent;
        entry.previous = target.version.value_or(file_version_t{});
        entry.temp = temp;
        entry.staged = staged;
        if (!root.empty()) { entry.root = root; entry.base = base; }
        entry.length = bytes.size();
        entry.digest = Intent::checksum(bytes);
        if (szpont_lversion(dir.c_str(), &entry.profile)) return errno;
        auto data = entry.encode();
        std::string error;
        auto state = file.publish([&](FILE *out) { return fwrite(data.data(), 1, data.size(), out) == data.size(); },
            {}, error, [&](int fd, const std::string &) {
                std::string actual;
                return !fversion(fd, &entry.ticket) && read_bytes(fd, data.size(), actual) && actual == data;
            });
        if (state != SzpontUI::ProfileSave::Saved) return errno == ENOSPC ? ENOSPC : EIO;
        return attached() ? 0 : EAGAIN;
    }

    Placement placement() const {
        if (!attached() || !named(folder(entry.path), entry.parent, false)) return Placement::Conflict;
        if (named(entry.temp, {})) {
            if (named(entry.path, entry.previous)) return Placement::Removed;
            if (named(entry.path, entry.staged) && intact(entry.path)) return Placement::Published;
        } else if (named(entry.path, entry.previous) && named(entry.temp, entry.staged) && intact(entry.temp)) {
            return Placement::Prepared;
        }
        return Placement::Conflict;
    }

    // No recovery action can publish. A crash between guarded unlink and
    // fsync leaves the old destination and an absent staging name to check.
    int finish(RecoveryAction action) {
        if (action == RecoveryAction::Forget) return retire(Placement::Conflict);
        if (action != RecoveryAction::Sync && action != RecoveryAction::Clean) return EINVAL;
        int fd = open(folder(entry.path).c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return errno;
        int rc = EAGAIN;
        auto expected = action == RecoveryAction::Sync ? Placement::Published : Placement::Removed;
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            file_version_t parent{};
            if (!epoch || fversion(fd, &parent) || !matches(parent, entry.parent, false)) break;
            auto state = placement();
            if (action == RecoveryAction::Clean && state == Placement::Prepared) {
                if (szpont_publish_sibling(entry.temp.c_str(), nullptr, &entry.staged, nullptr, &parent, epoch)) {
                    rc = errno;
                    if (rc == EAGAIN) continue;
                    break;
                }
            } else if (state != expected) break;
            rc = fsync(fd) ? errno : retire(expected);
            break;
        }
        close(fd);
        return rc;
    }
};

} // namespace Szponter::DocumentManifest
