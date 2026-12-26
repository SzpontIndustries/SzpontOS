/* epoll ready-queue regression; also runnable against the host Linux ABI. */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE 1
#endif
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(x) do { if (!(x)) { fprintf(stderr, "[EPOLLTEST] FAIL %s:%d: %s (errno=%d)\n", __func__, __LINE__, #x, errno); return 1; } } while (0)

static int pipe_edges(void) {
    int p[2], ep = epoll_create1(EPOLL_CLOEXEC);
    CHECK(ep >= 0 && pipe2(p, O_NONBLOCK | O_CLOEXEC) == 0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET, .data.u64 = 17 }, out;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0);
    CHECK(epoll_wait(ep, &out, 1, 1) == 0);
    for (int i = 0; i < 64; ++i) {
        CHECK(write(p[1], "AB", 2) == 2);
        CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && out.data.u64 == 17 && (out.events & EPOLLIN));
        CHECK(epoll_wait(ep, &out, 1, 0) == 0); /* Still readable, no new source notification. */
        char byte;
        CHECK(read(p[0], &byte, 1) == 1 && byte == 'A');
        CHECK(epoll_wait(ep, &out, 1, 0) == 0); /* Partial drain is not a read edge. */
        CHECK(read(p[0], &byte, 1) == 1 && byte == 'B');
        /* No wait observes the empty pipe before the next write. */
    }
    ev.events = EPOLLIN | EPOLLET | EPOLLONESHOT;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) == 0);
    CHECK(write(p[1], "C", 1) == 1);
    CHECK(epoll_wait(ep, &out, 1, 1000) == 1);
    CHECK(write(p[1], "D", 1) == 1 && epoll_wait(ep, &out, 1, 0) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) == 0);
    CHECK(epoll_wait(ep, &out, 1, 0) == 1); /* MOD rearms already-ready data. */
    CHECK(epoll_wait(ep, &out, 1, 0) == 0);
    ev.events = EPOLLIN | EPOLLET;
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, p[0], &ev) == 0);
    CHECK(close(p[1]) == 0);
    CHECK(epoll_wait(ep, &out, 1, 1000) == 1 && (out.events & EPOLLHUP) && (out.events & EPOLLIN));
    char data[2];
    CHECK(read(p[0], data, 2) == 2 && !memcmp(data, "CD", 2));
    CHECK(epoll_wait(ep, &out, 1, 0) == 0);
    CHECK(read(p[0], data, 2) == 0);
    CHECK(close(p[0]) == 0 && close(ep) == 0);
    puts("[EPOLLTEST] PASS: ET refill/partial drain, ONESHOT/MOD and HUP");
    return 0;
}

static int description_lifetime(void) {
    int p[2], newer[2], ep = epoll_create1(0);
    CHECK(ep >= 0 && pipe2(p, O_NONBLOCK) == 0);
    int original = p[0], alias = dup(p[0]);
    CHECK(alias >= 0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET, .data.u64 = 111 }, out[4];
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, original, &ev) == 0);
    CHECK(close(original) == 0);
    CHECK(pipe2(newer, O_NONBLOCK) == 0 && newer[0] == original);
    ev.data.u64 = 222;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, newer[0], &ev) == 0);
    CHECK(write(p[1], "x", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 111);
    CHECK(epoll_ctl(ep, EPOLL_CTL_MOD, alias, &ev) == -1 && errno == ENOENT);
    CHECK(write(newer[1], "y", 1) == 1);
    CHECK(epoll_wait(ep, out, 4, 1000) == 1 && out[0].data.u64 == 222);
    CHECK(epoll_ctl(ep, EPOLL_CTL_DEL, newer[0], NULL) == 0);
    CHECK(close(alias) == 0); /* Last old description reference removes only the old interest. */
    CHECK(epoll_wait(ep, out, 4, 0) == 0);
    CHECK(close(newer[0]) == 0 && close(newer[1]) == 0 && close(p[1]) == 0 && close(ep) == 0);

    CHECK(pipe2(p, O_NONBLOCK) == 0);
    ep = epoll_create1(0);
    CHECK(ep >= 0);
    ev.data.u64 = 333;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &ev) == 0);
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        if (close(p[0]) || write(p[1], "z", 1) != 1) _exit(91);
        struct epoll_event event;
        _exit(epoll_wait(ep, &event, 1, 1000) == 1 && event.data.u64 == 333 ? 0 : 92);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    CHECK(close(p[0]) == 0 && close(p[1]) == 0 && close(ep) == 0);
    puts("[EPOLLTEST] PASS: dup, reused FD numbers, last close and inherited epoll");
    return 0;
}

static int counters_and_faults(void) {
    int fd = eventfd(2, EFD_NONBLOCK | EFD_SEMAPHORE), ep = epoll_create1(0);
    CHECK(fd >= 0 && ep >= 0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET, .data.u64 = 44 }, out;
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev) == 0);
    CHECK(epoll_wait(ep, &out, 1, 0) == 1); /* Data existed before ADD. */
    uint64_t value;
    CHECK(eventfd_read(fd, &value) == 0 && value == 1);
    CHECK(epoll_wait(ep, &out, 1, 0) == 0); /* Reading semaphore must not manufacture IN. */
    CHECK(eventfd_read(fd, &value) == 0 && value == 1);
    CHECK(eventfd_write(fd, 1) == 0);
    CHECK(epoll_wait(ep, (void *)0xffff800000000000UL, 1, 0) == -1 && errno == EFAULT);
    CHECK(epoll_wait(ep, &out, 1, 0) == 1 && out.data.u64 == 44);
    CHECK(epoll_wait(ep, &out, 1, 0) == 0);
    CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fd, (void *)0xffff800000000000UL) == -1 && errno == EFAULT);
    CHECK(close(fd) == 0 && close(ep) == 0);
    puts("[EPOLLTEST] PASS: ready-at-ADD, eventfd semaphore and invalid userspace pointers");
    return 0;
}

static int fairness(void) {
    enum { COUNT = 80 };
    int ep = epoll_create1(0), fds[COUNT], seen[COUNT] = {0};
    CHECK(ep >= 0);
    for (int i = 0; i < COUNT; ++i) {
        fds[i] = eventfd(1, EFD_NONBLOCK);
        CHECK(fds[i] >= 0);
        struct epoll_event ev = { .events = EPOLLIN, .data.u64 = (uint64_t)i };
        CHECK(epoll_ctl(ep, EPOLL_CTL_ADD, fds[i], &ev) == 0);
    }
    for (int i = 0; i < COUNT * 2; ++i) {
        struct epoll_event out;
        CHECK(epoll_wait(ep, &out, 1, 0) == 1 && out.data.u64 < COUNT);
        ++seen[out.data.u64];
    }
    for (int i = 0; i < COUNT; ++i) CHECK(seen[i] == 2 && close(fds[i]) == 0);
    CHECK(close(ep) == 0);
    puts("[EPOLLTEST] PASS: LT round-robin with 80 continuously ready descriptions");
    return 0;
}

static int exclusive(void) {
    int p[2], a = epoll_create1(0), b = epoll_create1(0);
    CHECK(a >= 0 && b >= 0 && pipe2(p, O_NONBLOCK) == 0);
    struct epoll_event ev = { .events = EPOLLIN | EPOLLET | EPOLLEXCLUSIVE }, out;
    CHECK(epoll_ctl(a, EPOLL_CTL_ADD, p[0], &ev) == 0 && epoll_ctl(b, EPOLL_CTL_ADD, p[0], &ev) == 0);
    for (int i = 0; i < 8; ++i) {
        CHECK(write(p[1], "x", 1) == 1);
        int count = epoll_wait(a, &out, 1, 0) + epoll_wait(b, &out, 1, 0);
        CHECK(count >= 1 && count <= 2); /* Linux permits one or more exclusive waiters. */
        char byte;
        CHECK(read(p[0], &byte, 1) == 1);
    }
    CHECK(epoll_ctl(a, EPOLL_CTL_MOD, p[0], &ev) == -1 && errno == EINVAL);
    CHECK(close(a) == 0 && close(b) == 0 && close(p[0]) == 0 && close(p[1]) == 0);
    puts("[EPOLLTEST] PASS: exclusive source notifications and flag validation");
    return 0;
}

static int masked_wait(void) {
    sigset_t blocked, old, temporary, current;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGUSR1);
    CHECK(sigprocmask(SIG_BLOCK, &blocked, &old) == 0);
    temporary = old;
    sigdelset(&temporary, SIGUSR1);
    int ep = epoll_create1(0);
    CHECK(ep >= 0 && kill(getpid(), SIGUSR1) == 0);
    struct epoll_event out;
    CHECK(epoll_pwait(ep, &out, 1, -1, &temporary) == -1 && errno == EINTR);
    CHECK(sigprocmask(SIG_SETMASK, NULL, &current) == 0 && sigismember(&current, SIGUSR1) == 1);
    /* Linux delivered the handler; SzpontOS currently retains this nonfatal
     * pending signal. Consume it before restoring the original mask. */
    int signal_fd = signalfd(-1, &blocked, SFD_NONBLOCK);
    CHECK(signal_fd >= 0);
    struct signalfd_siginfo info;
    ssize_t count = read(signal_fd, &info, sizeof(info));
    CHECK((count == sizeof(info) && info.ssi_signo == SIGUSR1) || (count == -1 && errno == EAGAIN));
    CHECK(close(signal_fd) == 0 && close(ep) == 0 && sigprocmask(SIG_SETMASK, &old, NULL) == 0);
    puts("[EPOLLTEST] PASS: epoll_pwait pending signal, EINTR and mask restoration");
    return 0;
}

static void signal_received(int sig) { (void)sig; }

typedef struct {
    int epfd;
    unsigned started, stop, failed;
} close_race_t;

static void *wait_during_close(void *arg) {
    close_race_t *race = arg;
    __atomic_store_n(&race->started, 1, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&race->stop, __ATOMIC_ACQUIRE)) {
        struct epoll_event out[4];
        int count = epoll_wait(race->epfd, out, 4, 0);
        if (count < 0) __atomic_store_n(&race->failed, 1, __ATOMIC_RELEASE);
        for (int i = 0; i < count; ++i)
            if (!(out[i].events & EPOLLIN) || out[i].data.u64 != 8181)
                __atomic_store_n(&race->failed, 1, __ATOMIC_RELEASE);
    }
    return NULL;
}

static int concurrent_close(void) {
    close_race_t race = { .epfd = epoll_create1(0) };
    CHECK(race.epfd >= 0);
    pthread_t waiter;
    CHECK(pthread_create(&waiter, NULL, wait_during_close, &race) == 0);
    while (!__atomic_load_n(&race.started, __ATOMIC_ACQUIRE)) sched_yield();
    for (int i = 0; i < 512; ++i) {
        int fd = eventfd(1, EFD_NONBLOCK);
        CHECK(fd >= 0);
        struct epoll_event ev = { .events = EPOLLIN | EPOLLET | EPOLLONESHOT, .data.u64 = 8181 };
        CHECK(epoll_ctl(race.epfd, EPOLL_CTL_ADD, fd, &ev) == 0);
        if (i & 1) CHECK(epoll_ctl(race.epfd, EPOLL_CTL_MOD, fd, &ev) == 0);
        if (i % 3 == 0) CHECK(epoll_ctl(race.epfd, EPOLL_CTL_DEL, fd, NULL) == 0);
        CHECK(close(fd) == 0);
    }
    __atomic_store_n(&race.stop, 1, __ATOMIC_RELEASE);
    CHECK(pthread_join(waiter, NULL) == 0 && !race.failed);
    struct epoll_event out;
    CHECK(epoll_wait(race.epfd, &out, 1, 0) == 0 && close(race.epfd) == 0);
    puts("[EPOLLTEST] PASS: 512 concurrent ADD/MOD/DEL/final-close cycles during epoll_wait");
    return 0;
}

int main(void) {
    CHECK(signal(SIGUSR1, signal_received) != SIG_ERR);
    CHECK(pipe_edges() == 0);
    CHECK(description_lifetime() == 0);
    CHECK(counters_and_faults() == 0);
    CHECK(fairness() == 0);
    CHECK(exclusive() == 0);
    CHECK(masked_wait() == 0);
    CHECK(concurrent_close() == 0);
    puts("[EPOLLTEST] ALL TESTS PASSED!");
    return 0;
}
