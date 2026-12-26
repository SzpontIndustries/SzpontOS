#ifndef INSTALL_LIBRARY_H
#define INSTALL_LIBRARY_H

#include <stdbool.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Match VFS normalization after each link expansion, but reject attempts
 * to leave the installed root. The result is relative to that root. */
static inline bool normalize_library(char *path) {
    char *out = path;
    for (char *part = path; *part;) {
        char *end = strchr(part, '/');
        size_t len = end ? (size_t)(end - part) : strlen(part);
        if (len == 2 && !memcmp(part, "..", 2)) {
            if (out == path) return false;
            while (out > path && *--out != '/') {}
        } else if (len && !(len == 1 && *part == '.')) {
            if (out != path) *out++ = '/';
            memmove(out, part, len);
            out += len;
        }
        if (!end) break;
        part = end + 1;
    }
    *out = 0;
    return true;
}

#ifdef __cplusplus
}
#endif
#endif
