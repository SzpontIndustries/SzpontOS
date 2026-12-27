#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

#include <stdbool.h>
#include <stdint.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

int file_transfer(int argc, char **argv, bool move);

#endif
