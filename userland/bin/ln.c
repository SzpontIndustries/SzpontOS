/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <stdio.h>
#include <string.h>
#include <unistd.h>

int main(int argc, char **argv) {
    int symbolic = argc > 1 && strcmp(argv[1], "-s") == 0;
    if (argc != 3 + symbolic) {
        fprintf(stderr, "usage: ln [-s] TARGET LINK_NAME\n");
        return 2;
    }
    const char *target = argv[1 + symbolic], *name = argv[2 + symbolic];
    if ((symbolic ? symlink(target, name) : link(target, name)) != 0) {
        perror(name);
        return 1;
    }
    return 0;
}
