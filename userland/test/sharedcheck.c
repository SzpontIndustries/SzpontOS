/* Compare the mmap paths for anonymous pages and regular TmpFS files. */
#include <fcntl.h>
#include <stdio.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

static int file_check(void) {
    int fd = open("/tmp/sharedcheck", O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0 || ftruncate(fd, 4096) || pwrite(fd, "A", 1, 0) != 1)
        return 2;
    volatile char *a = mmap(NULL, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    volatile char *b = mmap(NULL, 4096, PROT_READ, MAP_SHARED, fd, 0);
    if (a == MAP_FAILED || b == MAP_FAILED || a[0] != 'A' || b[0] != 'A')
        return 2;
    a[0] = 'B';
    char seen = b[0], on_read;
    if (munmap((void *)a, 4096) || munmap((void *)b, 4096) || fsync(fd) ||
        pread(fd, &on_read, 1, 0) != 1 || close(fd) || unlink("/tmp/sharedcheck"))
        return 2;
    printf("TmpFS MAP_SHARED wrote B, second mapping saw %c, pread saw %c\n", seen, on_read);
    return seen != 'B' || on_read != 'B';
}

static int fork_check(int type) {
    volatile char *p = mmap(NULL, 4096, PROT_READ | PROT_WRITE, type | MAP_ANONYMOUS, -1, 0);
    if (p == MAP_FAILED) return 2;
    p[0] = 'A';
    pid_t child = fork();
    if (child < 0) return 2;
    if (child == 0) {
        p[0] = 'B';
        _exit(p[0] != 'B');
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status)) return 2;
    char seen = p[0];
    if (munmap((void *)p, 4096)) return 2;
    return seen != (type == MAP_SHARED ? 'B' : 'A');
}

int main(void) {
    int file = file_check();
    int priv = fork_check(MAP_PRIVATE);
    int shared = fork_check(MAP_SHARED);
    printf("File=%d private=%d shared=%d\n", file, priv, shared);
    return file | priv | shared;
}
