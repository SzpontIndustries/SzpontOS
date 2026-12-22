/* SMP regression: waitpid must not reap a process still tearing down its FDs. */
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "processcheck line %d: %s (errno=%d)\n", __LINE__, #expr, errno); return 1; } } while (0)

static void child(int sequence, int ready, int killed) {
    char path[80];
    snprintf(path, sizeof(path), "/tmp/processcheck-%d", (int)getpid());
    int file = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (file < 0 || write(file, "unlinked data", 13) != 13 || unlink(path) != 0) _exit(249);
    char data[13];
    struct stat st;
    if (pread(file, data, sizeof(data), 0) != sizeof(data) || memcmp(data, "unlinked data", sizeof(data)) ||
        fstat(file, &st) || st.st_nlink != 0) _exit(248);
    for (int i = 0; i < 96; i++)
        if (open("/dev/null", O_RDWR) < 0) _exit(250);
    if (write(ready, "x", 1) != 1) _exit(251);
    if (killed) {
        for (;;) pause();
    }
    if (sequence & 1) syscall(SYS_exit, sequence % 100);
    _exit(sequence % 100);
}

int main(void) {
    /* Independent open descriptions plus dup/fork must keep an unlinked
     * inode alive, including after its old name is reused for a new inode. */
    char path[80];
    snprintf(path, sizeof(path), "/tmp/processcheck-parent-%d", (int)getpid());
    int first = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(first >= 0 && write(first, "A", 1) == 1);
    int second = open(path, O_RDWR), duplicate = dup(first);
    CHECK(second >= 0 && duplicate >= 0 && unlink(path) == 0);
    int replacement = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(replacement >= 0 && write(replacement, "N", 1) == 1);
    pid_t writer = fork();
    CHECK(writer >= 0);
    if (!writer) _exit(pwrite(duplicate, "B", 1, 0) == 1 ? 0 : 247);
    CHECK(close(first) == 0 && close(duplicate) == 0);
    int written = -1;
    CHECK(waitpid(writer, &written, 0) == writer && WIFEXITED(written) && WEXITSTATUS(written) == 0);
    char byte;
    struct stat st;
    CHECK(pread(second, &byte, 1, 0) == 1 && byte == 'B');
    CHECK(fstat(second, &st) == 0 && st.st_nlink == 0 && close(second) == 0);
    CHECK(pread(replacement, &byte, 1, 0) == 1 && byte == 'N');
    CHECK(close(replacement) == 0 && unlink(path) == 0);
    enum { WIDTH = 4, ROUNDS = 128 };
    for (int round = 0; round < ROUNDS; round++) {
        pid_t pids[WIDTH];
        int readers[WIDTH];
        int killed = round % 8 == 7;
        for (int i = 0; i < WIDTH; i++) {
            int pipefd[2];
            CHECK(pipe(pipefd) == 0);
            pids[i] = fork();
            CHECK(pids[i] >= 0);
            if (!pids[i]) {
                close(pipefd[0]);
                child(round * WIDTH + i, pipefd[1], killed);
            }
            CHECK(close(pipefd[1]) == 0);
            readers[i] = pipefd[0];
        }
        for (int i = 0; i < WIDTH; i++) {
            char byte;
            CHECK(read(readers[i], &byte, 1) == 1 && byte == 'x');
            int status = -1;
            if (killed) {
                CHECK(waitpid(pids[i], &status, WNOHANG) == 0 && status == -1);
                CHECK(kill(pids[i], SIGKILL) == 0);
            }
            CHECK(waitpid(pids[i], &status, 0) == pids[i]);
            if (killed) CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
            else CHECK(WIFEXITED(status) && WEXITSTATUS(status) == (round * WIDTH + i) % 100);
            /* Nonblocking EOF proves all write descriptors were closed before
             * the child became waitable, rather than merely descheduled. */
            CHECK(fcntl(readers[i], F_SETFL, O_NONBLOCK) == 0);
            CHECK(read(readers[i], &byte, 1) == 0);
            CHECK(close(readers[i]) == 0);
            CHECK(waitpid(pids[i], &status, WNOHANG) == -1 && errno == ECHILD);
        }
    }
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) _exit(0);
    CHECK(waitpid(pid, (int *)0xffff800000000000UL, 0) == -1 && errno == EFAULT);
    int status = -1;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    puts("PROCESSCHECK_PASS: 512 children, exit/thread_exit/SIGKILL, FD cleanup, wait status/EFAULT");
    return 0;
}
