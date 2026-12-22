/*
 * SzpontOS - POSIX/BSD sys/mount.h
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef _SYS_MOUNT_H
#define _SYS_MOUNT_H

#include <sys/statvfs.h>

#define MS_RDONLY 1UL
#define MS_REMOUNT 32UL
#define MS_MOVE 8192UL

#ifdef __cplusplus
extern "C" {
#endif
int mount(const char *source, const char *target, const char *type, unsigned long flags, const void *data);
int umount2(const char *target, int flags);
int umount(const char *target);
int pivot_root(const char *new_root, const char *put_old);
#ifdef __cplusplus
}
#endif

#endif /* _SYS_MOUNT_H */
