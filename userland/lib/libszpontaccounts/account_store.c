#include "../../account_store.h"
#include <crypt.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define STAGE "/etc/.accounts.tmp"

/* One immutable redo image. No rename consumes the only copy of a record.
 * The intent includes home creation because /home can be a different device. */
typedef struct {
    uint32_t version;
    unsigned char digest[32];
    char creating[33], invalidate[33];
    char records[3][4096];
} transaction_t;

static bool checksum(const transaction_t *tx, unsigned char digest[32]) {
    return !blake2b256(digest, tx->creating, sizeof(tx->creating) + sizeof(tx->invalidate) + sizeof(tx->records));
}

static bool flush_dir(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (fd < 0) return false;
    int rc = fsync(fd);
    return !close(fd) && !rc;
}

static bool discard(const char *path) {
    return !unlink(path) || errno == ENOENT;
}

static bool publish(const char *path, const void *data, size_t length, mode_t mode) {
    if (!discard(STAGE)) return false;
    int fd = open(STAGE, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = !fchown(fd, 0, 0) && write(fd, data, length) == (ssize_t)length && !fsync(fd);
    if (close(fd) || !ok || rename(STAGE, path)) return false;
    return (mode == 0600 || !chmod(path, mode)) && flush_dir("/etc");
}

static bool create_home(const char *name, unsigned uid, unsigned gid) {
    char home[64], path[96];
    struct stat st;
    snprintf(home, sizeof(home), "/home/%s", name);
    if (mkdir(home, 0700) && errno != EEXIST) return false;
    if (lstat(home, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700) return false;
    /* Ownership of the parent is the completion marker. Never walk children
     * after handing the directory to its owner. */
    if (st.st_uid == uid && st.st_gid == gid) return flush_dir("/home");
    if (st.st_uid || st.st_gid) return false;
    for (unsigned i = 1; account_dirs[i]; ++i) {
        snprintf(path, sizeof(path), "%s%s", home, account_dirs[i]);
        if (mkdir(path, 0700) && errno != EEXIST) return false;
        if (lstat(path, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700 ||
            (st.st_uid && (st.st_uid != uid || st.st_gid != gid)) || chown(path, uid, gid)) return false;
    }
    return flush_dir(home) && !chown(home, uid, gid) && flush_dir("/home");
}

static bool validate_intent(const transaction_t *tx, install_accounts_t *db, const char *home) {
    unsigned char digest[32];
    if (tx->version != 1 || !checksum(tx, digest) || memcmp(tx->digest, digest, sizeof(digest)) ||
        tx->creating[32] || tx->invalidate[32]) return false;
    if (tx->invalidate[0] && !account_identity_valid(tx->invalidate, tx->invalidate)) return false;
    memcpy(db->records, tx->records, sizeof(db->records));
    return account_plan_validate(db, home, tx->creating[0] ? tx->creating : NULL);
}

static bool replay(const transaction_t *tx) {
    install_accounts_t db;
    if (!validate_intent(tx, &db, "/home")) return false;
    const char *name = tx->creating[0] ? tx->creating : NULL;
    if (name) {
        for (unsigned i = 0; i < db.count; ++i)
            if (!strcmp(name, db.users[i].name) && !create_home(name, db.users[i].uid, db.users[i].gid)) return false;
    }
    if (!install_accounts_validate(&db, "/home")) return false;
    if (tx->invalidate[0]) {
        char path[80];
        snprintf(path, sizeof(path), "/var/run/.sudo_%s", tx->invalidate);
        if (!discard(path)) return false;
    }
    static const char *const paths[] = {"/etc/passwd", "/etc/shadow", "/etc/group"};
    for (unsigned i = 0; i < 3; ++i)
        if (!publish(paths[i], db.records[i], strlen(db.records[i]), i == 1 ? 0600 : 0644)) return false;
    return account_records_match("", &db) && !unlink(ACCOUNT_JOURNAL) && flush_dir("/etc");
}

/* PID 1 checks the candidate namespace without writing to it. Only the
 * exclusive writer on the active root may replay or remove staging files. */
static bool inspect_journal(const char *root, bool recover) {
    transaction_t tx;
    struct stat st;
    char path[256];
    if (snprintf(path, sizeof(path), "%s" ACCOUNT_JOURNAL, root) >= (int)sizeof(path)) return false;
    if (lstat(path, &st)) {
        if (errno != ENOENT) return false;
        if (!recover) return install_accounts_verify(root, NULL);
        return lstat(STAGE, &st) ? errno == ENOENT : discard(STAGE);
    }
    if (!S_ISREG(st.st_mode) || (st.st_mode & 07777) != 0600 || st.st_uid || st.st_gid ||
        st.st_nlink != 1 || st.st_size != sizeof(tx)) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    ssize_t n = read(fd, &tx, sizeof(tx));
    if (close(fd) || n != sizeof(tx)) return false;
    if (recover) return replay(&tx);
    install_accounts_t db;
    snprintf(path, sizeof(path), "%s/home", root);
    return validate_intent(&tx, &db, path);
}

bool account_boot_ready(const char *root) {
    return inspect_journal(root, false);
}

int account_begin(install_accounts_t *db) {
    struct stat st;
    if (geteuid() || setgid(0) || lstat("/etc", &st) || st.st_uid || st.st_gid ||
        (st.st_mode & (S_IFMT | 07777)) != (S_IFDIR | 0755)) return -1;
    umask(0077);
    int fd = account_lock(LOCK_EX);
    if (fd < 0) return -1;
    if (inspect_journal("", true) && install_accounts_read("", db)) return fd;
    close(fd);
    return -1;
}

bool account_recover(void) {
    mode_t saved = umask(0077);
    install_accounts_t db;
    int fd = account_begin(&db);
    umask(saved);
    return fd >= 0 && !close(fd);
}

bool account_commit(install_accounts_t *db, const char *creating, const char *invalidate) {
    if (!account_plan_validate(db, "/home", creating)) return false;
    transaction_t tx = {.version = 1};
    if (creating) {
        char path[64];
        struct stat st;
        snprintf(path, sizeof(path), "/home/%s", creating);
        if (!lstat(path, &st) || errno != ENOENT) return false;
        strcpy(tx.creating, creating);
    }
    if (invalidate) {
        if (!account_identity_valid(invalidate, invalidate)) return false;
        strcpy(tx.invalidate, invalidate);
    }
    memcpy(tx.records, db->records, sizeof(tx.records));
    return checksum(&tx, tx.digest) && publish(ACCOUNT_JOURNAL, &tx, sizeof(tx), 0600) && replay(&tx);
}
