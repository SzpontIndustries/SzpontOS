#pragma once

#include <SzpontUI/Widgets/Controls.hpp>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <fcntl.h>
#include <set>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace Szponter::DocumentManifest {

// Keep the wire format within xdg-open --files0-from's limits.
constexpr size_t max_bytes = 512 * 1024, max_paths = 4096;
using File = SzpontUI::FilePicker::OpenFile;
using Target = SzpontUI::FilePicker::SaveTarget;

inline bool valid(const std::string &path) {
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX || path.back() == '/') return false;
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

inline bool current(const File &file) {
    file_version_t now{};
    return !szpont_lversion(folder(file.path).c_str(), &now) && matches(now, file.parent, false) &&
           !szpont_lversion(file.path.c_str(), &now) && matches(now, file.version);
}

inline int load(const File &source, std::vector<File> &files) {
    if (!current(source)) return EAGAIN;
    int fd = open(source.path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC | O_NOCTTY);
    if (fd < 0) return errno;
    struct stat st{};
    file_version_t id{};
    int error = fstat(fd, &st) || fversion(fd, &id) ? errno : 0;
    if (!error && (!S_ISREG(st.st_mode) || !matches(id, source.version) || st.st_size <= 0)) error = EINVAL;
    if (!error && size_t(st.st_size) > max_bytes) error = EFBIG;
    std::string bytes(error ? 0 : size_t(st.st_size), '\0');
    for (size_t pos = 0; pos < bytes.size();) {
        auto n = read(fd, bytes.data() + pos, bytes.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        pos += n;
    }
    if (!error && (fversion(fd, &id) || !matches(id, source.version) || !current(source))) error = EAGAIN;
    if (close(fd) && !error) error = errno;
    if (error) return error;

    std::set<std::string> seen;
    size_t records = 0;
    for (size_t pos = 0; pos < bytes.size();) {
        auto end = bytes.find('\0', pos);
        if (end == std::string::npos) return EINVAL;
        if (++records > max_paths) return EFBIG;
        auto path = bytes.substr(pos, end - pos);
        if (!valid(path)) return EINVAL;
        if (seen.insert(path).second) files.push_back({std::move(path), {}, {}});
        pos = end + 1;
    }
    return 0;
}

// Publication and durability are separate outcomes: never retry a successful
// rename just because the directory barrier failed.
inline int save(const Target &target, const std::vector<File> &files, bool &published) {
    if (files.empty() || files.size() > max_paths || !valid(target.path)) return EINVAL;
    std::string bytes;
    for (const auto &file : files) {
        if (!valid(file.path) || file.path == target.path ||
            (target.version && matches(file.version, *target.version, false))) return EINVAL;
        bytes.append(file.path).push_back('\0');
        if (bytes.size() > max_bytes) return EFBIG;
    }
    if (target.conflict()) return EAGAIN;
    if (target.version && access(target.path.c_str(), W_OK)) return errno;
    auto dir = folder(target.path);
    int parent = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (parent < 0) return errno;
    file_version_t id{}, staged{};
    int error = 0;
    if (fversion(parent, &id) || !matches(id, target.parent, false)) error = EAGAIN;
    auto temp = target.path.substr(0, target.path.rfind('/') + 1) + ".sz-list-XXXXXX";
    int fd = error ? -1 : mkstemp(temp.data());
    if (fd < 0 && !error) error = errno;
    if (fd >= 0) {
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = write(fd, bytes.data() + pos, bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = n ? errno : EIO; break; }
            pos += n;
        }
        if (fversion(fd, &staged) && !error) error = errno;
        if (!error && fsync(fd)) error = errno;
        if (close(fd) && !error) error = errno;
    }
    if (!error && fsync(parent)) error = errno;
    if (!error) for (const auto &file : files) {
        if (!current(file) || access(file.path.c_str(), R_OK)) { error = EAGAIN; break; }
    }
    auto change = [&](bool publish) {
        for (int attempt = 0; attempt < 4; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (!epoch || fversion(parent, &id) || !matches(id, target.parent, false)) return EAGAIN;
            if (publish && target.conflict()) return EAGAIN;
            if (!szpont_publish_sibling(temp.c_str(), publish ? target.path.c_str() : nullptr, &staged,
                    publish && target.version ? &*target.version : nullptr, &id, epoch)) return 0;
            if (errno != EAGAIN) return errno;
            if (epoch == szpont_tree_epoch()) break;
        }
        return EAGAIN;
    };
    if (!error) error = change(true);
    if (!error) {
        published = true;
        if (fsync(parent)) error = errno;
    } else if (staged.filesystem) change(false);
    if (close(parent) && !error) error = errno;
    return error;
}

} // namespace Szponter::DocumentManifest
