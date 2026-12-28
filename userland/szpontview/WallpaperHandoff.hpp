#pragma once

#include "../szpontsettings/settings_wallpaper_handoff.hpp"
#include <atomic>
#include <sys/mman.h>
#include <sys/wait.h>

namespace WallpaperHandoff {
class Proposal {
    int fd_{-1};
    std::string number_, identity_;
public:
    Proposal() = default;
    Proposal(const Proposal &) = delete;
    Proposal &operator=(const Proposal &) = delete;
    ~Proposal() { if (fd_ >= 0) close(fd_); }

    int prepare(const std::string &png, const std::atomic<bool> &cancelled) {
        fd_ = memfd_create("szpontview-wallpaper", MFD_CLOEXEC | MFD_ALLOW_SEALING);
        if (fd_ < 0) return errno;
        if (fd_ < 3) return EBADF;
        for (size_t pos = 0; pos < png.size();) {
            if (cancelled) return ECANCELED;
            ssize_t n = write(fd_, png.data() + pos, std::min<size_t>(65536, png.size() - pos));
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return n ? errno : EIO;
            pos += n;
        }
        struct stat st{};
        if (fcntl(fd_, F_ADD_SEALS, seals) || !inspect(fd_, st) || size_t(st.st_size) != png.size()) return EIO;
        number_ = std::to_string(fd_);
        identity_ = identity(st, png);
        return 0;
    }

    // Launch only after the UI accepts the completed frame. The intermediate
    // child is reaped here; the pipe closes on exec, not on Settings exit.
    bool launch() const {
        constexpr char path[] = "/usr/bin/szpontsettings";
        char *args[] = {const_cast<char *>(path), const_cast<char *>(option), const_cast<char *>(number_.c_str()),
                        const_cast<char *>(identity_.c_str()), nullptr};
        int errors[2];
        if (pipe2(errors, O_CLOEXEC)) return false;
        pid_t child = fork();
        if (!child) {
            close(errors[0]);
            pid_t settings = fork();
            if (settings > 0) _exit(0);
            if (!settings && !fcntl(fd_, F_SETFD, 0UL)) execv(path, args);
            while (write(errors[1], "!", 1) < 0 && errno == EINTR) {}
            _exit(1);
        }
        close(errors[1]);
        int status{};
        pid_t done = -1;
        if (child > 0) do { done = waitpid(child, &status, 0); } while (done < 0 && errno == EINTR);
        char error;
        ssize_t n;
        do { n = read(errors[0], &error, 1); } while (n < 0 && errno == EINTR);
        close(errors[0]);
        return done > 0 && WIFEXITED(status) && !WEXITSTATUS(status) && !n;
    }
};
} // namespace WallpaperHandoff
