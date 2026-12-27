/*
 * SzpontOS - POSIX termios and ioctl implementation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <termios.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <stdarg.h>
#include <errno.h>
#include <unistd.h>

extern int64_t __syscall3(int64_t num, int64_t a1, int64_t a2, int64_t a3);

int ioctl(int fd, unsigned long request, ...) {
    va_list args;
    va_start(args, request);
    void *argp = request == TIOCNOTTY ? NULL : va_arg(args, void *);
    va_end(args);

    int64_t ret = __syscall3(SYS_ioctl, fd, (int64_t)request, (int64_t)argp);
    if (ret < 0) {
        errno = (int)-ret;
        return -1;
    }
    return (int)ret;
}

static int termios_error(int error) {
    errno = error;
    return -1;
}

int tcgetattr(int fd, struct termios *termios_p) {
    if (!termios_p) return termios_error(EFAULT);
    return ioctl(fd, TCGETS, termios_p);
}

int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    unsigned long req = TCSETS;
    if (optional_actions == TCSADRAIN)
        req = TCSETSW;
    else if (optional_actions == TCSAFLUSH)
        req = TCSETSF;
    else if (optional_actions != TCSANOW)
        return termios_error(EINVAL);
    if (!termios_p) return termios_error(EFAULT);
    return ioctl(fd, req, (void *)termios_p);
}

int tcflush(int fd, int queue_selector) {
    if (queue_selector != TCIFLUSH && queue_selector != TCOFLUSH && queue_selector != TCIOFLUSH)
        return termios_error(EINVAL);
    return ioctl(fd, TCFLSH, (void *)(intptr_t)queue_selector);
}

int tcflow(int fd, int action) {
    if (action != TCOOFF && action != TCOON && action != TCIOFF && action != TCION)
        return termios_error(EINVAL);
    return ioctl(fd, TCXONC, (void *)(intptr_t)action);
}

int tcsendbreak(int fd, int duration) {
    if (duration < 0) return termios_error(EINVAL);
    return ioctl(fd, TCSBRK, (void *)(intptr_t)duration);
}

int tcdrain(int fd) {
    return ioctl(fd, TCSBRK, (void *)(intptr_t)1);
}

speed_t cfgetispeed(const struct termios *termios_p) {
    if (!termios_p) return (speed_t)termios_error(EINVAL);
    return termios_p->c_ispeed;
}

speed_t cfgetospeed(const struct termios *termios_p) {
    if (!termios_p) return (speed_t)termios_error(EINVAL);
    return termios_p->c_ospeed;
}

int cfsetispeed(struct termios *termios_p, speed_t speed) {
    if (!termios_p || speed > B115200) return termios_error(EINVAL);
    termios_p->c_ispeed = speed == B0 ? termios_p->c_ospeed : speed;
    return 0;
}

int cfsetospeed(struct termios *termios_p, speed_t speed) {
    if (!termios_p || speed > B115200) return termios_error(EINVAL);
    termios_p->c_ospeed = speed;
    return 0;
}

int tcsetsid(int fd, pid_t pid) {
    if (pid <= 0 || pid != getsid(0)) return termios_error(EINVAL);
    return ioctl(fd, TIOCSCTTY, (void *)0);
}

pid_t tcgetsid(int fd) {
    pid_t sid;
    return ioctl(fd, TIOCGSID, &sid) < 0 ? -1 : sid;
}
