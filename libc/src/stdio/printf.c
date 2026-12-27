#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <string.h>
#include <ctype.h>
#include <math.h>
#include <errno.h>
#include <limits.h>
#include <stdint.h>
#include <sys/syscall.h>
#include <sys/wait.h>

static FILE g_stdin_file = {.fd = STDIN_FILENO, .flags = 0, .error = 0, .eof = 0, .unget = 0, .has_unget = 0};
static FILE g_stdout_file = {.fd = STDOUT_FILENO, .flags = 0, .error = 0, .eof = 0, .unget = 0, .has_unget = 0};
static FILE g_stderr_file = {.fd = STDERR_FILENO, .flags = 0, .error = 0, .eof = 0, .unget = 0, .has_unget = 0};

FILE *stdin = &g_stdin_file;
FILE *stdout = &g_stdout_file;
FILE *stderr = &g_stderr_file;

FILE *fopen(const char *pathname, const char *mode) {
    if (!pathname || !mode)
        return NULL;
    int flags = 0;
    if (strchr(mode, '+')) {
        flags = O_RDWR;
        if (strchr(mode, 'w'))
            flags |= (O_CREAT | O_TRUNC);
        else if (strchr(mode, 'a'))
            flags |= (O_CREAT | O_APPEND);
    } else if (strchr(mode, 'w')) {
        flags = O_WRONLY | O_CREAT | O_TRUNC;
    } else if (strchr(mode, 'a')) {
        flags = O_WRONLY | O_CREAT | O_APPEND;
    } else {
        flags = O_RDONLY;
    }

    int fd = open(pathname, flags, 0644);
    if (fd < 0)
        return NULL;

    FILE *f = (FILE *)malloc(sizeof(FILE));
    if (!f) {
        close(fd);
        return NULL;
    }
    memset(f, 0, sizeof(FILE));
    f->fd = fd;
    f->flags = flags;
    f->buf = (unsigned char *)malloc(BUFSIZ);
    if (f->buf) {
        f->buf_size = BUFSIZ;
        f->own_buf = 1;
        f->buf_mode = _IOFBF;
    } else {
        f->buf_mode = _IONBF;
    }
    return f;
}

FILE *fdopen(int fd, const char *mode) {
    (void)mode;
    if (fd < 0)
        return NULL;
    FILE *f = (FILE *)malloc(sizeof(FILE));
    if (!f)
        return NULL;
    memset(f, 0, sizeof(FILE));
    f->fd = fd;
    f->buf = (unsigned char *)malloc(BUFSIZ);
    if (f->buf) {
        f->buf_size = BUFSIZ;
        f->own_buf = 1;
        f->buf_mode = _IOFBF;
    } else {
        f->buf_mode = _IONBF;
    }
    return f;
}

FILE *freopen(const char *pathname, const char *mode, FILE *stream) {
    if (stream && stream->fd >= 0) {
        close(stream->fd);
    }
    FILE *new_f = fopen(pathname, mode);
    if (!new_f)
        return NULL;
    if (stream) {
        if (stream->own_buf && stream->buf) {
            free(stream->buf);
        }
        memcpy(stream, new_f, sizeof(FILE));
        free(new_f);
        return stream;
    }
    return new_f;
}

FILE *open_memstream(char **bufp, size_t *sizep) {
    if (!bufp || !sizep) {
        errno = EINVAL;
        return NULL;
    }

    FILE *f = (FILE *)calloc(1, sizeof(FILE));
    if (!f) {
        errno = ENOMEM;
        return NULL;
    }

    f->fd = -1;
    f->flags = O_RDWR;
    f->is_memstream = 1;
    f->mem_bufp = bufp;
    f->mem_sizep = sizep;
    f->mem_capacity = 64;
    f->mem_buf = (char *)malloc(f->mem_capacity);
    if (!f->mem_buf) {
        free(f);
        errno = ENOMEM;
        return NULL;
    }
    f->mem_buf[0] = '\0';
    f->mem_size = 0;
    f->mem_pos = 0;

    *bufp = f->mem_buf;
    *sizep = 0;

    return f;
}

int fclose(FILE *stream) {
    if (!stream)
        return EOF;
    if (stream->is_memstream) {
        fflush(stream);
        free(stream);
        return 0;
    }
    int result = 0;
    if (stream->fd >= 0) {
        if (close(stream->fd) < 0) result = EOF;
        stream->fd = -1;
    }
    if (stream->own_buf && stream->buf) {
        free(stream->buf);
        stream->buf = NULL;
    }
    if (stream != stdin && stream != stdout && stream != stderr) {
        free(stream);
    }
    return result;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (!ptr || !stream || size == 0 || nmemb == 0)
        return 0;
    if (stream->is_memstream)
        return 0;
    size_t total_bytes = size * nmemb;
    size_t bytes_read = 0;
    uint8_t *dst = (uint8_t *)ptr;

    while (stream->has_unget && bytes_read < total_bytes) {
        dst[bytes_read++] = (uint8_t)stream->unget;
        stream->unget >>= 8;
        --stream->has_unget;
    }

    /* 1. Consume existing buffered bytes */
    while (bytes_read < total_bytes && stream->buf && stream->buf_pos < stream->buf_end) {
        dst[bytes_read++] = stream->buf[stream->buf_pos++];
    }

    if (bytes_read >= total_bytes) {
        return bytes_read / size;
    }

    /* 2. Direct read if unbuffered or large chunk */
    if (stream->buf_mode == _IONBF || !stream->buf || (total_bytes - bytes_read) >= stream->buf_size) {
        while (bytes_read < total_bytes) {
            ssize_t ret = read(stream->fd, dst + bytes_read, total_bytes - bytes_read);
            if (ret < 0) {
                stream->error = 1;
                break;
            }
            if (ret == 0) {
                stream->eof = 1;
                break;
            }
            bytes_read += ret;
        }
    } else {
        /* 3. Refill buffer */
        ssize_t ret = read(stream->fd, stream->buf, stream->buf_size);
        if (ret > 0) {
            stream->buf_pos = 0;
            stream->buf_end = (size_t)ret;
            while (bytes_read < total_bytes && stream->buf_pos < stream->buf_end) {
                dst[bytes_read++] = stream->buf[stream->buf_pos++];
            }
        } else if (ret == 0) {
            stream->eof = 1;
        } else {
            stream->error = 1;
        }
    }

    return bytes_read / size;
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (!size || !nmemb)
        return 0;
    if (!stream || !ptr || nmemb > SIZE_MAX / size) {
        if (stream) stream->error = 1;
        errno = (!stream || !ptr) ? EINVAL : EOVERFLOW;
        return 0;
    }
    size_t total_bytes = size * nmemb;

    if (stream->is_memstream) {
        if (stream->mem_pos > LONG_MAX || total_bytes > LONG_MAX - stream->mem_pos) {
            stream->error = 1;
            errno = EOVERFLOW;
            return 0;
        }
        size_t needed = stream->mem_pos + total_bytes + 1;
        if (needed > stream->mem_capacity) {
            size_t new_cap = needed;
            if (stream->mem_capacity <= LONG_MAX / 2 && stream->mem_capacity * 2 > needed)
                new_cap = stream->mem_capacity * 2;
            char *new_buf = (char *)realloc(stream->mem_buf, new_cap);
            if (!new_buf) {
                stream->error = 1;
                errno = ENOMEM;
                return 0;
            }
            stream->mem_buf = new_buf;
            stream->mem_capacity = new_cap;
        }
        if (stream->mem_pos > stream->mem_size) {
            memset(stream->mem_buf + stream->mem_size, 0, stream->mem_pos - stream->mem_size);
        }

        memcpy(stream->mem_buf + stream->mem_pos, ptr, total_bytes);
        stream->mem_pos += total_bytes;
        if (stream->mem_pos > stream->mem_size) {
            stream->mem_size = stream->mem_pos;
        }
        stream->mem_buf[stream->mem_size] = '\0';
        *stream->mem_bufp = stream->mem_buf;
        *stream->mem_sizep = stream->mem_size;
        return nmemb;
    }

    if (stream->fd < 0) {
        stream->error = 1;
        errno = EBADF;
        return 0;
    }
    size_t bytes_written = 0;
    const uint8_t *src = (const uint8_t *)ptr;

    while (bytes_written < total_bytes) {
        size_t remaining = total_bytes - bytes_written;
        size_t request = remaining > SSIZE_MAX ? SSIZE_MAX : remaining;
        ssize_t ret = write(stream->fd, src + bytes_written, request);
        if (ret < 0 && errno == EINTR)
            continue;
        if (ret <= 0 || (size_t)ret > request) {
            if (ret >= 0) errno = EIO;
            stream->error = 1;
            break;
        }
        bytes_written += ret;
    }
    return bytes_written / size;
}

int fseek(FILE *stream, long offset, int whence) {
    if (!stream)
        return -1;

    if (stream->is_memstream) {
        long base = 0;
        if (whence == SEEK_CUR) {
            base = (long)stream->mem_pos;
        } else if (whence == SEEK_END) {
            base = (long)stream->mem_size;
        } else if (whence != SEEK_SET) {
            errno = EINVAL;
            return -1;
        }
        if (offset > LONG_MAX - base) {
            errno = EOVERFLOW;
            return -1;
        }
        if (offset < -base) {
            errno = EINVAL;
            return -1;
        }
        stream->has_unget = 0;
        stream->eof = 0;
        stream->buf_pos = 0;
        stream->buf_end = 0;
        stream->mem_pos = (size_t)(base + offset);
        return 0;
    }

    if (whence == SEEK_CUR) {
        /* Reconcile unread buffer bytes and ungetc byte before relative lseek */
        if (stream->buf && stream->buf_end > stream->buf_pos) {
            offset -= (long)(stream->buf_end - stream->buf_pos);
        }
        offset -= stream->has_unget;
    }

    stream->has_unget = 0;
    stream->eof = 0;
    stream->buf_pos = 0;
    stream->buf_end = 0;

    off_t ret = lseek(stream->fd, (off_t)offset, whence);
    return (ret == (off_t)-1) ? -1 : 0;
}

long ftell(FILE *stream) {
    if (!stream)
        return -1;
    if (stream->is_memstream)
        return (long)stream->mem_pos;
    long pos = (long)lseek(stream->fd, 0, SEEK_CUR);
    if (pos >= 0 && stream->buf && stream->buf_end > stream->buf_pos) {
        pos -= (long)(stream->buf_end - stream->buf_pos);
    }
    if (pos > 0 && stream->has_unget) {
        pos -= stream->has_unget;
    }
    return pos;
}

int fseeko(FILE *stream, off_t offset, int whence) {
    return fseek(stream, (long)offset, whence);
}

off_t ftello(FILE *stream) {
    return (off_t)ftell(stream);
}

void rewind(FILE *stream) {
    if (stream)
        fseek(stream, 0, SEEK_SET);
}

int fflush(FILE *stream) {
    if (!stream)
        return 0;
    if (stream->is_memstream) {
        if (stream->mem_buf) {
            stream->mem_buf[stream->mem_size] = '\0';
            *stream->mem_bufp = stream->mem_buf;
            *stream->mem_sizep = stream->mem_size;
        }
    }
    return 0;
}

int feof(FILE *stream) {
    return stream ? stream->eof : 1;
}

int ferror(FILE *stream) {
    return stream ? stream->error : 1;
}

void clearerr(FILE *stream) {
    if (stream) {
        stream->error = 0;
        stream->eof = 0;
    }
}

int fileno(FILE *stream) {
    return stream ? stream->fd : -1;
}

int fgetc(FILE *stream) {
    if (!stream)
        return EOF;
    if (stream->has_unget) {
        int c = (unsigned char)stream->unget;
        stream->unget >>= 8;
        --stream->has_unget;
        return c;
    }
    if (stream->buf_mode == _IONBF || !stream->buf) {
        uint8_t c;
        ssize_t ret = read(stream->fd, &c, 1);
        if (ret <= 0) {
            if (ret == 0)
                stream->eof = 1;
            else
                stream->error = 1;
            return EOF;
        }
        return (int)c;
    }

    if (stream->buf_pos >= stream->buf_end) {
        ssize_t ret = read(stream->fd, stream->buf, stream->buf_size);
        if (ret <= 0) {
            if (ret == 0)
                stream->eof = 1;
            else
                stream->error = 1;
            return EOF;
        }
        stream->buf_pos = 0;
        stream->buf_end = (size_t)ret;
    }

    return (int)stream->buf[stream->buf_pos++];
}

char *fgets(char *s, int size, FILE *stream) {
    if (!s || size <= 0 || !stream)
        return NULL;
    int i = 0;
    while (i < size - 1) {
        int c = fgetc(stream);
        if (c == EOF) {
            if (i == 0)
                return NULL;
            break;
        }
        s[i++] = (char)c;
        if (c == '\n')
            break;
    }
    s[i] = '\0';
    return s;
}

int fputc(int c, FILE *stream) {
    if (!stream)
        return EOF;
    unsigned char ch = (unsigned char)c;
    return (fwrite(&ch, 1, 1, stream) == 1) ? (int)ch : EOF;
}

int fputs(const char *s, FILE *stream) {
    if (!s || !stream)
        return EOF;
    size_t len = strlen(s);
    if (fwrite(s, 1, len, stream) != len) return EOF;
    return len > INT_MAX ? INT_MAX : (int)len;
}

int ungetc(int c, FILE *stream) {
    if (!stream || c == EOF || stream->has_unget >= (int)sizeof(stream->unget))
        return EOF;
    stream->unget = (stream->unget << 8) | (unsigned char)c;
    ++stream->has_unget;
    stream->eof = 0;
    return (unsigned char)c;
}

ssize_t getdelim(char **lineptr, size_t *n, int delimiter, FILE *stream) {
    if (!lineptr || !n || !stream)
        return -1;
    if (!*lineptr || *n == 0) {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (!*lineptr)
            return -1;
    }

    size_t pos = 0;
    while (1) {
        int c = fgetc(stream);
        if (c == EOF) {
            if (pos == 0)
                return -1;
            break;
        }

        if (pos + 2 >= *n) {
            size_t new_n = *n * 2;
            char *new_ptr = (char *)realloc(*lineptr, new_n);
            if (!new_ptr)
                return -1;
            *lineptr = new_ptr;
            *n = new_n;
        }

        (*lineptr)[pos++] = (char)c;
        if (c == delimiter)
            break;
    }
    (*lineptr)[pos] = '\0';
    return (ssize_t)pos;
}

ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    return getdelim(lineptr, n, '\n', stream);
}

static const char *hex_digits_lower = "0123456789abcdef";
static const char *hex_digits_upper = "0123456789ABCDEF";

static int format_uint(char *buf, uint64_t val, int base, bool uppercase) {
    const char *digits = uppercase ? hex_digits_upper : hex_digits_lower;
    char tmp[65];
    int pos = 0;

    if (val == 0) {
        tmp[pos++] = '0';
    } else {
        while (val > 0) {
            tmp[pos++] = digits[val % base];
            val /= base;
        }
    }

    for (int i = 0; i < pos; i++)
        buf[i] = tmp[pos - i - 1];
    return pos;
}

static int format_float(char *tmp, double val, int precision) {
    if (precision < 0)
        precision = 6;
    if (precision > 20)
        precision = 20;

    if (isnan(val) || isinf(val)) {
        strcpy(tmp, isnan(val) ? "nan" : (val < 0 ? "-inf" : "inf"));
        return (int)strlen(tmp);
    }

    int pos = 0;

    bool negative = (val < 0.0);
    if (negative) {
        val = -val;
    }

    /* Round to the requested precision */
    double round_adder = 0.5;
    for (int i = 0; i < precision; i++) {
        round_adder /= 10.0;
    }
    val += round_adder;

    unsigned long long int_part = (unsigned long long)val;
    double frac_part = val - (double)int_part;

    /* Integer part */
    char int_buf[64];
    int int_pos = 0;
    if (int_part == 0) {
        int_buf[int_pos++] = '0';
    } else {
        while (int_part > 0) {
            int_buf[int_pos++] = (char)('0' + (int_part % 10));
            int_part /= 10;
        }
    }

    if (negative) {
        tmp[pos++] = '-';
    }

    for (int i = int_pos - 1; i >= 0; i--) {
        tmp[pos++] = int_buf[i];
    }

    if (precision > 0) {
        tmp[pos++] = '.';
        for (int i = 0; i < precision; i++) {
            frac_part *= 10.0;
            int digit = (int)frac_part;
            if (digit > 9)
                digit = 9;
            tmp[pos++] = (char)('0' + digit);
            frac_part -= (double)digit;
        }
    }
    tmp[pos] = '\0';

    return pos;
}

static int parse_field(const char **p) {
    int value = 0;
    while (**p >= '0' && **p <= '9') {
        int digit = *(*p)++ - '0';
        if (value > (INT_MAX - digit) / 10)
            return -1;
        value = value * 10 + digit;
    }
    return value;
}

/* Count the entire span, but only touch bytes that fit before the terminator. */
struct format_output {
    char *buf;
    size_t limit, count;
};

static bool emit(struct format_output *out, const char *src, char fill, size_t len) {
    if (len > INT_MAX - out->count)
        return false;
    if (len && out->count < out->limit) {
        size_t n = out->limit - out->count;
        if (n > len) n = len;
        if (src) memcpy(out->buf + out->count, src, n);
        else memset(out->buf + out->count, fill, n);
    }
    out->count += len;
    return true;
}

int vsnprintf(char *buf, size_t size, const char *fmt, va_list args) {
    struct format_output out = {buf, buf && size ? size - 1 : 0, 0};
    if (!fmt || (!buf && size)) {
        errno = EINVAL;
        return -1;
    }
    const char *p = fmt;

    while (*p) {
        if (*p != '%') {
            const char *start = p;
            while (*p && *p != '%') p++;
            if (!emit(&out, start, 0, p - start)) goto overflow;
            continue;
        }

        p++; /* Skip '%' */
        if (*p == '%') {
            if (!emit(&out, p, 0, 1)) goto overflow;
            p++;
            continue;
        }

        bool left_align = false;
        char pad = ' ';
        int width = 0;
        int precision = -1;
        bool is_long = false;

        /* Parse flags */
        while (*p == '-' || *p == '0' || *p == '+' || *p == ' ' || *p == '#') {
            if (*p == '-')
                left_align = true;
            else if (*p == '0' && !left_align)
                pad = '0';
            p++;
        }

        if (left_align)
            pad = ' ';

        /* Parse width */
        if (*p == '*') {
            int w = va_arg(args, int);
            if (w == INT_MIN) goto overflow;
            if (w < 0) {
                left_align = true;
                width = -w;
            } else {
                width = w;
            }
            p++;
        } else {
            width = parse_field(&p);
            if (width < 0) goto overflow;
        }

        /* Parse precision */
        if (*p == '.') {
            p++;
            if (*p == '*') {
                precision = va_arg(args, int);
                p++;
            } else {
                precision = parse_field(&p);
                if (precision < 0) goto overflow;
            }
        }

        /* Parse length modifier */
        if (*p == 'l') {
            is_long = true;
            p++;
            if (*p == 'l')
                p++;
        } else if (*p == 'z' || *p == 'j' || *p == 't') {
            is_long = true;
            p++;
        } else if (*p == 'h') {
            p++;
            if (*p == 'h')
                p++;
        }

        char item_buf[128]; /* Numeric digits only; strings and padding bypass it. */
        const char *item = item_buf, *prefix = "";
        size_t item_len = 0, zeros = 0, trailing = 0;
        bool integer = false;

        /* Specifier */
        switch (*p) {
        case 'c': {
            char c = (char)va_arg(args, int);
            item_buf[0] = c;
            item_buf[1] = '\0';
            item_len = 1;
            break;
        }
        case 's': {
            item = va_arg(args, const char *);
            if (!item) item = "(null)";
            item_len = precision < 0 ? strlen(item) : strnlen(item, (size_t)precision);
            break;
        }
        case 'd':
        case 'i': {
            int64_t val = is_long ? va_arg(args, int64_t) : (int64_t)va_arg(args, int);
            integer = true;
            if (val < 0) prefix = "-";
            item_len = format_uint(item_buf, val < 0 ? 0 - (uint64_t)val : (uint64_t)val, 10, false);
            break;
        }
        case 'o':
        case 'u':
        case 'x':
        case 'X':
        case 'p': {
            bool upper = (*p == 'X');
            uint64_t val = (*p == 'p') ? (uintptr_t)va_arg(args, void *)
                                       : (is_long ? va_arg(args, uint64_t) : (uint64_t)va_arg(args, unsigned int));
            integer = true;
            if (*p == 'p') prefix = "0x";
            int base = *p == 'o' ? 8 : (*p == 'u' ? 10 : 16);
            item_len = format_uint(item_buf, val, base, upper);
            break;
        }
        case 'f':
        case 'F':
        case 'g':
        case 'G':
        case 'e':
        case 'E': {
            double val = va_arg(args, double);
            item_len = format_float(item_buf, val, precision);
            if (precision > 20 && !isnan(val) && !isinf(val)) trailing = precision - 20;
            break;
        }
        default: {
            if (*p) {
                item_buf[0] = *p;
                item_buf[1] = '\0';
                item_len = 1;
            }
            break;
        }
        }

        if (integer && precision >= 0) {
            if (!precision && *p != 'p' && item_len == 1 && item[0] == '0') item_len = 0;
            if ((size_t)precision > item_len) zeros = precision - item_len;
        }
        size_t prefix_len = strlen(prefix);
        size_t field = prefix_len + zeros + item_len + trailing;
        size_t spaces = (size_t)width > field ? width - field : 0;
        if (integer && !left_align && pad == '0' && precision < 0) {
            zeros = spaces;
            spaces = 0;
        }
        if ((!left_align && !emit(&out, NULL, ' ', spaces)) ||
            !emit(&out, prefix, 0, prefix_len) || !emit(&out, NULL, '0', zeros) ||
            !emit(&out, item, 0, item_len) || !emit(&out, NULL, '0', trailing) ||
            (left_align && !emit(&out, NULL, ' ', spaces)))
            goto overflow;

        if (*p)
            p++;
    }

    if (size) buf[out.count < out.limit ? out.count : out.limit] = '\0';
    return (int)out.count;

overflow:
    if (size) buf[out.count < out.limit ? out.count : out.limit] = '\0';
    errno = EOVERFLOW;
    return -1;
}

int snprintf(char *str, size_t size, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vsnprintf(str, size, format, args);
    va_end(args);
    return len;
}

int sprintf(char *str, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vsprintf(str, format, args);
    va_end(args);
    return len;
}

int vsprintf(char *str, const char *format, va_list ap) {
    return vsnprintf(str, SIZE_MAX, format, ap);
}

int vprintf(const char *format, va_list ap) {
    return vfprintf(stdout, format, ap);
}

int printf(const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vprintf(format, args);
    va_end(args);
    return len;
}

/* With no scratch space the caller always receives an owned string. */
static int format_result(char **result, char *scratch, size_t capacity, const char *format, va_list ap) {
    va_list args;
    va_copy(args, ap);
    int len = vsnprintf(scratch, capacity, format, args);
    va_end(args);
    if (len < 0) return -1;
    if ((size_t)len < capacity) {
        *result = scratch;
        return len;
    }

    capacity = (size_t)len + 1;
    char *buf = malloc(capacity);
    if (!buf) {
        errno = ENOMEM;
        return -1;
    }
    va_copy(args, ap);
    len = vsnprintf(buf, capacity, format, args);
    va_end(args);
    if (len < 0 || (size_t)len >= capacity) {
        int err = len < 0 ? errno : EOVERFLOW;
        free(buf);
        errno = err;
        return -1;
    }
    *result = buf;
    return len;
}

int vfprintf(FILE *stream, const char *format, va_list ap) {
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    char scratch[BUFSIZ], *buf;
    int len = format_result(&buf, scratch, sizeof(scratch), format, ap);
    if (len < 0) {
        stream->error = 1;
        return -1;
    }
    size_t written = fwrite(buf, 1, (size_t)len, stream);
    if (buf != scratch) {
        int err = errno;
        free(buf);
        errno = err;
    }
    return written == (size_t)len ? len : -1;
}

int fprintf(FILE *stream, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vfprintf(stream, format, args);
    va_end(args);
    return len;
}

int vdprintf(int fd, const char *format, va_list ap) {
    FILE stream = {.fd = fd, .flags = O_WRONLY, .buf_mode = _IONBF};
    return vfprintf(&stream, format, ap);
}

int dprintf(int fd, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vdprintf(fd, format, args);
    va_end(args);
    return len;
}

int vasprintf(char **strp, const char *format, va_list ap) {
    if (!strp) {
        errno = EINVAL;
        return -1;
    }
    *strp = NULL;
    return format_result(strp, NULL, 0, format, ap);
}

int asprintf(char **strp, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int len = vasprintf(strp, format, args);
    va_end(args);
    return len;
}

int puts(const char *s) {
    int len = fputs(s, stdout);
    if (len < 0 || fputc('\n', stdout) == EOF) return EOF;
    return len < INT_MAX ? len + 1 : INT_MAX;
}

int putchar(int c) {
    return fputc(c, stdout);
}

int getchar(void) {
    char c;
    ssize_t bytes = read(STDIN_FILENO, &c, 1);
    return (bytes == 1) ? (unsigned char)c : EOF;
}

void perror(const char *s) {
    if (s && *s) {
        fprintf(stderr, "%s: %s\n", s, strerror(errno));
    } else {
        fprintf(stderr, "%s\n", strerror(errno));
    }
}

int sscanf(const char *str, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int count = vsscanf(str, format, args);
    va_end(args);
    return count;
}

int vsscanf(const char *str, const char *format, va_list ap) {
    if (!str || !format)
        return 0;
    int count = 0;
    const char *s = str;
    const char *f = format;

    while (*f && *s) {
        if (isspace((unsigned char)*f)) {
            while (isspace((unsigned char)*f))
                f++;
            while (isspace((unsigned char)*s))
                s++;
            continue;
        }

        if (*f != '%') {
            if (*f++ != *s++)
                return count;
            continue;
        }

        f++; /* Skip '%' */
        if (*f == '%') {
            if (*s++ != '%')
                return count;
            f++;
            continue;
        }

        int is_long = 0;
        if (*f == 'l') {
            is_long = 1;
            f++;
        }

        switch (*f) {
        case 'd':
        case 'i': {
            char *end;
            long val = strtol(s, &end, 10);
            if (end == s)
                return count;
            if (is_long) {
                long *p = va_arg(ap, long *);
                *p = val;
            } else {
                int *p = va_arg(ap, int *);
                *p = (int)val;
            }
            s = end;
            count++;
            break;
        }
        case 'u': {
            char *end;
            unsigned long val = strtoul(s, &end, 10);
            if (end == s)
                return count;
            if (is_long) {
                unsigned long *p = va_arg(ap, unsigned long *);
                *p = val;
            } else {
                unsigned int *p = va_arg(ap, unsigned int *);
                *p = (unsigned int)val;
            }
            s = end;
            count++;
            break;
        }
        case 'x':
        case 'X':
        case 'p': {
            char *end;
            unsigned long val = strtoul(s, &end, 16);
            if (end == s)
                return count;
            if (is_long || *f == 'p') {
                unsigned long *p = va_arg(ap, unsigned long *);
                *p = val;
            } else {
                unsigned int *p = va_arg(ap, unsigned int *);
                *p = (unsigned int)val;
            }
            s = end;
            count++;
            break;
        }
        case 'o': {
            char *end;
            unsigned long val = strtoul(s, &end, 8);
            if (end == s)
                return count;
            if (is_long) {
                unsigned long *p = va_arg(ap, unsigned long *);
                *p = val;
            } else {
                unsigned int *p = va_arg(ap, unsigned int *);
                *p = (unsigned int)val;
            }
            s = end;
            count++;
            break;
        }
        case 's': {
            char *p = va_arg(ap, char *);
            while (isspace((unsigned char)*s))
                s++;
            int i = 0;
            while (*s && !isspace((unsigned char)*s)) {
                p[i++] = *s++;
            }
            p[i] = '\0';
            if (i > 0)
                count++;
            break;
        }
        case 'c': {
            char *p = va_arg(ap, char *);
            *p = *s++;
            count++;
            break;
        }
        case 'f':
        case 'F':
        case 'e':
        case 'E':
        case 'g':
        case 'G': {
            char *end = NULL;
            double val = strtod(s, &end);
            if (end == s)
                return count;
            if (is_long) {
                double *p = va_arg(ap, double *);
                *p = val;
            } else {
                float *p = va_arg(ap, float *);
                *p = (float)val;
            }
            s = end;
            count++;
            break;
        }
        case '[': {
            f++;
            int invert = 0;
            if (*f == '^') {
                invert = 1;
                f++;
            }
            unsigned char set[256] = {0};
            if (*f == ']') {
                set[(unsigned char)*f++] = 1;
            }
            while (*f && *f != ']') {
                if (*f == '-' && *(f - 1) != '[' && *(f + 1) != ']' && *(f + 1) != '\0') {
                    unsigned char start = (unsigned char)*(f - 1);
                    unsigned char end = (unsigned char)*(f + 1);
                    for (unsigned int c = start; c <= end; c++) {
                        set[(unsigned char)c] = 1;
                    }
                    f += 2;
                } else {
                    set[(unsigned char)*f++] = 1;
                }
            }
            char *p = va_arg(ap, char *);
            int i = 0;
            while (*s) {
                unsigned char c = (unsigned char)*s;
                if (invert) {
                    if (set[c])
                        break;
                } else {
                    if (!set[c])
                        break;
                }
                p[i++] = *s++;
            }
            p[i] = '\0';
            if (i > 0)
                count++;
            else
                return count;
            break;
        }
        default:
            return count;
        }
        f++;
    }
    return count;
}

int fscanf(FILE *stream, const char *format, ...) {
    va_list args;
    va_start(args, format);
    int count = vfscanf(stream, format, args);
    va_end(args);
    return count;
}

int vfscanf(FILE *stream, const char *format, va_list ap) {
    char buf[1024];
    if (!fgets(buf, sizeof(buf), stream))
        return EOF;
    return vsscanf(buf, format, ap);
}

int setvbuf(FILE *stream, char *buf, int mode, size_t size) {
    if (!stream) {
        errno = EINVAL;
        return -1;
    }
    if (mode != _IOFBF && mode != _IOLBF && mode != _IONBF) {
        errno = EINVAL;
        return -1;
    }

    fflush(stream);

    if (stream->own_buf && stream->buf) {
        free(stream->buf);
        stream->buf = NULL;
        stream->own_buf = 0;
    }

    stream->buf_mode = mode;
    if (mode == _IONBF) {
        stream->buf = NULL;
        stream->buf_size = 0;
    } else {
        size_t alloc_size = (size == 0) ? BUFSIZ : size;
        if (buf) {
            stream->buf = (unsigned char *)buf;
            stream->buf_size = alloc_size;
            stream->own_buf = 0;
        } else {
            stream->buf = (unsigned char *)malloc(alloc_size);
            if (stream->buf) {
                stream->buf_size = alloc_size;
                stream->own_buf = 1;
            } else {
                stream->buf_size = 0;
                stream->buf_mode = _IONBF;
                return -1;
            }
        }
    }
    stream->buf_pos = 0;
    stream->buf_end = 0;
    return 0;
}

void setbuf(FILE *stream, char *buf) {
    setvbuf(stream, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}

int rename(const char *oldpath, const char *newpath) {
    if (!oldpath || !newpath) {
        errno = EINVAL;
        return -1;
    }
    int64_t ret = __syscall2(SYS_rename, (int64_t)oldpath, (int64_t)newpath);
    if (ret < 0) {
        errno = (int)-ret;
        return -1;
    }
    return 0;
}

int fversion(int fd, file_version_t *version) {
    int64_t rc = __syscall2(SYS_fversion, fd, (int64_t)version);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

static int tree_op(int op, const char *path, const char *to, const void *data, unsigned long epoch) {
    int64_t rc = __syscall5(SYS_tree_op, op, (int64_t)path, (int64_t)to, (int64_t)data, epoch);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

int szpont_lversion(const char *path, file_version_t *version) {
    return tree_op(1, path, NULL, version, 0);
}

int szpont_stage(const char *path, const char *target, file_version_t *version) {
    return tree_op(2, path, target, version, 0);
}

unsigned long szpont_tree_epoch(void) { return __syscall1(SYS_tree_op, 0); }

int szpont_publish_tree(const char *from, const char *to, const file_version_t *version,
                        const file_version_t *parent, unsigned long epoch) {
    file_version_t pair[2] = {*version, {0}};
    if (parent) pair[1] = *parent;
    return tree_op(3, from, to, pair, epoch);
}

int szpont_publish_file(const char *oldpath, const char *newpath, unsigned flags,
                        const file_version_t *source, const file_version_t *destination) {
    int64_t rc = __syscall5(SYS_publish_file, (int64_t)oldpath, (int64_t)newpath, flags,
                            (int64_t)source, (int64_t)destination);
    if (rc < 0) { errno = -rc; return -1; }
    return 0;
}

static int publish_sibling(unsigned op, const char *oldpath, const char *newpath, const file_version_t *source,
                           const file_version_t *destination, const file_version_t *parent, unsigned long epoch) {
    if (!source || !parent || (destination && !destination->filesystem)) { errno = EINVAL; return -1; }
    file_version_t versions[3] = {*source, {0}, *parent};
    if (destination) versions[1] = *destination;
    return tree_op(op, oldpath, newpath, versions, epoch);
}

int szpont_publish_sibling(const char *oldpath, const char *newpath, const file_version_t *source,
                           const file_version_t *destination, const file_version_t *parent, unsigned long epoch) {
    return publish_sibling(4, oldpath, newpath, source, destination, parent, epoch);
}

int szpont_publish_link(const char *oldpath, const char *newpath, const file_version_t *source,
                        const file_version_t *destination, const file_version_t *parent, unsigned long epoch) {
    return publish_sibling(5, oldpath, newpath, source, destination, parent, epoch);
}

int renameat2(const char *oldpath, const char *newpath, unsigned flags) {
    if (!oldpath || !newpath) {
        errno = EINVAL;
        return -1;
    }
    int64_t ret = __syscall3(SYS_renameat2, (int64_t)oldpath, (int64_t)newpath, (int64_t)flags);
    if (ret < 0) {
        errno = (int)-ret;
        return -1;
    }
    return 0;
}

int remove(const char *pathname) {
    if (!pathname) {
        errno = EINVAL;
        return -1;
    }
    int64_t r = __syscall1(SYS_unlink, (int64_t)pathname);
    if (r < 0) {
        r = __syscall1(SYS_rmdir, (int64_t)pathname);
    }
    if (r < 0) {
        errno = (int)-r;
        return -1;
    }
    return 0;
}

#define MAX_POPEN_ENTRIES 32
static struct {
    FILE *stream;
    pid_t pid;
} s_popen_list[MAX_POPEN_ENTRIES];

FILE *popen(const char *command, const char *type) {
    if (!command || !type) {
        errno = EINVAL;
        return NULL;
    }

    int read_mode = 0;
    if (type[0] == 'r') {
        read_mode = 1;
    } else if (type[0] == 'w') {
        read_mode = 0;
    } else {
        errno = EINVAL;
        return NULL;
    }

    int slot = -1;
    for (int i = 0; i < MAX_POPEN_ENTRIES; i++) {
        if (!s_popen_list[i].stream) {
            slot = i;
            break;
        }
    }
    if (slot == -1) {
        errno = EMFILE;
        return NULL;
    }

    int p[2];
    if (pipe(p) < 0) {
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        close(p[0]);
        close(p[1]);
        return NULL;
    }

    if (pid == 0) {
        /* Child process */
        if (read_mode) {
            close(p[0]);
            if (p[1] != STDOUT_FILENO) {
                dup2(p[1], STDOUT_FILENO);
                close(p[1]);
            }
        } else {
            close(p[1]);
            if (p[0] != STDIN_FILENO) {
                dup2(p[0], STDIN_FILENO);
                close(p[0]);
            }
        }

        for (int i = 0; i < MAX_POPEN_ENTRIES; i++) {
            if (s_popen_list[i].stream && s_popen_list[i].stream->fd >= 0) {
                close(s_popen_list[i].stream->fd);
            }
        }

        execl("/bin/sh", "sh", "-c", command, (char *)NULL);
        _exit(127);
    }

    /* Parent process */
    FILE *stream = NULL;
    if (read_mode) {
        close(p[1]);
        stream = fdopen(p[0], "r");
    } else {
        close(p[0]);
        stream = fdopen(p[1], "w");
    }

    if (!stream) {
        int err = errno;
        close(read_mode ? p[0] : p[1]);
        waitpid(pid, NULL, 0);
        errno = err;
        return NULL;
    }

    s_popen_list[slot].stream = stream;
    s_popen_list[slot].pid = pid;
    return stream;
}

int pclose(FILE *stream) {
    if (!stream) {
        errno = EINVAL;
        return -1;
    }

    int slot = -1;
    for (int i = 0; i < MAX_POPEN_ENTRIES; i++) {
        if (s_popen_list[i].stream == stream) {
            slot = i;
            break;
        }
    }
    if (slot == -1) {
        errno = ECHILD;
        fclose(stream);
        return -1;
    }

    pid_t pid = s_popen_list[slot].pid;
    s_popen_list[slot].stream = NULL;
    s_popen_list[slot].pid = 0;

    fclose(stream);

    int status = 0;
    pid_t wait_res;
    do {
        wait_res = waitpid(pid, &status, 0);
    } while (wait_res == -1 && errno == EINTR);

    if (wait_res == -1) {
        return -1;
    }
    return status;
}

#undef getc
#undef putc

int getc(FILE *stream) {
    return fgetc(stream);
}

int putc(int c, FILE *stream) {
    return fputc(c, stream);
}

int fgetpos(FILE *stream, fpos_t *pos) {
    if (!stream || !pos) {
        errno = EINVAL;
        return -1;
    }
    long o = ftell(stream);
    if (o < 0) return -1;
    *pos = (fpos_t)o;
    return 0;
}

int fsetpos(FILE *stream, const fpos_t *pos) {
    if (!stream || !pos) {
        errno = EINVAL;
        return -1;
    }
    return fseek(stream, (long)*pos, SEEK_SET);
}

FILE *tmpfile(void) {
    return fopen("/tmp/tmpfile", "w+b");
}

int vscanf(const char *format, va_list ap) {
    return vfscanf(stdin, format, ap);
}

int scanf(const char *format, ...) {
    va_list ap;
    va_start(ap, format);
    int ret = vscanf(format, ap);
    va_end(ap);
    return ret;
}
