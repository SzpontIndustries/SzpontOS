#pragma once

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <string>
#include <sys/statvfs.h>

namespace SzpontTerminal::ExportRecovery {

// The temporary sibling must fit while the original still exists. Unknown
// capacity is not a refusal: the write and sync results remain authoritative.
inline int capacity(const std::string &folder, size_t bytes) {
    struct statvfs fs{};
    if (statvfs(folder.c_str(), &fs)) return 0;
    if (fs.f_flag & ST_RDONLY) return EROFS;
    uint64_t unit = fs.f_frsize ? fs.f_frsize : fs.f_bsize;
    if (!unit || !fs.f_blocks || fs.f_bavail > fs.f_blocks) return 0;
    return !fs.f_bavail || fs.f_bavail < bytes / unit + (bytes % unit != 0) ? ENOSPC : 0;
}

inline std::string reason(int error) {
    switch (error) {
    case ENOSPC: return "Not enough free space";
#ifdef EDQUOT
    case EDQUOT:
#else
    case 122: // Linux quota errno on older SzpontOS SDKs
#endif
        return "Disk quota exceeded";
    case EROFS: return "Read-only file system";
    case EACCES: case EPERM: return "Access denied";
    case EAGAIN: case EEXIST: case ENOENT: case ENOTDIR: case EISDIR: case ELOOP:
        return "File or folder changed";
    default: return std::strerror(error);
    }
}

} // namespace SzpontTerminal::ExportRecovery
