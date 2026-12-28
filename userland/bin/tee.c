/* (C) Copyright by Szpont Industries. All rights reserved. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stddef.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/random.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

typedef enum { AUTO, RAW, UTF8, UTF16LE, UTF16BE, WINDOWS1250, ISO88592 } Encoding;

static bool parse_encoding(const char *name, Encoding *encoding) {
    static const struct { const char *name; Encoding encoding; } names[] = {
        {"auto", AUTO}, {"utf-8", UTF8}, {"utf8", UTF8},
        {"utf-16le", UTF16LE}, {"utf16le", UTF16LE},
        {"utf-16be", UTF16BE}, {"utf16be", UTF16BE},
        {"windows-1250", WINDOWS1250}, {"cp1250", WINDOWS1250},
        {"iso-8859-2", ISO88592}, {"iso8859-2", ISO88592}, {"latin2", ISO88592}
    };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); ++i) {
        if (!strcasecmp(name, names[i].name)) {
            *encoding = names[i].encoding;
            return true;
        }
    }
    return false;
}

/* Same printable repertoire as SzpontDesktop::LegacyText::CodePage.
 * Zero marks undefined bytes and controls rejected by SzpontEdit. */
static unsigned legacy_scalar(Encoding encoding, unsigned byte) {
    static const unsigned windows[] = U"€\0‚\0„…†‡\0‰Š‹ŚŤŽŹ\0‘’“”•–—\0™š›śťžź"
                                      U"\u00a0ˇ˘Ł¤Ą¦§¨©Ş«¬\u00ad®Ż°±˛ł´µ¶·¸ąş»Ľ˝ľż";
    static const unsigned iso[] = U"\u00a0Ą˘Ł¤ĽŚ§¨ŠŞŤŹ\u00adŽŻ°ą˛ł´ľśˇ¸šşťź˝žż";
    static const unsigned common[] = U"ŔÁÂĂÄĹĆÇČÉĘËĚÍÎĎĐŃŇÓÔŐÖ×ŘŮÚŰÜÝŢß"
                                     U"ŕáâăäĺćçčéęëěíîďđńňóôőö÷řůúűüýţ˙";
    if (byte < 128) return (byte >= 32 && byte < 127) || byte == '\t' || byte == '\n' ||
                           byte == '\r' || byte == '\f' ? byte : 0;
    if (byte >= 192) return common[byte - 192];
    if (encoding == WINDOWS1250) return windows[byte - 128];
    return byte < 160 ? 0 : iso[byte - 160];
}

static size_t encode_utf8(char *out, unsigned c) {
    if (c < 128) {
        out[0] = c;
        return 1;
    }
    size_t n = c < 0x800 ? 2 : c < 0x10000 ? 3 : 4;
    for (size_t i = n - 1; i; --i) {
        out[i] = 0x80 | (c & 63);
        c >>= 6;
    }
    out[0] = (n == 2 ? 0xc0 : n == 3 ? 0xe0 : 0xf0) | c;
    return n;
}

typedef struct {
    Encoding encoding;
    size_t offset, start;
    unsigned scalar, minimum, remaining;
} Encoder;

static void put_unit(char *dst, Encoding enc, unsigned unit) {
    unsigned low = enc == UTF16LE ? 0 : 1;
    dst[low] = unit & 255;
    dst[1 - low] = unit >> 8;
}

static size_t put_scalar(char *dst, Encoding enc, unsigned c) {
    if (enc == UTF8) return encode_utf8(dst, c);
    if (enc == UTF16LE || enc == UTF16BE) {
        if (c < 0x10000) {
            put_unit(dst, enc, c);
            return 2;
        }
        c -= 0x10000;
        put_unit(dst, enc, 0xd800 + (c >> 10));
        put_unit(dst + 2, enc, 0xdc00 + (c & 1023));
        return 4;
    }

    /* Invert cat's table, including its restrictions on ASCII controls.
     * Zero is the table's undefined marker, never a match for U+0000. */
    if (!c) return 0;
    unsigned byte = c < 128 ? c : 128;
    while (byte < 256 && legacy_scalar(enc, byte) != c) ++byte;
    if (byte == 256) return 0;
    dst[0] = byte;
    return 1;
}

/* Reserve twice the input size plus four bytes for a scalar spanning reads.
 * The first call may be at EOF: even empty UTF-16 files carry a signature. */
static bool encode_chunk(Encoder *e, const char *src, size_t len, char *dst, size_t *used) {
    *used = 0;
    if (!e->offset && (e->encoding == UTF16LE || e->encoding == UTF16BE))
        *used = put_scalar(dst, e->encoding, 0xfeff);
    if (!len && e->remaining) goto invalid;
    for (size_t i = 0; i < len; ++i, ++e->offset) {
        unsigned b = (unsigned char)src[i];
        if (!e->remaining) {
            e->start = e->offset;
            if (b >= 128) {
                if (b < 0xc2 || b > 0xf4) goto invalid;
                e->remaining = b < 0xe0 ? 1 : b < 0xf0 ? 2 : 3;
                e->minimum = b < 0xe0 ? 0x80 : b < 0xf0 ? 0x800 : 0x10000;
                e->scalar = b & (0x3f >> e->remaining);
                continue;
            }
            e->scalar = b;
        } else {
            if ((b & 0xc0) != 0x80) goto invalid;
            e->scalar = (e->scalar << 6) | (b & 63);
            if (--e->remaining) continue;
            if (e->scalar < e->minimum || e->scalar > 0x10ffff ||
                (e->scalar >= 0xd800 && e->scalar <= 0xdfff)) goto invalid;
        }
        if (!e->start && e->scalar == 0xfeff && e->encoding != UTF8) continue;
        size_t n = put_scalar(dst + *used, e->encoding, e->scalar);
        if (!n) {
            fprintf(stderr, "tee: stdin: unrepresentable U+%04X at byte offset %zu; not published\n",
                    e->scalar, e->start);
            return false;
        }
        *used += n;
    }
    return true;

invalid:
    fprintf(stderr, "tee: stdin: invalid UTF-8 at byte offset %zu; not published\n", e->start);
    return false;
}

#define RETRY(call) ({ int rc_; do { rc_ = (call); } while (rc_ < 0 && errno == EINTR); rc_; })

typedef struct {
    const char *path, *leaf;
    int fd, dir;
    bool failed, ready;
    struct stat file, parent;
    char *temp, *record, *pending, *copy;
    bool abandoning, grouped, preserve;
    unsigned long nonce;
    file_version_t directory, target, draft, journal;
} Output;

static volatile sig_atomic_t interrupted;
static int status;

static void interrupt(int sig) {
    interrupted = sig;
}

static void fail(Output *out, const char *what, int error) {
    fprintf(stderr, "tee: %s: %s: %s\n", out->path, what, strerror(error));
    out->failed = true;
    status = 1;
}

static bool same(const struct stat *a, const struct stat *b) {
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino;
}

static bool same_regular(const struct stat *a, const struct stat *b) {
    return S_ISREG(a->st_mode) && S_ISREG(b->st_mode) && same(a, b);
}

static int check_leaf(const char *leaf) {
    if (!*leaf || strchr(leaf, '/') || !strcmp(leaf, ".") || !strcmp(leaf, "..")) return EINVAL;
    if (strlen(leaf) > NAME_MAX) return ENAMETOOLONG;
    if (!strncmp(leaf, ".tee-ready-", 11) || !strncmp(leaf, ".tee-log-", 9)) return EINVAL;
    return 0;
}

/* Bind both the destination snapshot and exclusive creation to this directory. */
static int open_parent(Output *out) {
    const char *slash = strrchr(out->path, '/');
    out->leaf = slash ? slash + 1 : out->path;
    int error = check_leaf(out->leaf);
    if (error) return error;
    size_t prefix = out->leaf - out->path;
    out->temp = malloc(3 * (prefix + 32));
    if (!out->temp) return ENOMEM;
    out->record = out->temp + prefix + 32;
    out->pending = out->record + prefix + 32;
    memcpy(out->record, out->path, prefix);
    memcpy(out->pending, out->path, prefix);
    memcpy(out->temp, out->path, prefix);
    out->temp[prefix] = 0;
    out->dir = RETRY(open(prefix ? out->temp : ".", O_RDONLY | O_DIRECTORY));
    if (out->dir < 0 || RETRY(fstat(out->dir, &out->parent)) || RETRY(fversion(out->dir, &out->directory))) return errno;
    return 0;
}

static int snapshot(Output *out, mode_t mode) {
    if (RETRY(fstatat(out->dir, out->leaf, &out->file, AT_SYMLINK_NOFOLLOW))) {
        if (errno != ENOENT) return errno;
        out->file.st_mode = mode;
        return 0;
    }
    if (!S_ISREG(out->file.st_mode)) return EINVAL;
    int fd = RETRY(openat(out->dir, out->leaf, O_WRONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) return errno;
    int error = 0;
    if (RETRY(fversion(fd, &out->target)) || RETRY(fstat(fd, &out->file))) error = errno;
    else if (!S_ISREG(out->file.st_mode) || out->file.st_nlink != 1) error = EINVAL;
    if (close(fd) && !error) error = errno;
    return error;
}

static int stage(Output *out, Output *files, int count) {
    char *name = out->temp + (out->leaf - out->path);
    for (int attempt = 0; attempt < 16; ++attempt) {
        if (RETRY(getentropy(&out->nonce, sizeof(out->nonce)))) return errno;
        snprintf(name, 32, ".tee-%016lx", out->nonce);
        int i = 0;
        while (i < count && (!files[i].leaf || strcmp(name, files[i].leaf))) ++i;
        if (i != count) continue;
        out->fd = RETRY(openat(out->dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
        if (out->fd >= 0) return 0;
        if (errno != EEXIST) return errno;
    }
    return EEXIST;
}

static bool identity(file_version_t a, file_version_t b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
}

/* Preserve the original SZTEE01 layout for existing pending writes. */
typedef struct {
    char magic[8];
    file_version_t parent, target, draft, receipt;
    unsigned long nonce;
    char leaf[NAME_MAX + 1];
    unsigned long checksum;
} Receipt;

/* Replace the receipt atomically before moving or dropping the draft. A
 * missing draft is evidence of discard only with a durable discard decision. */
typedef struct {
    Receipt base;
    char name[NAME_MAX + 1]; /* empty for discard */
    unsigned long checksum;
} Decision;

enum { COPYING = 1, PUBLISHING, SYNC_PENDING };
typedef struct {
    Receipt base;
    file_version_t directory, work;
    unsigned long nonce, phase;
    off_t size;
    char path[PATH_MAX];
    unsigned long checksum;
} Relocation;

typedef union { Receipt base; Decision decision; Relocation move; } Record;

static unsigned long fingerprint(const void *data, size_t size) {
    const unsigned char *p = data;
    unsigned long hash = 14695981039346656037UL;
    while (size--) hash = (hash ^ *p++) * 1099511628211UL;
    return hash;
}

static int recovery_path(Output *out) {
    int error = open_parent(out);
    if (error) return error;
    /* The hash only bounds the filename; always verify the full leaf. */
    snprintf(out->record + (out->leaf - out->path), 32, ".tee-ready-%016lx",
             fingerprint(out->leaf, strlen(out->leaf)));
    return 0;
}

static bool exact(file_version_t a, file_version_t b) {
    return identity(a, b) && a.changes == b.changes;
}

/* Other outputs can change the directory counter. Pin its incarnation and
 * pass the fresh full version and epoch to the same-directory kernel guard. */
static int guarded_now(Output *out, const char *from, const char *to, const file_version_t *source) {
    for (int i = 0; i < 8; ++i) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent;
        if (RETRY(fversion(out->dir, &parent))) return errno;
        if (!identity(parent, out->directory)) return EAGAIN;
        if (!szpont_publish_sibling(from, to, source, NULL, &parent, epoch)) return 0;
        int error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
    }
    return EAGAIN;
}

/* Group replay must checkpoint the durable outcome before retiring its
 * receipt, including when recover_move finishes a cross-volume copy. */
static int guarded(Output *out, const char *from, const char *to, const file_version_t *source) {
    if (out->grouped && from == out->record && !to) return 0;
    return guarded_now(out, from, to, source);
}

static void discard(Output *out, const char *path, const file_version_t *version) {
    int error = guarded(out, path, NULL, version);
    if (error && error != ENOENT) fail(out, "cannot safely remove temporary file", error);
}

static int transfer_receipt(int fd, void *data, size_t left, bool writing) {
    char *p = data;
    while (left) {
        ssize_t n = writing ? write(fd, p, left) : read(fd, p, left);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return n ? errno : EIO;
        p += n;
        left -= n;
    }
    return 0;
}

static int write_record(Output *out, const char *choice, const Relocation *move, file_version_t *version) {
    Record d;
    memset(&d, 0, sizeof(d));
    if (move) d.move = *move;
    else if (choice) strcpy(d.decision.name, choice);
    Receipt *base = move ? &d.move.base : choice ? &d.decision.base : &d.base;
    *base = (Receipt){.parent = out->directory, .target = out->target,
                      .draft = out->draft, .nonce = out->nonce};
    memcpy(base->magic, move ? "SZTEE03" : choice ? "SZTEE02" : "SZTEE01", 8);
    if (out->grouped) base->magic[4] = 'G';
    strcpy(base->leaf, out->leaf);
    unsigned long id = out->nonce;
    if ((out->grouped || choice || move) && RETRY(getentropy(&id, sizeof(id)))) return errno;
    char *name = out->pending + (out->leaf - out->path);
    snprintf(name, 32, ".tee-log-%016lx", id);
    int fd = RETRY(openat(out->dir, name, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600));
    if (fd < 0) return errno;
    int error = 0;
    if (RETRY(fchmod(fd, 0600)) || RETRY(fversion(fd, &base->receipt))) error = errno;
    base->checksum = fingerprint(base, offsetof(Receipt, checksum));
    if (move) d.move.checksum = fingerprint(&d, offsetof(Relocation, checksum));
    else if (choice) d.decision.checksum = fingerprint(&d, offsetof(Decision, checksum));
    size_t size = move ? sizeof(Relocation) : choice ? sizeof(Decision) : sizeof(Receipt);
    if (!error) error = transfer_receipt(fd, &d, size, true);
    if (!error && RETRY(fsync(fd))) error = errno;
    if (RETRY(fversion(fd, version))) error = errno;
    if (close(fd) && !error) error = errno;
    return error;
}

static void unregistered(Output *out) {
    if (!out->preserve && !out->grouped) discard(out, out->temp, &out->draft);
    else if (!out->grouped) fprintf(stderr, "tee: %s: draft retained at %s\n", out->path, out->temp);
}

static void register_stage(Output *out) {
    /* Persist the staging name before making any receipt discoverable. */
    int error = RETRY(fsync(out->dir)) ? errno : 0;
    if (!error) error = write_record(out, NULL, NULL, &out->journal);
    if (error) {
        fail(out, "cannot prepare recovery record", error);
        if (out->journal.filesystem) discard(out, out->pending, &out->journal);
        unregistered(out);
        return;
    }
    error = guarded(out, out->pending, out->record, &out->journal);
    if (error) {
        /* Only drop the draft if the receipt provably stayed private. */
        file_version_t now;
        if (!RETRY(szpont_lversion(out->pending, &now)) && exact(now, out->journal)) {
            discard(out, out->pending, &out->journal);
            unregistered(out);
        }
        fail(out, "recovery registration failed; inspect before retrying", error);
    } else if (RETRY(fsync(out->dir))) fail(out, "recovery record durability unconfirmed", errno);
    else out->ready = true;
}

static int copy_path(Output *out, const char *name, char **path) {
    int error = check_leaf(name);
    if (error) return error;
    if (!strcmp(name, out->leaf) || !strncmp(name, ".tee-", 5)) return EINVAL;
    size_t prefix = out->leaf - out->path;
    *path = malloc(prefix + strlen(name) + 1);
    if (!*path) return ENOMEM;
    memcpy(*path, out->path, prefix);
    strcpy(*path + prefix, name);
    return 0;
}

static int load_receipt(Output *out, int fd, Relocation *move) {
    struct stat st;
    file_version_t before;
    if (RETRY(fversion(fd, &before)) || RETRY(fstat(fd, &st))) return errno;
    bool decided = st.st_size == sizeof(Decision);
    bool moving = st.st_size == sizeof(Relocation);
    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || (!moving && !decided && st.st_size != sizeof(Receipt)) ||
        st.st_uid != geteuid() || (st.st_mode & 07777) != 0600) return EINVAL;
    Record d;
    int error = transfer_receipt(fd, &d, st.st_size, false);
    if (error) return error;
    Receipt r = d.base;
    if (RETRY(fversion(fd, &out->journal))) return errno;
    if ((r.magic[4] == 'G') != out->grouped) return EBUSY;
    if (out->grouped) r.magic[4] = 'E';
    if (!exact(before, out->journal) || !identity(before, r.receipt) ||
        memcmp(r.magic, moving ? "SZTEE03" : decided ? "SZTEE02" : "SZTEE01", 8) ||
        r.checksum != fingerprint(&d.base, offsetof(Receipt, checksum)) ||
        !identity(r.parent, out->directory) || memcmp(r.leaf, out->leaf, strlen(out->leaf) + 1) ||
        r.draft.filesystem != r.parent.filesystem || identity(r.draft, r.target) ||
        (r.target.filesystem && r.target.filesystem != r.parent.filesystem)) return EINVAL;
    snprintf(out->temp + (out->leaf - out->path), 32, ".tee-%016lx", r.nonce);
    if (!strcmp(out->temp, out->path)) return EINVAL;
    out->target = r.target;
    out->draft = r.draft;
    out->nonce = r.nonce;
    if (moving) {
        *move = d.move;
        if (move->checksum != fingerprint(move, offsetof(Relocation, checksum)) ||
            move->phase < COPYING || move->phase > SYNC_PENDING || move->size < 0 ||
            move->path[0] != '/' || move->path[PATH_MAX - 1] || !move->directory.filesystem ||
            move->work.filesystem != move->directory.filesystem || identity(move->work, r.draft) ||
            identity(move->directory, r.parent)) return EINVAL;
        const char *leaf = strrchr(move->path, '/') + 1;
        if (check_leaf(leaf) || !strncmp(leaf, ".tee-", 5)) return EINVAL;
    } else if (decided) {
        if (d.decision.checksum != fingerprint(&d, offsetof(Decision, checksum)) || d.decision.name[NAME_MAX]) return EINVAL;
        if (*d.decision.name) return copy_path(out, d.decision.name, &out->copy);
        out->abandoning = true;
    }
    return 0;
}

static int lookup_version(const char *path, file_version_t *version) {
    if (!RETRY(szpont_lversion(path, version))) return 0;
    if (errno != ENOENT) return errno;
    *version = (file_version_t){0};
    return 0;
}

/* The original target may have changed. Only an intact, still private draft
 * authorizes a decision. Repeat the checks after writing the new receipt;
 * the epoch fences concurrent publication and the old receipt is a CAS guard. */
static int decide(Output *out, const char *choice, char *copy) {
    file_version_t next = {0};
    int error = EAGAIN;
    for (int attempt = 0; attempt < 8 && !interrupted; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent, draft, record, dest = {0};
        if (RETRY(fversion(out->dir, &parent))) { error = errno; break; }
        error = lookup_version(out->record, &record);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error && copy) error = lookup_version(copy, &dest);
        if (error) break;
        error = EAGAIN;
        if (epoch != szpont_tree_epoch()) continue;
        if (!identity(parent, out->directory) || !exact(record, out->journal) ||
            !exact(draft, out->draft)) break;
        if (dest.filesystem) { error = EEXIST; break; }
        if (!next.filesystem) {
            error = write_record(out, choice, NULL, &next);
            if (error) break;
            error = EAGAIN;
            continue;
        }
        if (interrupted) break;
        if (!szpont_publish_sibling(out->pending, out->record, &next, &out->journal, &parent, epoch)) {
            out->journal = next;
            free(out->copy);
            out->copy = copy;
            out->abandoning = !copy;
            return 0;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) break;
    }
    if (next.filesystem) discard(out, out->pending, &next);
    free(copy);
    return interrupted ? EINTR : error;
}

static void release(Output *out);
#include "tee_relocation.h"

static int select_action(Output *out, const char *choice, Relocation *move) {
    if (move->phase) {
        char path[PATH_MAX];
        if (!strchr(choice, '/')) return EBUSY;
        int error = absolute_choice(choice, path);
        return error ? error : strcmp(path, move->path) ? EBUSY : 0;
    }
    if (!*choice) return out->abandoning ? 0 : decide(out, choice, NULL);
    const char *slash = strrchr(choice, '/');
    if (slash) {
        size_t prefix = slash + 1 - choice;
        if (prefix != (size_t)(out->leaf - out->path) || memcmp(choice, out->path, prefix)) {
            Output dest = {.path = move->path, .dir = -1, .fd = -1};
            int error = absolute_choice(choice, move->path);
            if (!error) error = open_parent(&dest);
            bool sibling = !error && identity(dest.directory, out->directory);
            if (!error && !sibling) error = start_move(out, &dest, move);
            release(&dest);
            if (error || !sibling) return error;
        }
        choice += prefix;
    }
    if (out->copy && !strcmp(choice, out->copy + (out->leaf - out->path))) return 0;
    char *copy;
    int error = copy_path(out, choice, &copy);
    return error ? error : decide(out, choice, copy);
}

static void reconcile(Output *out, bool resume, bool report) {
    /* prepare() already synced this exact draft before registration. Moving
     * its name preserves that version, so only the directory needs flushing. */
    const char *dest = out->abandoning ? NULL : out->copy ? out->copy : out->path;
    const file_version_t *expected = dest && !out->copy && out->target.filesystem ? &out->target : NULL;
    for (int attempt = 0; attempt < 8 && !interrupted; ++attempt) {
        unsigned long epoch = szpont_tree_epoch();
        file_version_t parent, record, draft, target = {0};
        int error = RETRY(fversion(out->dir, &parent)) ? errno : 0;
        if (!error) error = lookup_version(out->record, &record);
        if (!error) error = lookup_version(out->temp, &draft);
        if (!error && dest) error = lookup_version(dest, &target);
        if (error) {
            fail(out, "cannot verify publication", error);
            return;
        }
        if (epoch != szpont_tree_epoch()) continue;
        if (!identity(parent, out->directory) || !exact(record, out->journal)) {
            fail(out, "conflict: recovery record changed", EAGAIN);
            return;
        }
        bool done = !draft.filesystem;
        if ((done && dest && !exact(target, out->draft)) || (!done && !exact(draft, out->draft))) {
            fail(out, "conflict: staging file changed or missing", EAGAIN);
            return;
        }
        if (!done && dest && (expected ? !exact(target, *expected) : target.filesystem != 0)) {
            fail(out, out->grouped ? "conflict: target changed" :
                 "conflict: target changed; use --atomic --save-as or --discard", EAGAIN);
            return;
        }
        if (!resume) {
            const char *state = done ? "sync pending" : "ready to resume";
            if (out->copy) printf("%s: save as %s; %s\n", out->path, dest, state);
            else if (out->abandoning) printf("%s: discard; %s\n", out->path, state);
            else printf("%s: %s\n", out->path, done ? "published; sync pending" : "ready to resume");
            return;
        }
        if (!done) {
            if (interrupted) break;
            if (szpont_publish_sibling(out->temp, dest, &out->draft, expected, &parent, epoch)) {
                error = errno;
                if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
                fail(out, "operation unconfirmed; use --atomic --inspect", error);
                return;
            }
        }
        /* A receipt may disappear only after the rename or unlink is durable. */
        if (RETRY(fsync(out->dir))) {
            fail(out, "durability not confirmed; use --atomic --resume", errno);
            return;
        }
        error = guarded(out, out->record, NULL, &out->journal);
        if (!error && RETRY(fsync(out->dir))) error = errno;
        if (error) fail(out, "cleanup unconfirmed; use --atomic --resume", error);
        else if (report && out->abandoning) printf("%s: discarded\n", out->path);
        else if (report && out->copy) printf("%s: saved as %s\n", out->path, dest);
        else if (report) printf("%s: %s\n", out->path, done ? "already published" : "published");
        return;
    }
    fail(out, "publication pending", interrupted ? EINTR : EAGAIN);
}

static void recover(Output *out, bool resume, const char *choice) {
    const char *name = out->record + (out->leaf - out->path);
    int fd = RETRY(openat(out->dir, name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW));
    if (fd < 0) {
        /* Retrying after the last unlink must also retry its directory sync. */
        if (errno == ENOENT) {
            if (resume && RETRY(fsync(out->dir))) fail(out, "cannot sync recovery cleanup", errno);
            else if (choice) fail(out, "no pending publication", ENOENT);
            else printf("%s: no pending publication\n", out->path);
        }
        else fail(out, "cannot open recovery record", errno);
        return;
    }
    Relocation move = {0};
    int error = load_receipt(out, fd, &move);
    if (close(fd) && !error) error = errno;
    if (error) fail(out, error == EBUSY ? "group recovery required; use --atomic --list-groups" : "invalid recovery record", error);
    /* The writer may have stopped just before syncing the receipt rename. */
    else if (resume && RETRY(fsync(out->dir))) fail(out, "cannot sync recovery record", errno);
    else if (choice && (error = select_action(out, choice, &move)))
        fail(out, "cannot resolve pending draft; use --atomic --inspect", error);
    else if (choice && RETRY(fsync(out->dir))) fail(out, "decision pending; use --atomic --resume", errno);
    else if (move.phase) {
        Output dest = {.path = move.path, .dir = -1, .fd = -1};
        error = open_parent(&dest);
        if (!error) error = recover_move(out, &dest, &move, resume);
        if (error) {
            fprintf(stderr, "tee: %s: save as %s; %s\n", out->path, move.path, move_state(move.phase));
            fail(out, "relocation pending; use --atomic --resume", error);
        }
        release(&dest);
    } else reconcile(out, resume, true);
}

static void prepare(Output *out, bool complete) {
    if (out->fd >= 0) {
        if (out->dir >= 0) {
            if (complete && !out->preserve && !out->failed && RETRY(fchmod(out->fd, out->file.st_mode & 0777)))
                fail(out, "not published", errno);
            /* Take the cleanup guard from our descriptor, never from the name. */
            file_version_t now;
            if (RETRY(fversion(out->fd, &now))) fail(out, "cannot verify staging file", errno);
            else if (out->preserve && !exact(now, out->draft)) fail(out, "prepared draft changed", EAGAIN);
            else out->draft = now;
            if (complete && !out->preserve && !out->failed && RETRY(fsync(out->fd))) fail(out, "not published", errno);
        }
        if (close(out->fd)) fail(out, out->dir >= 0 ? "not published" : "close", errno);
        if (out->draft.filesystem) {
            if (complete && !out->failed) register_stage(out);
            else unregistered(out);
        }
    }
}

static void release(Output *out) {
    if (out->dir >= 0 && close(out->dir)) fail(out, "close directory", errno);
    free(out->temp);
    free(out->copy);
}

static void send_bytes(Output *out, const char *buf, size_t size) {
    while (size && !out->failed && !interrupted) {
        ssize_t n = write(out->fd, buf, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) {
            fail(out, out->dir >= 0 ? "write; not published" : "write", n ? errno : EIO);
            return;
        }
        buf += n;
        size -= n;
    }
}

#include "tee_group_journal.h"

static int usage(void) {
    fprintf(stderr, "Usage: tee [-ai] [--] [FILE ...]\n       tee --atomic [-i] [--encoding=NAME | --inspect | --resume] [--] FILE ...\n"
                    "       tee --atomic --save-as [--] FILE NEW_PATH (no overwrite; bare name beside FILE)\n"
                    "       tee --atomic --discard [--] FILE\n"
                    "       tee --atomic --list-groups | --inspect-group ID | --resume-group ID\n"
                    "       tee --atomic --save-as-group ID NUMBER NEW_PATH | --discard-group ID\n"
                    "  Multiple files publish separately, not atomically across filesystems.\n"
                    "  Groups live in .szpont-tee under XDG_STATE_HOME or the account home.\n"
                    "  Discard removes only pending drafts; published files stay in place.\n"
                    "  --encoding=NAME  Convert UTF-8 for files only; stdout stays unchanged.\n"
                    "    UTF-8 preserves the input BOM, UTF-16LE and UTF-16BE always write a BOM,\n"
                    "    Windows-1250 and ISO-8859-2 omit it. Only the first U+FEFF is a BOM.\n");
    return 2;
}

int main(int argc, char **argv) {
    bool append = false, ignore = false, atomic = false, options = true;
    bool inspect = false, resume = false, save_as = false, abandon = false;
    GroupAction group_action = GROUP_NONE;
    Encoder encoder = {.encoding = RAW};
    int count = 0;
    for (int i = 1; i < argc; ++i) {
        char *arg = argv[i];
        if (!options || arg[0] != '-' || !arg[1]) argv[count++] = arg;
        else if (!strcmp(arg, "--")) options = false;
        else if (!strcmp(arg, "--atomic")) atomic = true;
        else if (!strncmp(arg, "--encoding=", 11) || !strcmp(arg, "--encoding")) {
            const char *name = arg[10] ? arg + 11 : argv[++i];
            if (encoder.encoding != RAW || !name || !parse_encoding(name, &encoder.encoding) ||
                encoder.encoding == AUTO) return usage();
        }
        else if (!strcmp(arg, "--inspect")) inspect = true;
        else if (!strcmp(arg, "--resume")) resume = true;
        else if (!strcmp(arg, "--save-as")) save_as = true;
        else if (!strcmp(arg, "--discard")) abandon = true;
        else if (group_action == GROUP_NONE && !strcmp(arg, "--list-groups")) group_action = GROUP_LIST;
        else if (group_action == GROUP_NONE && !strcmp(arg, "--inspect-group")) group_action = GROUP_INSPECT;
        else if (group_action == GROUP_NONE && !strcmp(arg, "--resume-group")) group_action = GROUP_RESUME;
        else if (group_action == GROUP_NONE && !strcmp(arg, "--discard-group")) group_action = GROUP_DISCARD;
        else if (group_action == GROUP_NONE && !strcmp(arg, "--save-as-group")) group_action = GROUP_COPY;
        else for (char *p = arg + 1; *p; ++p) {
            if (*p == 'a') append = true;
            else if (*p == 'i') ignore = true;
            else return usage();
        }
    }
    int actions = inspect + resume + save_as + abandon + (group_action != GROUP_NONE);
    if (encoder.encoding != RAW && (!atomic || actions)) return usage();
    if (actions > 1 || (actions && !atomic) || (save_as && (count != 2 || !*argv[1])) ||
        (abandon && count != 1)) return usage();
    if (group_action && (count != (group_action == GROUP_LIST ? 0 : group_action == GROUP_COPY ? 3 : 1) ||
                         (group_action == GROUP_COPY && !*argv[2]))) return usage();
    if (atomic && (append || (!count && group_action != GROUP_LIST))) return usage();
    struct sigaction action = {.sa_handler = interrupt};
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR || signal(SIGXFSZ, SIG_IGN) == SIG_ERR ||
        (ignore && signal(SIGINT, SIG_IGN) == SIG_ERR) ||
        (atomic && ((!ignore && sigaction(SIGINT, &action, NULL)) || sigaction(SIGTERM, &action, NULL) ||
                    sigaction(SIGHUP, &action, NULL)))) {
        perror("tee: signal");
        return 1;
    }

    if (group_action) return group_command(group_action, argv);
    if (actions) {
        const char *choice = save_as ? argv[1] : abandon ? "" : NULL;
        if (save_as) count = 1;
        for (int i = 0; i < count && !interrupted; ++i) {
            Output out = {.path = argv[i], .fd = -1, .dir = -1};
            int error = recovery_path(&out);
            if (error) fail(&out, "cannot open parent", error);
            else recover(&out, !inspect, choice);
            release(&out);
        }
        return interrupted ? 128 + interrupted : status;
    }

    Output stream = {.path = "stdout", .fd = STDOUT_FILENO, .dir = -1};
    struct stat input;
    if (RETRY(fstat(STDIN_FILENO, &input))) {
        perror("tee: stdin");
        return 1;
    }
    if (RETRY(fstat(stream.fd, &stream.file))) {
        fail(&stream, "stat", errno);
        stream.fd = -1;
    } else if (same_regular(&input, &stream.file)) {
        fprintf(stderr, "tee: stdin and stdout refer to the same file\n");
        return 1;
    }
    Output *files = calloc(count ? count : 1, sizeof(*files));
    if (!files) {
        perror("tee");
        return 1;
    }
    mode_t mask = umask(0);
    umask(mask);
    bool collision = false;
    /* Delay truncation until all open descriptions have been checked, even
     * for hard links and names reached through different directory aliases. */
    for (int i = 0; i < count; ++i) {
        Output *out = &files[i];
        out->path = argv[i];
        out->fd = out->dir = -1;
        int error = 0;
        if (atomic) {
            error = recovery_path(out);
            if (!error) {
                struct stat st;
                if (!RETRY(fstatat(out->dir, out->record + (out->leaf - out->path), &st, AT_SYMLINK_NOFOLLOW))) {
                    fail(out, "recovery record exists; use --atomic --inspect", EEXIST);
                    continue;
                }
                error = errno == ENOENT ? snapshot(out, 0666 & ~mask) : errno;
            }
        }
        else {
            out->fd = RETRY(open(out->path, O_WRONLY | O_CREAT | (append ? O_APPEND : 0), 0666));
            if (out->fd < 0 || RETRY(fstat(out->fd, &out->file))) error = errno;
        }
        if (error) {
            fail(out, atomic ? "not published" : "open", error);
            continue;
        }
        bool alias = same_regular(&input, &out->file) || same_regular(&stream.file, &out->file);
        for (int j = 0; j < i && !alias; ++j) {
            Output *prev = &files[j];
            if (prev->failed) continue;
            alias = same_regular(&out->file, &prev->file) || !strcmp(out->path, prev->path) ||
                    (atomic && same(&out->parent, &prev->parent) && !strcmp(out->leaf, prev->leaf));
        }
        if (alias) {
            fail(out, "conflicting input or output", EINVAL);
            collision = true;
        }
    }
    for (int i = 0; i < count && !collision && !interrupted; ++i) {
        Output *out = &files[i];
        if (out->failed) continue;
        if (atomic) {
            int error = stage(out, files, count);
            if (error) fail(out, "not published", error);
        } else if (!append && S_ISREG(out->file.st_mode) && RETRY(ftruncate(out->fd, 0))) {
            fail(out, "truncate", errno);
        }
    }

    Group group = {0};
    bool grouped = atomic && count > 1 && !collision && !interrupted;
    if (grouped) {
        int error = group_begin(&group, files, count, encoder.encoding);
        if (error) {
            fail(&group.log, "cannot reserve group journal", error);
            collision = true;
        }
    }
    bool complete = false, valid = true;
    char buf[16384];
    char encoded[2 * sizeof(buf) + 4];
    while (!collision && !interrupted) {
        ssize_t n = read(STDIN_FILENO, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) {
            perror(atomic ? "tee: stdin; not published" : "tee: stdin");
            status = 1;
            break;
        }
        send_bytes(&stream, buf, n);
        const char *data = buf;
        size_t size = n;
        if (valid && encoder.encoding != RAW) {
            valid = encode_chunk(&encoder, buf, n, encoded, &size);
            if (!valid) status = 1;
            data = encoded;
        }
        /* After a conversion failure only stdout may continue. No draft
         * becomes recoverable until the final UTF-8 sequence is complete. */
        bool active = !stream.failed;
        for (int i = 0; valid && i < count; ++i) {
            send_bytes(&files[i], data, size);
            if (!files[i].failed) active = true;
        }
        if (!n) {
            complete = valid && !interrupted;
            break;
        }
        if (!active) break;
    }
    prepare(&stream, complete);
    if (grouped && complete) group_seal(&group, files);
    /* Make every successful output recoverable before publishing the first. */
    for (int i = 0; i < count; ++i) prepare(&files[i], complete);
    for (int i = 0; i < count; ++i) {
        if (files[i].ready && !grouped) {
            if (interrupted) fail(&files[i], "publication pending; use --atomic --resume", EINTR);
            else reconcile(&files[i], true, false);
        }
        release(&files[i]);
    }
    if (grouped) group_finish(&group, complete);
    free(files);
    return interrupted ? 128 + interrupted : status;
}
