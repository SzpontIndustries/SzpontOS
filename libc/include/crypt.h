/*
 * SzpontOS - POSIX/XPG crypt.h
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#ifndef _CRYPT_H
#define _CRYPT_H
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

char *crypt(const char *key, const char *salt);
int crypt_newhash(const char *key, char *out, size_t size);
int crypt_checkpass(const char *key, const char *encoded);
int crypt_validhash(const char *encoded);

#ifdef __cplusplus
}
#endif

#endif /* _CRYPT_H */
