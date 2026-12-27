#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

#include <stdbool.h>
#include <stdint.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

int file_transfer(int argc, char **argv, bool move);
typedef enum { MOVE_LIST, MOVE_RESUME, MOVE_ABORT } MoveRecovery;
int move_recovery(MoveRecovery action, const char *id);

#endif
