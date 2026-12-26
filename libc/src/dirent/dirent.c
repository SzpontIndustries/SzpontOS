#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include "../pthread/tls.h"

extern int64_t __syscall3(int64_t num, int64_t a1, int64_t a2, int64_t a3);
#define SYS_getdents 78

/* Linux returns a batch of variable length records. Keep the extra cursor
 * private so the public DIR and the SzpontOS getdents ABI stay identical. */
typedef struct {
    DIR dir;
    size_t pos, end;
    unsigned char records[1024];
} host_dir_t;

static int host_layout(void) {
    return __szpont_ld_ops && __szpont_ld_ops->linux_stat;
}

DIR *opendir(const char *name) {
    int fd = open(name, O_RDONLY);
    if (fd < 0)
        return NULL;

    DIR *dir = fdopendir(fd);
    if (!dir) {
        close(fd);
        errno = ENOMEM;
        return NULL;
    }
    return dir;
}

DIR *fdopendir(int fd) {
    if (fd < 0)
        return NULL;
    DIR *dir = calloc(1, host_layout() ? sizeof(host_dir_t) : sizeof(DIR));
    if (!dir)
        return NULL;
    dir->fd = fd;
    return dir;
}

int dirfd(DIR *dirp) {
    if (!dirp)
        return -1;
    return dirp->fd;
}

struct dirent *readdir(DIR *dirp) {
    if (!dirp || dirp->fd < 0) {
        errno = EBADF;
        return NULL;
    }

    if (host_layout()) {
        host_dir_t *h = (host_dir_t *)dirp;
        if (h->pos == h->end) {
            ssize_t n = __syscall3(SYS_getdents, dirp->fd, (int64_t)h->records, sizeof(h->records));
            if (n < 0) errno = -n;
            if (n <= 0) return NULL;
            h->pos = 0;
            h->end = n;
        }
        unsigned char *entry = h->records + h->pos;
        uint16_t len;
        if (h->end - h->pos < 20) { errno = EIO; return NULL; }
        memcpy(&len, entry + 16, sizeof(len));
        if (len < 20 || len > h->end - h->pos) { errno = EIO; return NULL; }
        h->pos += len;
        size_t size = strnlen((char *)entry + 18, len - 19);
        if (size >= sizeof(dirp->current.d_name)) { errno = ENAMETOOLONG; return NULL; }
        memcpy(dirp->current.d_name, entry + 18, size);
        dirp->current.d_name[size] = 0;
        memcpy(&dirp->current.d_ino, entry, sizeof(dirp->current.d_ino));
        dirp->current.d_type = entry[len - 1];
        dirp->current.d_namlen = size;
        return &dirp->current;
    }
    ssize_t bytes = __syscall3(SYS_getdents, dirp->fd, (int64_t)&dirp->current, sizeof(struct dirent));
    if (bytes <= 0) {
        if (bytes < 0) errno = (int)-bytes;
        return NULL;
    }
    dirp->current.d_namlen = (uint16_t)strlen(dirp->current.d_name);
    return &dirp->current;
}

void rewinddir(DIR *dirp) {
    if (!dirp || dirp->fd < 0)
        return;
    lseek(dirp->fd, 0, SEEK_SET);
    if (host_layout()) ((host_dir_t *)dirp)->end = ((host_dir_t *)dirp)->pos = 0;
}

int closedir(DIR *dirp) {
    if (!dirp)
        return -1;
    int ret = close(dirp->fd);
    free(dirp);
    return ret;
}

int alphasort(const struct dirent **a, const struct dirent **b) {
    if (!a || !*a || !b || !*b)
        return 0;
    return strcmp((*a)->d_name, (*b)->d_name);
}

int scandir(const char *dirp, struct dirent ***namelist,
            int (*filter)(const struct dirent *),
            int (*compar)(const struct dirent **, const struct dirent **)) {
    if (!dirp || !namelist)
        return -1;

    DIR *d = opendir(dirp);
    if (!d)
        return -1;

    size_t capacity = 16;
    size_t count = 0;
    struct dirent **list = (struct dirent **)malloc(capacity * sizeof(struct dirent *));
    if (!list) {
        closedir(d);
        return -1;
    }

    struct dirent *entry;
    while ((entry = readdir(d)) != NULL) {
        if (filter && !filter(entry))
            continue;

        if (count >= capacity) {
            size_t new_cap = capacity * 2;
            struct dirent **new_list = (struct dirent **)realloc(list, new_cap * sizeof(struct dirent *));
            if (!new_list) {
                for (size_t i = 0; i < count; i++)
                    free(list[i]);
                free(list);
                closedir(d);
                return -1;
            }
            list = new_list;
            capacity = new_cap;
        }

        struct dirent *copy = (struct dirent *)malloc(sizeof(struct dirent));
        if (!copy) {
            for (size_t i = 0; i < count; i++)
                free(list[i]);
            free(list);
            closedir(d);
            return -1;
        }
        memcpy(copy, entry, sizeof(struct dirent));
        list[count++] = copy;
    }

    closedir(d);

    if (compar && count > 1) {
        qsort(list, count, sizeof(struct dirent *), (int (*)(const void *, const void *))compar);
    }

    *namelist = list;
    return (int)count;
}

