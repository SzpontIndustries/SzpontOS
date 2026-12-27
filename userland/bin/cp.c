#include "file_transfer.h"

int main(int argc, char **argv) {
    static CopyList list;
    return copy_transfer(argc, argv, &list);
}
