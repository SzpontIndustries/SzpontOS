#ifndef SZPONT_DESKTOP_READY_H
#define SZPONT_DESKTOP_READY_H

#include <SzpontSession/session_settings.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>

#define DESKTOP_READY_FD "SZPONT_DESKTOP_READY_FD"
#define DESKTOP_READY_MS 30000

/* Only a descriptor crosses exec. The two ends independently capture the
 * account and file identity; never use a path supplied by the client. */
typedef struct {
    pid_t pid;
    uid_t uid;
    file_version_t parent, version;
} desktop_ready_t;

static inline int desktop_native_client(const char *name) {
    return !strcmp(name, "szpontdesktop") || !strcmp(name, "/usr/bin/szpontdesktop") ||
           !strcmp(name, "/bin/szpontdesktop");
}

static inline int desktop_take_ready_fd(void) {
    const char *value = getenv(DESKTOP_READY_FD);
    if (!value) return -1;
    char *end;
    long number = strtol(value, &end, 10);
    int valid = *value >= '0' && *value <= '9' && !*end && number > 2 && number <= INT_MAX;
    unsetenv(DESKTOP_READY_FD);
    if (!valid) return -1;
    int fd = (int)number;
    /* socketpair credentials are those of the launcher, before fork/exec. */
    struct ucred peer;
    socklen_t length = sizeof(peer);
    if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &length) || length != sizeof(peer) ||
        peer.pid != getpid() || peer.uid != geteuid() || peer.gid != getegid()) return -1;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || session_system_only() ||
        getuid() != geteuid() || getgid() != getegid()) {
        close(fd);
        return -1;
    }
    return fd;
}

static inline long desktop_clock_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return now.tv_sec * 1000L + now.tv_nsec / 1000000L;
}

static inline int desktop_wait_ready(int fd, pid_t launcher, const session_update_t *source) {
    desktop_ready_t message;
    long start = desktop_clock_ms();
    if (start < 0) return 0;
    for (size_t pos = 0; pos < sizeof(message);) {
        long now = desktop_clock_ms();
        if (now < start || now - start >= DESKTOP_READY_MS) return 0;
        struct pollfd p = {fd, POLLIN, 0};
        int status = poll(&p, 1, DESKTOP_READY_MS - (now - start));
        if (status < 0 && errno == EINTR) continue;
        if (status <= 0 || !(p.revents & POLLIN)) return 0;
        ssize_t n = recv(fd, (char *)&message + pos, sizeof(message) - pos, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) continue;
        if (n <= 0) return 0;
        pos += n;
    }
    return message.pid == launcher && message.uid == geteuid() &&
           session_same_object(&message.parent, &source->parent) &&
           session_same_version(&message.version, &source->base);
}

#endif
