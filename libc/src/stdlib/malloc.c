#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <sys/stat.h>

#define ALIGNMENT 16
#define ALIGN_UP(x, a) (((x) + ((a) - 1)) & ~((a) - 1))
#define MIN_SBRK_CHUNK (64 * 1024)
#define NUM_FREE_BINS 32

typedef struct block_header {
    size_t size;
    int is_free;
    struct block_header *next;
    struct block_header *prev;
} block_header_t;

typedef struct free_links {
    block_header_t *next;
    block_header_t *prev;
} free_links_t;

#define HEADER_SIZE ALIGN_UP(sizeof(block_header_t), ALIGNMENT)

static block_header_t *g_head = NULL;
static block_header_t *g_tail = NULL;
static block_header_t *g_free_bins[NUM_FREE_BINS] = {0};
static uint32_t g_free_mask = 0;
static volatile int g_malloc_lock = 0;

static inline void malloc_lock(void) {
    while (__atomic_exchange_n(&g_malloc_lock, 1, __ATOMIC_ACQUIRE) != 0) {
        while (__atomic_load_n(&g_malloc_lock, __ATOMIC_RELAXED) != 0) {
            __builtin_ia32_pause();
        }
    }
}

static inline void malloc_unlock(void) {
    __atomic_store_n(&g_malloc_lock, 0, __ATOMIC_RELEASE);
}

/* Fork must snapshot complete free lists. Only the calling thread survives
 * in the child, so it must own and release the copied lock itself. */
__attribute__((visibility("hidden"))) void __malloc_fork_prepare(void) {
    malloc_lock();
}

__attribute__((visibility("hidden"))) void __malloc_fork_finish(void) {
    malloc_unlock();
}

static inline int size_to_bin(size_t size) {
    if (size <= 256) {
        return (int)((size >> 4) - 1);
    }
    int msb = 63 - __builtin_clzll((unsigned long long)size);
    int bin = 16 + (msb - 8);
    if (bin >= NUM_FREE_BINS)
        bin = NUM_FREE_BINS - 1;
    return bin;
}

static inline free_links_t *blk_links(block_header_t *blk) {
    return (free_links_t *)((uintptr_t)blk + HEADER_SIZE);
}

static void bin_insert(block_header_t *blk) {
    int bin = size_to_bin(blk->size);
    free_links_t *fl = blk_links(blk);
    block_header_t *head = g_free_bins[bin];
    fl->prev = NULL;
    fl->next = head;
    if (head) {
        blk_links(head)->prev = blk;
    }
    g_free_bins[bin] = blk;
    g_free_mask |= (1U << bin);
}

static void bin_remove(block_header_t *blk) {
    int bin = size_to_bin(blk->size);
    free_links_t *fl = blk_links(blk);
    if (fl->prev) {
        blk_links(fl->prev)->next = fl->next;
    } else {
        g_free_bins[bin] = fl->next;
        if (!fl->next) {
            g_free_mask &= ~(1U << bin);
        }
    }
    if (fl->next) {
        blk_links(fl->next)->prev = fl->prev;
    }
    fl->prev = NULL;
    fl->next = NULL;
}

static void append_block_locked(block_header_t *blk) {
    blk->next = NULL;
    blk->prev = g_tail;
    if (g_tail) {
        g_tail->next = blk;
    } else {
        g_head = blk;
    }
    g_tail = blk;
}

static block_header_t *split_block_locked(block_header_t *blk, size_t size) {
    if (blk->size >= size + HEADER_SIZE + ALIGNMENT) {
        block_header_t *split = (block_header_t *)((uintptr_t)blk + HEADER_SIZE + size);
        split->size = blk->size - size - HEADER_SIZE;
        split->is_free = 1;
        split->next = blk->next;
        split->prev = blk;
        if (blk->next) {
            blk->next->prev = split;
        } else {
            g_tail = split;
        }
        blk->next = split;
        blk->size = size;
        bin_insert(split);
    }
    return blk;
}

static block_header_t *find_free_block_locked(size_t size) {
    int bin = size_to_bin(size);
    uint32_t avail = g_free_mask & (~0U << bin);
    if (!avail)
        return NULL;

    /* Check exact/matching bin first (limit scan to keep O(1) worst-case) */
    if (avail & (1U << bin)) {
        block_header_t *curr = g_free_bins[bin];
        int steps = 0;
        while (curr && steps < 16) {
            if (curr->size >= size) {
                bin_remove(curr);
                return curr;
            }
            curr = blk_links(curr)->next;
            steps++;
        }
        avail &= ~(1U << bin);
    }

    if (!avail)
        return NULL;

    /* Any strictly larger bin guarantees all entries >= size */
    int bigger_bin = __builtin_ctz(avail);
    block_header_t *curr = g_free_bins[bigger_bin];
    if (curr) {
        bin_remove(curr);
    }
    return curr;
}

void *malloc(size_t size) {
    if (size == 0)
        size = ALIGNMENT;
    if (size > (size_t)INTPTR_MAX - HEADER_SIZE - (ALIGNMENT - 1)) {
        errno = ENOMEM;
        return NULL;
    }
    size = ALIGN_UP(size, ALIGNMENT);

    malloc_lock();

    block_header_t *found = find_free_block_locked(size);
    if (found) {
        split_block_locked(found, size);
        found->is_free = 0;
        void *res = (void *)((uintptr_t)found + HEADER_SIZE);
        malloc_unlock();
        return res;
    }

    /* Expand heap in >= 64 KiB chunks to avoid repeated sbrk syscalls */
    size_t needed = size + HEADER_SIZE;
    size_t chunk = (needed < MIN_SBRK_CHUNK) ? MIN_SBRK_CHUNK : ALIGN_UP(needed, 4096);
    void *p = sbrk((intptr_t)chunk);
    if (p == (void *)-1) {
        /* Fallback to exact request if large chunk hit memory limit */
        chunk = needed;
        p = sbrk((intptr_t)chunk);
        if (p == (void *)-1) {
            malloc_unlock();
            errno = ENOMEM;
            return NULL;
        }
    }

    block_header_t *new_block = (block_header_t *)p;
    new_block->size = chunk - HEADER_SIZE;
    new_block->is_free = 0;
    append_block_locked(new_block);
    split_block_locked(new_block, size);

    void *res = (void *)((uintptr_t)new_block + HEADER_SIZE);
    malloc_unlock();
    return res;
}

void free(void *ptr) {
    if (!ptr)
        return;

    malloc_lock();
    block_header_t *block = (block_header_t *)((uintptr_t)ptr - HEADER_SIZE);
    if (block->is_free) {
        malloc_unlock();
        return;
    }
    block->is_free = 1;

    /* Coalesce next if physically contiguous and free */
    if (block->next && block->next->is_free &&
        (uintptr_t)block->next == (uintptr_t)block + HEADER_SIZE + block->size) {
        block_header_t *nxt = block->next;
        bin_remove(nxt);
        block->size += HEADER_SIZE + nxt->size;
        block->next = nxt->next;
        if (nxt->next) {
            nxt->next->prev = block;
        } else {
            g_tail = block;
        }
    }

    /* Coalesce prev if physically contiguous and free */
    if (block->prev && block->prev->is_free &&
        (uintptr_t)block == (uintptr_t)block->prev + HEADER_SIZE + block->prev->size) {
        block_header_t *prv = block->prev;
        bin_remove(prv);
        prv->size += HEADER_SIZE + block->size;
        prv->next = block->next;
        if (block->next) {
            block->next->prev = prv;
        } else {
            g_tail = prv;
        }
        block = prv;
    }

    bin_insert(block);
    malloc_unlock();
}

void *realloc(void *ptr, size_t size) {
    if (!ptr)
        return malloc(size);
    if (size == 0)
        size = ALIGNMENT;

    if (size > (size_t)INTPTR_MAX - HEADER_SIZE - (ALIGNMENT - 1)) {
        errno = ENOMEM;
        return NULL;
    }
    size = ALIGN_UP(size, ALIGNMENT);

    malloc_lock();
    block_header_t *block = (block_header_t *)((uintptr_t)ptr - HEADER_SIZE);
    size_t old_size = block->size;
    if (old_size >= size) {
        malloc_unlock();
        return ptr;
    }

    /* Try in-place expansion into next contiguous free block */
    if (block->next && block->next->is_free &&
        (uintptr_t)block->next == (uintptr_t)block + HEADER_SIZE + block->size &&
        (block->size + HEADER_SIZE + block->next->size) >= size) {
        block_header_t *nxt = block->next;
        bin_remove(nxt);
        block->size += HEADER_SIZE + nxt->size;
        block->next = nxt->next;
        if (nxt->next) {
            nxt->next->prev = block;
        } else {
            g_tail = block;
        }
        split_block_locked(block, size);
        malloc_unlock();
        return ptr;
    }
    malloc_unlock();

    void *new_ptr = malloc(size);
    if (new_ptr) {
        memcpy(new_ptr, ptr, old_size);
        free(ptr);
    }
    return new_ptr;
}

void *reallocarray(void *ptr, size_t nmemb, size_t size) {
    if (nmemb > 0 && size > (size_t)-1 / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    return realloc(ptr, nmemb * size);
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment == 0 || (alignment & (alignment - 1)) != 0) {
        errno = EINVAL;
        return NULL;
    }
    if (alignment <= ALIGNMENT) {
        return malloc(size);
    }
    if (size == 0)
        size = alignment;
    size = ALIGN_UP(size, ALIGNMENT);

    malloc_lock();
    void *cur_brk = sbrk(0);
    if (cur_brk == (void *)-1) {
        malloc_unlock();
        return NULL;
    }

    uintptr_t cur = (uintptr_t)cur_brk;
    uintptr_t target_payload = ALIGN_UP(cur + HEADER_SIZE, alignment);
    uintptr_t target_hdr = target_payload - HEADER_SIZE;
    size_t pad = target_hdr - cur;

    /* Ensure any padding block has room for free-list links (size >= ALIGNMENT) */
    if (pad > 0 && pad < HEADER_SIZE + ALIGNMENT) {
        target_payload = ALIGN_UP(cur + HEADER_SIZE * 2 + ALIGNMENT, alignment);
        target_hdr = target_payload - HEADER_SIZE;
        pad = target_hdr - cur;
    }

    if (pad > 0) {
        void *p_pad = sbrk((intptr_t)pad);
        if (p_pad == (void *)-1) {
            malloc_unlock();
            return NULL;
        }
        block_header_t *pad_block = (block_header_t *)p_pad;
        pad_block->size = pad - HEADER_SIZE;
        pad_block->is_free = 1;
        append_block_locked(pad_block);
        bin_insert(pad_block);
    }

    size_t total_size = size + HEADER_SIZE;
    void *p = sbrk((intptr_t)total_size);
    if (p == (void *)-1) {
        malloc_unlock();
        return NULL;
    }

    block_header_t *new_block = (block_header_t *)p;
    new_block->size = size;
    new_block->is_free = 0;
    append_block_locked(new_block);

    malloc_unlock();
    return (void *)((uintptr_t)new_block + HEADER_SIZE);
}

int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr)
        return EINVAL;
    if (alignment == 0 || (alignment & (alignment - 1)) != 0 || (alignment % sizeof(void *)) != 0)
        return EINVAL;
    void *ptr = aligned_alloc(alignment, size);
    if (!ptr)
        return ENOMEM;
    *memptr = ptr;
    return 0;
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb > 0 && size > (size_t)-1 / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *ptr = malloc(total);
    if (ptr) {
        memset(ptr, 0, total ? total : ALIGNMENT);
    }
    return ptr;
}

size_t malloc_usable_size(void *ptr) {
    if (!ptr)
        return 0;
    block_header_t *block = (block_header_t *)((uintptr_t)ptr - HEADER_SIZE);
    return block->size;
}

extern void __cxa_finalize(void *dso);
extern void __libc_fini_array(void);
extern void __pthread_run_destructors(void);

void exit(int status) {
    __pthread_run_destructors();
    __cxa_finalize(NULL);
    __libc_fini_array();
    _exit(status);
}

void _Exit(int status) {
    _exit(status);
}

void abort(void) {
    _exit(134);
}

void __assert_fail(const char *assertion, const char *file, unsigned int line, const char *function) {
    fprintf(stderr, "Assertion failed: %s (%s: %s: %u)\n", assertion, file, function, line);
    abort();
}

div_t div(int numer, int denom) {
    div_t r;
    r.quot = numer / denom;
    r.rem = numer % denom;
    return r;
}

ldiv_t ldiv(long numer, long denom) {
    ldiv_t r;
    r.quot = numer / denom;
    r.rem = numer % denom;
    return r;
}

lldiv_t lldiv(long long numer, long long denom) {
    lldiv_t r;
    r.quot = numer / denom;
    r.rem = numer % denom;
    return r;
}

int atoi(const char *nptr) {
    return (int)atol(nptr);
}

long atol(const char *nptr) {
    return strtol(nptr, NULL, 10);
}

long long atoll(const char *nptr) {
    return strtoll(nptr, NULL, 10);
}

int abs(int j) {
    return (j < 0) ? -j : j;
}

long labs(long j) {
    return (j < 0) ? -j : j;
}

long long llabs(long long j) {
    return (j < 0) ? -j : j;
}

unsigned long long strtoull(const char *nptr, char **endptr, int base) {
    const char *s = nptr;
    while (isspace((unsigned char)*s))
        s++;

    if (base == 0) {
        if (*s == '0') {
            if (s[1] == 'x' || s[1] == 'X') {
                base = 16;
                s += 2;
            } else {
                base = 8;
                s++;
            }
        } else {
            base = 10;
        }
    } else if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }

    unsigned long long acc = 0;
    while (*s) {
        int val;
        if (isdigit((unsigned char)*s))
            val = *s - '0';
        else if (isalpha((unsigned char)*s))
            val = toupper((unsigned char)*s) - 'A' + 10;
        else
            break;

        if (val >= base)
            break;
        acc = acc * base + val;
        s++;
    }

    if (endptr)
        *endptr = (char *)s;
    return acc;
}

unsigned long strtoul(const char *nptr, char **endptr, int base) {
    return (unsigned long)strtoull(nptr, endptr, base);
}

uintmax_t strtoumax(const char *nptr, char **endptr, int base) {
    return (uintmax_t)strtoull(nptr, endptr, base);
}

long long strtoll(const char *nptr, char **endptr, int base) {
    const char *s = nptr;
    while (isspace((unsigned char)*s))
        s++;

    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+') {
        s++;
    }

    unsigned long long acc = strtoull(s, endptr, base);
    return neg ? -(long long)acc : (long long)acc;
}

long strtol(const char *nptr, char **endptr, int base) {
    return (long)strtoll(nptr, endptr, base);
}

intmax_t strtoimax(const char *nptr, char **endptr, int base) {
    return (intmax_t)strtoll(nptr, endptr, base);
}

intmax_t imaxabs(intmax_t j) {
    return j < 0 ? -j : j;
}

double strtod(const char *nptr, char **endptr) {
    const char *s = nptr;
    while (isspace((unsigned char)*s))
        s++;

    int neg = 0;
    if (*s == '-') {
        neg = 1;
        s++;
    } else if (*s == '+') {
        s++;
    }

    double val = 0.0;
    while (isdigit((unsigned char)*s)) {
        val = val * 10.0 + (*s - '0');
        s++;
    }

    if (*s == '.') {
        s++;
        double factor = 0.1;
        while (isdigit((unsigned char)*s)) {
            val += (*s - '0') * factor;
            factor *= 0.1;
            s++;
        }
    }

    if (*s == 'e' || *s == 'E') {
        s++;
        int exp_neg = 0;
        if (*s == '-') {
            exp_neg = 1;
            s++;
        } else if (*s == '+') {
            s++;
        }
        int exp_val = 0;
        while (isdigit((unsigned char)*s)) {
            exp_val = exp_val * 10 + (*s - '0');
            s++;
        }
        double p = 1.0;
        while (exp_val-- > 0) p *= 10.0;
        if (exp_neg) val /= p; else val *= p;
    }

    if (endptr)
        *endptr = (char *)s;
    return neg ? -val : val;
}

double atof(const char *nptr) {
    return strtod(nptr, NULL);
}

float strtof(const char *nptr, char **endptr) {
    return (float)strtod(nptr, endptr);
}

long double strtold(const char *nptr, char **endptr) {
    return (long double)strtod(nptr, endptr);
}

static const char *g_progname = "szpontos";

const char *getprogname(void) {
    return g_progname ? g_progname : "szpontos";
}

void setprogname(const char *name) {
    g_progname = name;
}

char *mktemp(char *template) {
    if (!template)
        return NULL;
    char *x = strstr(template, "XXXXXX");
    if (x) {
        static unsigned int counter = 1000;
        snprintf(x, 7, "%06u", counter++);
    }
    return template;
}

int mkstemps(char *template, int suffixlen) {
    static const char alphabet[] =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_-";
    size_t len = template ? strlen(template) : 0;
    if (suffixlen < 0 || len < (size_t)suffixlen + 6) {
        errno = EINVAL;
        return -1;
    }
    char *slot = template + len - suffixlen - 6;
    if (memcmp(slot, "XXXXXX", 6) != 0) {
        errno = EINVAL;
        return -1;
    }

    uint64_t seed;
    if (getentropy(&seed, sizeof(seed)) < 0)
        return -1;

    /* Walk distinct 36-bit names from a random per-call starting point. */
    for (unsigned attempt = 0; attempt < 256; ++attempt) {
        uint64_t value = seed + attempt;
        for (int i = 0; i < 6; ++i) {
            slot[i] = alphabet[value & 63];
            value >>= 6;
        }
        int fd = open(template, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0 || errno != EEXIST)
            return fd;
    }
    errno = EEXIST;
    return -1;
}

int mkstemp(char *template) {
    return mkstemps(template, 0);
}

char *mkdtemp(char *template) {
    if (!template) {
        errno = EINVAL;
        return NULL;
    }
    char *name = mktemp(template);
    if (!name)
        return NULL;
    if (mkdir(name, 0700) < 0)
        return NULL;
    return name;
}

char *realpath(const char *path, char *resolved_path) {
    if (!path || !*path) {
        errno = path ? ENOENT : EINVAL;
        return NULL;
    }

    char pending[PATH_MAX], result[PATH_MAX] = "/";
    size_t len = strnlen(path, PATH_MAX);
    if (len == PATH_MAX)
        goto too_long;
    size_t prefix = 0;
    if (*path != '/') {
        /* SzpontOS may retain symlinks in the working directory spelling. */
        if (!getcwd(pending, sizeof(pending))) {
            if (errno == ERANGE)
                goto too_long;
            return NULL;
        }
        prefix = strlen(pending);
        if (prefix > 1)
            pending[prefix++] = '/';
        if (prefix + len >= PATH_MAX)
            goto too_long;
    }
    memcpy(pending + prefix, path, len + 1);

    size_t used = 1;
    unsigned links = 0;
    char *next = pending;
    while (*next) {
        while (*next == '/')
            ++next;
        if (!*next)
            break;
        char *part = next;
        size_t n = strcspn(part, "/");
        next += n;
        if (n == 1 && part[0] == '.')
            continue;
        if (n == 2 && part[0] == '.' && part[1] == '.') {
            while (used > 1 && result[--used] != '/')
                continue;
            result[used] = '\0';
            continue;
        }

        size_t parent = used;
        if (n > NAME_MAX || used + (used > 1) + n >= PATH_MAX)
            goto too_long;
        if (used > 1)
            result[used++] = '/';
        memcpy(result + used, part, n);
        used += n;
        result[used] = '\0';

        struct stat st;
        if (lstat(result, &st) < 0)
            return NULL;
        if (S_ISLNK(st.st_mode)) {
            if (++links > 40) {
                errno = ELOOP;
                return NULL;
            }
            char target[PATH_MAX];
            ssize_t count = readlinkat(AT_FDCWD, result, target, sizeof(target));
            if (count < 0)
                return NULL;
            if (!count) {
                errno = ENOENT;
                return NULL;
            }
            /* Keep the separating slash, including a trailing directory check. */
            size_t tail = strlen(next);
            if ((size_t)count + tail >= PATH_MAX)
                goto too_long;
            memmove(pending + count, next, tail + 1);
            memcpy(pending, target, count);
            next = pending;
            used = target[0] == '/' ? 1 : parent;
            result[used] = '\0';
        } else if (*next && !S_ISDIR(st.st_mode)) {
            errno = ENOTDIR;
            return NULL;
        }
    }

    if (!resolved_path) {
        resolved_path = malloc(used + 1);
        if (!resolved_path) {
            errno = ENOMEM;
            return NULL;
        }
    }
    return memcpy(resolved_path, result, used + 1);

too_long:
    errno = ENAMETOOLONG;
    return NULL;
}

void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)) {
    if (!base || nmemb <= 1 || size == 0 || !compar)
        return;

    /* Simple insertion sort / bubble sort for small/medium arrays */
    char *arr = (char *)base;
    char *temp = (char *)malloc(size);
    if (!temp)
        return;

    for (size_t i = 0; i < nmemb - 1; i++) {
        for (size_t j = 0; j < nmemb - i - 1; j++) {
            char *p1 = arr + j * size;
            char *p2 = arr + (j + 1) * size;
            if (compar(p1, p2) > 0) {
                memcpy(temp, p1, size);
                memcpy(p1, p2, size);
                memcpy(p2, temp, size);
            }
        }
    }
    free(temp);
}

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)) {
    if (!key || !base || !compar)
        return NULL;
    size_t l = 0, r = nmemb;
    const char *arr = (const char *)base;

    while (l < r) {
        size_t mid = l + (r - l) / 2;
        const void *elem = arr + mid * size;
        int res = compar(key, elem);
        if (res == 0)
            return (void *)elem;
        if (res < 0)
            r = mid;
        else
            l = mid + 1;
    }
    return NULL;
}

static unsigned long g_rand_next = 1;

int rand(void) {
    g_rand_next = g_rand_next * 1103515245 + 12345;
    return (int)((g_rand_next / 65536) % 2147483648ULL);
}

void srand(unsigned int seed) {
    g_rand_next = seed;
}

