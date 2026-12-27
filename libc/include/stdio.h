#ifndef _STDIO_H
#define _STDIO_H

#ifdef __cplusplus
extern "C" {
#endif

#include <sys/types.h>
#include <stdarg.h>

#define EOF (-1)
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define RENAME_NOREPLACE 0x00000001U

#define BUFSIZ 4096
#define P_tmpdir "/tmp"

typedef struct _FILE {
    int fd;
    int flags;
    int error;
    int eof;
    unsigned int unget; /* Pushed-back bytes, next byte in the low bits. */
    int has_unget;      /* Number of bytes (one UTF-8 scalar fits). */
    unsigned char *buf;
    size_t buf_size;
    size_t buf_pos;
    size_t buf_end;
    int buf_mode;
    int own_buf;
    /* Memory stream support (open_memstream) */
    int is_memstream;
    char **mem_bufp;
    size_t *mem_sizep;
    char *mem_buf;
    size_t mem_size;
    size_t mem_capacity;
    size_t mem_pos;
} FILE;

#define _IOFBF 0
#define _IOLBF 1
#define _IONBF 2

void setbuf(FILE *stream, char *buf);
int setvbuf(FILE *stream, char *buf, int mode, size_t size);

extern FILE *stdin;
extern FILE *stdout;
extern FILE *stderr;

#define stdin stdin
#define stdout stdout
#define stderr stderr

FILE *fopen(const char *pathname, const char *mode);
FILE *fdopen(int fd, const char *mode);
FILE *freopen(const char *pathname, const char *mode, FILE *stream);
FILE *open_memstream(char **bufp, size_t *sizep);
FILE *popen(const char *command, const char *type);
int pclose(FILE *stream);
int fclose(FILE *stream);
size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
int fseek(FILE *stream, long offset, int whence);
long ftell(FILE *stream);
int fseeko(FILE *stream, off_t offset, int whence);
off_t ftello(FILE *stream);
void rewind(FILE *stream);
int fflush(FILE *stream);
int feof(FILE *stream);
int ferror(FILE *stream);
void clearerr(FILE *stream);
int fileno(FILE *stream);

typedef off_t fpos_t;

int fgetpos(FILE *stream, fpos_t *pos);
int fsetpos(FILE *stream, const fpos_t *pos);

int fgetc(FILE *stream);
char *fgets(char *s, int size, FILE *stream);
int fputc(int c, FILE *stream);
int fputs(const char *s, FILE *stream);
int ungetc(int c, FILE *stream);

int getc(FILE *stream);
int putc(int c, FILE *stream);
FILE *tmpfile(void);

#ifndef __cplusplus
#define getc(stream) fgetc(stream)
#define putc(c, stream) fputc(c, stream)
#endif

ssize_t getdelim(char **lineptr, size_t *n, int delimiter, FILE *stream);
ssize_t getline(char **lineptr, size_t *n, FILE *stream);
char *fgetln(FILE *stream, size_t *len);

int printf(const char *format, ...) __attribute__((format(printf, 1, 2)));
int vprintf(const char *format, va_list ap);
int fprintf(FILE *stream, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vfprintf(FILE *stream, const char *format, va_list ap);
int sprintf(char *str, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vsprintf(char *str, const char *format, va_list ap);
int snprintf(char *str, size_t size, const char *format, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *str, size_t size, const char *format, va_list ap);
int dprintf(int fd, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vdprintf(int fd, const char *format, va_list ap);
int asprintf(char **strp, const char *format, ...) __attribute__((format(printf, 2, 3)));
int vasprintf(char **strp, const char *format, va_list ap);

int scanf(const char *format, ...) __attribute__((format(scanf, 1, 2)));
int vscanf(const char *format, va_list ap);
int sscanf(const char *str, const char *format, ...);
int vsscanf(const char *str, const char *format, va_list ap);
int fscanf(FILE *stream, const char *format, ...);
int vfscanf(FILE *stream, const char *format, va_list ap);

int puts(const char *s);
int putchar(int c);
int getchar(void);
void perror(const char *s);

int rename(const char *oldpath, const char *newpath);
int renameat2(const char *oldpath, const char *newpath, unsigned flags);
typedef struct file_version {
    unsigned long filesystem, inode, generation, changes;
} file_version_t;
int fversion(int fd, file_version_t *version);
int szpont_lversion(const char *path, file_version_t *version);
/* Exclusive create: null target creates a private directory, otherwise a link. */
int szpont_stage(const char *path, const char *target, file_version_t *version);
unsigned long szpont_tree_epoch(void);
int szpont_publish_tree(const char *from, const char *to, const file_version_t *version,
                        const file_version_t *parent, unsigned long epoch);
/* Use RENAME_NOREPLACE with a null destination version for creation.
 * A null newpath removes only the matching staging file. */
int szpont_publish_file(const char *oldpath, const char *newpath, unsigned flags,
                        const file_version_t *source, const file_version_t *destination);
/* Same-directory publication at a validated tree epoch. NULL destination
 * requires an absent target; NULL newpath removes the matching source. */
int szpont_publish_sibling(const char *oldpath, const char *newpath, const file_version_t *source,
                           const file_version_t *destination, const file_version_t *parent, unsigned long epoch);
/* Same guards, accepting symbolic links and regular files with multiple names. */
int szpont_publish_link(const char *oldpath, const char *newpath, const file_version_t *source,
                        const file_version_t *destination, const file_version_t *parent, unsigned long epoch);
int remove(const char *pathname);

#define setlinebuf(stream) setvbuf((stream), NULL, _IOLBF, 0)
#define setbuffer(stream, buf, size) setvbuf((stream), (buf), (buf) ? _IOFBF : _IONBF, (size))

#ifdef __cplusplus
}
#endif

#endif /* _STDIO_H */
