#pragma once

#include <cerrno>
#include <charconv>
#include <fcntl.h>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace NanoCompletion {
// One nonblocking pipe per command. Started precedes exactly one PTY result;
// EOF without a result means the terminal disappeared, never success.
enum Event : unsigned char { Started = 1, Failed, Exited, Signaled, Lost, Manual };
struct Message { Event event; unsigned char code; };

inline int receive_fd(std::string_view value) {
    int fd{};
    auto end = value.data() + value.size();
    auto parsed = std::from_chars(value.data(), end, fd);
    if (parsed.ec != std::errc{} || parsed.ptr != end || fd <= STDERR_FILENO) return -1;
    struct stat info{};
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || (flags & (O_ACCMODE | O_NONBLOCK)) != (O_WRONLY | O_NONBLOCK) ||
        fstat(fd, &info) || !S_ISFIFO(info.st_mode) || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) return -1;
    return fd;
}

inline void send(int fd, Event event, int code = 0) {
    Message message{event, static_cast<unsigned char>(code)};
    while (write(fd, &message, sizeof(message)) < 0 && errno == EINTR) {}
}
} // namespace NanoCompletion
