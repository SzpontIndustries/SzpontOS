/* Supply raw SzpontOS syscall results to the host build of /bin/sync. */
#include <errno.h>
#include <stdlib.h>
#include <sys/syscall.h>

long test_syscall(long number, ...) {
    if (number != SYS_sync)
        return -EINVAL;
    return getenv("SYNC_TEST_EIO") ? -EIO : 0;
}
