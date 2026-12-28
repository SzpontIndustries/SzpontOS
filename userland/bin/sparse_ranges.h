#ifndef SZPONT_SPARSE_RANGES_H
#define SZPONT_SPARSE_RANGES_H

#include <errno.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* Private transfer descriptors: range seeks change their offsets, so all
 * reads (including prefix replay and EOF checks) must be positional. */
typedef struct {
    int fd;
    off_t start, end;
} SparseRange;

/* Cache the next data interval, clipped to the requested prefix. Treat an
 * unsupported mapping as data through the limit, never as a hole. */
static int sparse_next(SparseRange *r, off_t pos, off_t limit) {
    if (pos < r->end) {
        if (r->start < pos) r->start = pos;
        return 0;
    }
    off_t start = RETRY(lseek(r->fd, pos, SEEK_DATA));
    if (start >= limit || (start < 0 && errno == ENXIO)) {
        r->start = r->end = limit;
        return 0;
    }
    if (start >= 0) {
        if (start < pos) return EIO;
        off_t end = RETRY(lseek(r->fd, start, SEEK_HOLE));
        if (end >= 0) {
            if (end <= start) return EIO;
            r->start = start;
            r->end = end < limit ? end : limit;
            return 0;
        }
    }
    int error = errno;
    if (error != EINVAL && error != ESPIPE && error != ENOTSUP && error != ENOSYS) return error;
    r->start = pos;
    r->end = limit;
    return 0;
}

static int sparse_read(int fd, char *buf, size_t count, off_t pos, int eof_error) {
    while (count) {
        ssize_t n = RETRY(pread(fd, buf, count, pos));
        if (n <= 0) return n ? errno : eof_error;
        buf += n;
        pos += n;
        count -= n;
    }
    return 0;
}

/* Skip empty windows but preserve the original write batching exactly:
 * journal recovery counts writes, not extents. Fill only boundary holes
 * in memory, keeping zero probes independent of filesystem block sizes. */
static int sparse_window(SparseRange *r, off_t *pos, off_t size, char *buf, size_t capacity, size_t *count) {
    int error = sparse_next(r, *pos, size);
    if (error) return error;
    if (r->start == size) {
        *count = 0;
        return 0;
    }
    *pos = r->start - r->start % (off_t)capacity;
    *count = size - *pos < (off_t)capacity ? (size_t)(size - *pos) : capacity;
    off_t end = *pos + (off_t)*count;
    off_t cursor = *pos;
    while (cursor < end) {
        off_t start = r->start < end ? r->start : end;
        if (cursor < start) memset(buf + (cursor - *pos), 0, start - cursor);
        if (start == end) break;
        cursor = r->end < end ? r->end : end;
        error = sparse_read(r->fd, buf + (start - *pos), cursor - start, start, EAGAIN);
        if (error || cursor == end) return error;
        error = sparse_next(r, cursor, size);
        if (error) return error;
    }
    return 0;
}

/* Only a common hole is safe to skip. The input may be longer during
 * recovery, but the staged or published output must match exactly. */
static int sparse_compare(int in, int out, off_t size) {
    struct stat st;
    if (RETRY(fstat(out, &st))) return errno;
    if (size < 0 || st.st_size != size) return EIO;
    if (RETRY(fstat(in, &st))) return errno;
    if (st.st_size < size) return EIO;
    SparseRange left = {.fd = in}, right = {.fd = out};
    char a[16384], b[sizeof(a)];
    for (off_t pos = 0; pos < size;) {
        int error = sparse_next(&left, pos, size);
        if (!error) error = sparse_next(&right, pos, size);
        if (error) return error;
        SparseRange *first = left.start <= right.start ? &left : &right;
        pos = first->start;
        while (pos < first->end) {
            off_t remaining = first->end - pos;
            size_t n = remaining < (off_t)sizeof(a) ? (size_t)remaining : sizeof(a);
            error = sparse_read(in, a, n, pos, EIO);
            if (!error) error = sparse_read(out, b, n, pos, EIO);
            if (error) return error;
            if (memcmp(a, b, n)) return EIO;
            pos += n;
        }
    }
    return 0;
}

#endif
