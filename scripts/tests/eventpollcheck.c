/* K1: event descriptors wake poll/select/epoll and work through kqueue.
 * The QEMU harness supplies an external timeout for every infinite wait. */
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/event.h>
#include <sys/eventfd.h>
#include <sys/select.h>
#include <sys/signalfd.h>
#include <sys/timerfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "eventpollcheck line %d: %s (errno=%d)\n", __LINE__, #x, errno); return 1; } } while (0)

enum { COUNTER, TIMER, SIGNAL };
enum { WAIT_POLL, WAIT_SELECT, WAIT_EPOLL, WAIT_KQUEUE, WAIT_READ };

static int exercise(int kind, int mode) {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    int fd = kind == COUNTER ? eventfd(0, EFD_CLOEXEC) : kind == TIMER ?
             timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC) : signalfd(-1, &mask, SFD_CLOEXEC);
    CHECK(fd >= 0);
    int monitor = -1;
    if (mode == WAIT_EPOLL) {
        monitor = epoll_create1(EPOLL_CLOEXEC);
        CHECK(monitor >= 0);
        struct epoll_event event = { .events = EPOLLIN, .data.u64 = 0xdead1234 };
        CHECK(epoll_ctl(monitor, EPOLL_CTL_ADD, fd, &event) == 0);
    } else if (mode == WAIT_KQUEUE) {
        monitor = kqueue();
        CHECK(monitor >= 0);
        struct kevent change;
        EV_SET(&change, fd, EVFILT_READ, EV_ADD, 0, 0, NULL);
        struct timespec zero = {0};
        CHECK(kevent(monitor, &change, 1, NULL, 0, &zero) == 0);
    }
    pid_t child = -1;
    if (kind == TIMER) {
        struct itimerspec spec = { .it_value = { 0, 30000000 } };
        CHECK(timerfd_settime(fd, 0, &spec, NULL) == 0);
    } else {
        pid_t parent = getpid();
        child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (usleep(30000)) _exit(91);
            int rc = kind == COUNTER ? eventfd_write(fd, 7) : kill(parent, SIGUSR1);
            _exit(rc ? 92 : 0);
        }
    }
    if (mode == WAIT_POLL) {
        struct pollfd pfd = { .fd = fd, .events = POLLIN | POLLRDNORM };
        CHECK(poll(&pfd, 1, -1) == 1 && (pfd.revents & (POLLIN | POLLRDNORM)) == (POLLIN | POLLRDNORM));
    } else if (mode == WAIT_SELECT) {
        fd_set readfds;
        FD_ZERO(&readfds);
        FD_SET(fd, &readfds);
        CHECK(select(fd + 1, &readfds, NULL, NULL, NULL) == 1 && FD_ISSET(fd, &readfds));
    } else if (mode == WAIT_EPOLL) {
        struct epoll_event event;
        CHECK(epoll_wait(monitor, &event, 1, -1) == 1 && (event.events & EPOLLIN) && event.data.u64 == 0xdead1234);
    } else if (mode == WAIT_KQUEUE) {
        struct kevent event;
        CHECK(kevent(monitor, NULL, 0, &event, 1, NULL) == 1 && event.ident == (uintptr_t)fd && event.filter == EVFILT_READ);
    }
    if (kind == SIGNAL) {
        struct signalfd_siginfo info;
        CHECK(read(fd, &info, sizeof(info)) == sizeof(info) && info.ssi_signo == SIGUSR1);
    } else {
        uint64_t value;
        CHECK(read(fd, &value, sizeof(value)) == sizeof(value) && value == (kind == COUNTER ? 7U : 1U));
    }
    struct pollfd empty = { .fd = fd, .events = POLLIN | POLLRDNORM };
    CHECK(poll(&empty, 1, 0) == 0);
    if (child >= 0) {
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    if (monitor >= 0) CHECK(close(monitor) == 0);
    CHECK(close(fd) == 0);
    return 0;
}

static int many_descriptors(void) {
    enum { COUNT = 80 };
    struct pollfd fds[COUNT];
    int epfd = epoll_create1(EPOLL_CLOEXEC);
    CHECK(epfd >= 0);
    for (int i = 0; i < COUNT; ++i) {
        fds[i] = (struct pollfd){ .fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC), .events = POLLIN };
        CHECK(fds[i].fd >= 0);
        struct epoll_event ev = { .events = EPOLLIN, .data.u64 = (uint64_t)i };
        CHECK(epoll_ctl(epfd, EPOLL_CTL_ADD, fds[i].fd, &ev) == 0);
    }
    for (int mode = WAIT_POLL; mode <= WAIT_EPOLL; ++mode) {
        pid_t child = fork();
        CHECK(child >= 0);
        if (!child) {
            if (usleep(30000)) _exit(93);
            _exit(eventfd_write(fds[COUNT - 1].fd, 1) ? 94 : 0);
        }
        if (mode == WAIT_POLL) {
            CHECK(poll(fds, COUNT, -1) == 1 && (fds[COUNT - 1].revents & POLLIN));
        } else if (mode == WAIT_SELECT) {
            fd_set reads;
            FD_ZERO(&reads);
            for (int i = 0; i < COUNT; ++i) FD_SET(fds[i].fd, &reads);
            CHECK(select(fds[COUNT - 1].fd + 1, &reads, NULL, NULL, NULL) == 1);
            CHECK(FD_ISSET(fds[COUNT - 1].fd, &reads));
        } else {
            struct epoll_event event;
            CHECK(epoll_wait(epfd, &event, 1, -1) == 1 && event.data.u64 == COUNT - 1);
        }
        uint64_t value;
        CHECK(eventfd_read(fds[COUNT - 1].fd, &value) == 0 && value == 1);
        int status;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
    CHECK(close(epfd) == 0);
    for (int i = 0; i < COUNT; ++i) CHECK(close(fds[i].fd) == 0);
    return 0;
}

static int fault_preserves_notification(void) {
    int fd = eventfd(17, EFD_NONBLOCK);
    CHECK(fd >= 0);
    CHECK(read(fd, (void *)0xffff800000000000UL, 8) == -1 && errno == EFAULT);
    uint64_t value;
    CHECK(eventfd_read(fd, &value) == 0 && value == 17);
    CHECK(close(fd) == 0);
    return 0;
}

int main(void) {
    sigset_t mask, oldmask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &mask, &oldmask) == 0);
    for (int kind = COUNTER; kind <= SIGNAL; ++kind)
        for (int mode = WAIT_POLL; mode <= WAIT_READ; ++mode)
            CHECK(exercise(kind, mode) == 0);
    CHECK(many_descriptors() == 0);
    CHECK(fault_preserves_notification() == 0);
    CHECK(sigprocmask(SIG_SETMASK, &oldmask, NULL) == 0);
    puts("EVENTPOLLCHECK_PASS: eventfd/timerfd/signalfd, poll/select/epoll/kqueue/read, infinite waits, 80 descriptors, EFAULT");
    return 0;
}
