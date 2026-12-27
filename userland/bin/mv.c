#include "file_transfer.h"
#include <string.h>

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--list-pending")) return move_recovery(MOVE_LIST, NULL);
    if (argc == 3 && !strcmp(argv[1], "--resume")) return move_recovery(MOVE_RESUME, argv[2]);
    if (argc == 3 && !strcmp(argv[1], "--abort")) return move_recovery(MOVE_ABORT, argv[2]);
    static TransferList list;
    return move_transfer(argc, argv, &list);
}
