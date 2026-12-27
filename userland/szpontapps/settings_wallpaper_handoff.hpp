#pragma once

#include <SzpontSession/settings_recovery.h>
#include <algorithm>
#include <cstdlib>
#include <cerrno>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace WallpaperHandoff {
inline constexpr char option[] = "--preview-wallpaper-fd";
inline constexpr size_t limit = 32u << 20;
inline constexpr unsigned long seals = F_SEAL_WRITE | F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL;

// Only a sealed, account-owned anonymous file can be a proposal. No path
// from argv is ever opened, persisted or unlinked by Settings.
inline bool inspect(int fd, struct stat &st) {
    int flags = fcntl(fd, F_GET_SEALS, 0UL);
    return flags >= 0 && (flags & seals) == seals && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
           st.st_uid == geteuid() && st.st_size > 0 && uint64_t(st.st_size) <= limit;
}

inline std::string identity(const struct stat &st, const std::string &bytes) {
    return std::to_string(st.st_dev) + ":" + std::to_string(st.st_ino) + ":" + std::to_string(st.st_uid) +
           ":" + std::to_string(st.st_size) + ":" + std::to_string(settings_hash(bytes.data(), bytes.size()));
}

inline bool receive(const char *number, const char *expected, std::string &bytes) {
    char *end{};
    long fd = strtol(number, &end, 10);
    if (fd < 3 || fd > INT32_MAX || *end || std::to_string(fd) != number) return false;
    struct stat st{};
    if (!inspect(fd, st)) return false;
    bytes.resize(st.st_size);
    size_t pos = 0;
    while (pos < bytes.size()) {
        ssize_t n = pread(fd, bytes.data() + pos, std::min<size_t>(65536, bytes.size() - pos), pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        pos += n;
    }
    close(fd);
    return pos == bytes.size() && bytes.compare(0, 8, "\x89PNG\r\n\x1a\n") == 0 && identity(st, bytes) == expected;
}
} // namespace WallpaperHandoff
