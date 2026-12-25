/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <stdio.h>

int main(int argc, char **argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: rename OLD NEW\n");
        return 2;
    }
    if (rename(argv[1], argv[2]) != 0) {
        perror("rename");
        return 1;
    }
    return 0;
}
