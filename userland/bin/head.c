#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <fcntl.h>
#include <unistd.h>

static int head_fd(int fd, int max_lines) {
    char buf[1024];
    int line_count = 0;
    ssize_t n = 0;

    while (line_count < max_lines && (n = read(fd, buf, sizeof(buf))) > 0) {
        for (ssize_t i = 0; i < n; i++) {
            if (putchar((unsigned char)buf[i]) == EOF) return 1;
            if (buf[i] == '\n') {
                line_count++;
                if (line_count >= max_lines)
                    break;
            }
        }
    }
    if (n < 0) perror("head");
    return n < 0;
}

int main(int argc, char *argv[]) {
    int max_lines = 10;
    int first_file = 1;

    if (argc > 2 && strcmp(argv[1], "-n") == 0) {
        max_lines = atoi(argv[2]);
        if (max_lines <= 0)
            max_lines = 10;
        first_file = 3;
    }

    if (first_file >= argc) {
        return head_fd(STDIN_FILENO, max_lines);
    }

    int status = 0;
    for (int i = first_file; i < argc; i++) {
        int fd = open(argv[i], O_RDONLY, 0);
        if (fd < 0) {
            fprintf(stderr, "head: cannot open '%s'\n", argv[i]);
            status = 1;
            continue;
        }

        if (argc - first_file > 1) {
            printf("==> %s <==\n", argv[i]);
        }

        status |= head_fd(fd, max_lines);
        close(fd);
    }

    return status;
}
