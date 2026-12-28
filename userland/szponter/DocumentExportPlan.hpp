#pragma once

#include <cerrno>
#include <string>
#include <sys/statvfs.h>
#include <unistd.h>

namespace Szponter {

// Charge the entire sibling before creation. After fsync its blocks are
// already allocated; only recheck the mount and permissions at commit.
inline int check_export_destination(int fd, const std::string &folder, const std::string &path,
                                    bool replacing, size_t pending) {
    struct statvfs fs{};
    if (fstatvfs(fd, &fs)) return errno;
    if (fs.f_flag & ST_RDONLY) return EROFS;
    if (access(folder.c_str(), W_OK | X_OK) || (replacing && access(path.c_str(), W_OK))) return errno;
    if (pending && fs.f_files && !fs.f_favail) return ENOSPC;
    auto unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (pending && unit && fs.f_blocks && fs.f_bavail <= fs.f_blocks &&
        fs.f_bavail < 1 + (pending - 1) / unit) return ENOSPC;
    return 0;
}

} // namespace Szponter
