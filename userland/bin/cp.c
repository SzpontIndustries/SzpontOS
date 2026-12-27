#include "file_transfer.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--list-pending")) return copy_recovery(COPY_LIST, NULL);
    if (argc == 3 && !strcmp(argv[1], "--resume")) return copy_recovery(COPY_RESUME, argv[2]);
    if (argc == 3 && (!strcmp(argv[1], "--abort") || !strcmp(argv[1], "--cancel")))
        return copy_recovery(COPY_ABORT, argv[2]);
    static CopyList list;
    return copy_transfer(argc, argv, &list);
}
