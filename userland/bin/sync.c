/*
 * SzpontOS - sync utility (/bin/sync)
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <errno.h>
#include <stdio.h>
#include <sys/syscall.h>
#include <unistd.h>

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;
    /* POSIX sync() discards the kernel's flush result. */
    long result = syscall(SYS_sync);
    if (result < 0) {
        errno = (int)-result;
        perror("sync");
        return 1;
    }
    return 0;
}
