#include <stdio.h>
#include <string.h>
#include <sys/mount.h>

int main(int argc, char **argv) {
    if (argc != 2) {
        fprintf(stderr, "usage: %s target\n", argv[0]);
        return 1;
    }
    if (umount(argv[1]) != 0) {
        perror("umount");
        return 1;
    }
    return 0;
}
