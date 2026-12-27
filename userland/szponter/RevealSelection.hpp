#pragma once

#include "DocumentLaunch.hpp"
#include <charconv>
#include <climits>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace Szponter::RevealSelection {
namespace Launch = SzpontDesktop::DocumentLaunch;
using Selection = std::map<std::string, file_version_t>;
inline constexpr size_t limit = 4096;
inline constexpr unsigned long seals = F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL;

inline std::string digest(std::string_view data) {
    std::string result;
    Launch::append_word(result, Launch::checksum(14695981039346656037UL, data));
    return result;
}

// One sealed stream per directory, independent of ELF argv limits. Each
// record is a literal NUL-terminated leaf followed by four native LP64 words.
static_assert(sizeof(file_version_t) == 32);
inline int prepare(const Launch::File &folder, const std::vector<Launch::File> &files,
                   std::vector<std::string> &args) {
    if (files.size() > limit) { errno = E2BIG; return -1; }
    std::string data;
    for (const auto &file : files) {
        auto slash = file.path.rfind('/');
        auto name = file.path.substr(slash + 1);
        if (!Launch::same_object(file.parent, folder.version) || !file.version.filesystem ||
            slash == file.path.npos || name.empty() || name == "." || name == ".." ||
            name.find('\0') != name.npos || file.path.size() >= PATH_MAX) { errno = EINVAL; return -1; }
        data.append(name).push_back('\0');
        data.append(reinterpret_cast<const char *>(&file.version), sizeof(file.version));
    }
    if (data.empty()) { errno = EINVAL; return -1; }
    int fd = memfd_create("szponter-selection", MFD_ALLOW_SEALING);
    if (fd < 0) return -1;
    if (fd <= STDERR_FILENO) {
        int copy = fcntl(fd, F_DUPFD, STDERR_FILENO + 1UL);
        int error = errno;
        close(fd);
        if (copy < 0) { errno = error; return -1; }
        fd = copy;
    }
    auto fail = [&](int error) { close(fd); errno = error; return -1; };
    for (size_t offset = 0; offset < data.size();) {
        ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return fail(n ? errno : EIO);
        offset += n;
    }
    if (fcntl(fd, F_ADD_SEALS, seals) < 0 || lseek(fd, 0, SEEK_SET) < 0) return fail(errno);
    args = {Launch::file_manager, Launch::reveal_selection, std::to_string(fd), digest(data), folder.path};
    if (!Launch::attach(args, {folder})) return fail(errno);
    return fd;
}

inline bool receive(const Launch::DirectoryRequest &request, Selection &selection) {
    const auto &number = request.selection_fd;
    int fd;
    auto end = number.data() + number.size();
    auto parsed = std::from_chars(number.data(), end, fd);
    if (parsed.ec != std::errc{} || parsed.ptr != end || fd <= STDERR_FILENO) return false;
    struct stat st{};
    int flags = fcntl(fd, F_GET_SEALS, 0UL);
    if (flags < 0 || (flags & seals) != seals || fstat(fd, &st) || !S_ISREG(st.st_mode) ||
        st.st_size <= 0 || size_t(st.st_size) > limit * (PATH_MAX + sizeof(file_version_t))) {
        close(fd);
        return false;
    }
    std::string data(st.st_size, '\0');
    for (size_t offset = 0; offset < data.size();) {
        ssize_t n = read(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { close(fd); return false; }
        offset += n;
    }
    if (close(fd) || digest(data) != request.selection_checksum) return false;
    auto base = request.hit.path;
    if (base != "/") base += '/';
    std::string_view remaining(data);
    Selection result;
    size_t count = 0;
    while (!remaining.empty()) {
        auto length = remaining.find('\0');
        if (++count > limit || length == remaining.npos || !length || base.size() + length >= PATH_MAX ||
            remaining.size() - length - 1 < sizeof(file_version_t)) return false;
        auto name = remaining.substr(0, length);
        if (name == "." || name == ".." || name.find('/') != name.npos) return false;
        remaining.remove_prefix(length + 1);
        file_version_t version;
        memcpy(&version, remaining.data(), sizeof(version));
        remaining.remove_prefix(sizeof(version));
        auto [it, inserted] = result.emplace(base + std::string(name), version);
        if (!version.filesystem || (!inserted && !Launch::same_object(it->second, version))) return false;
    }
    selection = std::move(result);
    return true;
}
} // namespace Szponter::RevealSelection
