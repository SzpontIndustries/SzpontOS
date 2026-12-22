#pragma once

#include <fcntl.h>
#include <string>
#include <unistd.h>

namespace SzpontUI {

// After rename the directory entry also needs to reach stable storage.
inline bool sync_parent_directory(const std::string &path) {
    const auto slash = path.find_last_of('/');
    const auto dir = slash == std::string::npos ? "." : path.substr(0, slash ? slash : 1);
    int fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return false;
    bool synced = fsync(fd) == 0;
    return close(fd) == 0 && synced;
}

} // namespace SzpontUI
