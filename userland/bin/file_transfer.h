#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

#include <stdbool.h>
#include <stdint.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

/* Both commands keep the bounded arena off the stack. List entries never
 * pass through command-line option parsing. */
enum { TRANSFER_LIST_RECORDS = 4096, TRANSFER_LIST_BYTES = 256 * 1024 };
typedef struct {
    char data[TRANSFER_LIST_BYTES];
    char *paths[TRANSFER_LIST_RECORDS];
} TransferList;
typedef TransferList CopyList;
int copy_transfer(int argc, char **argv, CopyList *list);
typedef enum { COPY_LIST, COPY_RESUME, COPY_ABORT } CopyRecovery;
int copy_recovery(CopyRecovery action, const char *id);
int move_transfer(int argc, char **argv, TransferList *list);
typedef enum { MOVE_LIST, MOVE_RESUME, MOVE_ABORT } MoveRecovery;
int move_recovery(MoveRecovery action, const char *id);

#endif
