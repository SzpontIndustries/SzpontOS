#ifndef FILE_TRANSFER_H
#define FILE_TRANSFER_H

#include <stdbool.h>
#include <stdint.h>

/* Additional space at peak, excluding the already allocated destination. */
typedef struct {
    uint64_t minimum_bytes, estimated_bytes, inodes;
} TransferPeak;

int file_transfer(int argc, char **argv, bool move);
/* Keep the bounded input arena in cp only. Paths point into data and never
 * pass through command-line option parsing. */
enum { COPY_LIST_RECORDS = 4096, COPY_LIST_BYTES = 256 * 1024 };
typedef struct {
    char data[COPY_LIST_BYTES];
    char *paths[COPY_LIST_RECORDS];
} CopyList;
int copy_transfer(int argc, char **argv, CopyList *list);
typedef enum { MOVE_LIST, MOVE_RESUME, MOVE_ABORT } MoveRecovery;
int move_recovery(MoveRecovery action, const char *id);

#endif
