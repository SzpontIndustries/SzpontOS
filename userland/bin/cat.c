#include <stdio.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <string.h>

static int copy_stream(int fd, const char *name) {
    char buffer[4096];
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count < 0) {
            if (errno == EINTR) continue;
            fprintf(stderr, "cat: %s: %s\n", name, strerror(errno));
            return 1;
        }
        if (!count) return 0;
        ssize_t offset = 0;
        while (offset < count) {
            ssize_t written = write(STDOUT_FILENO, buffer + offset, (size_t)(count - offset));
            if (written < 0 && errno == EINTR) continue;
            if (written <= 0) {
                fprintf(stderr, "cat: standard output: %s\n", strerror(written < 0 ? errno : EIO));
                return 1;
            }
            offset += written;
        }
    }
}

int main(int argc, char *argv[]) {
    if (argc < 2) return copy_stream(STDIN_FILENO, "standard input");
    int status = 0;
    for (int i = 1; i < argc; i++) {
        int from_stdin = !strcmp(argv[i], "-");
        int fd = from_stdin ? STDIN_FILENO : open(argv[i], O_RDONLY);
        if (fd < 0) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
            continue;
        }
        if (copy_stream(fd, argv[i])) status = 1;
        if (!from_stdin && close(fd)) {
            fprintf(stderr, "cat: %s: %s\n", argv[i], strerror(errno));
            status = 1;
        }
    }
    return status;
}
