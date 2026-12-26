#include <SzpontAccounts/account_store.h>
#include <crypt.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/statfs.h>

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

static bool publish(const char *root, const char *file, const void *data, size_t length, mode_t mode) {
    char stage[256], path[256], etc[256];
    snprintf(stage, sizeof(stage), "%s" STAGE, root);
    snprintf(path, sizeof(path), "%s%s", root, file);
    snprintf(etc, sizeof(etc), "%s/etc", root);
    if (!discard(stage)) return false;
    int fd = open(stage, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return false;
    bool ok = !fchown(fd, 0, 0) && write(fd, data, length) == (ssize_t)length &&
              !fchmod(fd, mode) && !fsync(fd);
    return !close(fd) && ok && !rename(stage, path) && flush_dir(etc);
}

/* A checkpoint is never an outstanding intent. Bind the complete canonical
 * records (including the immutable lock policy) to both mounted filesystems. */
typedef struct {
    unsigned char digest[32];
    struct {
        uint32_t version;
        unsigned char fsid[2][8];
        char policy[sizeof(ACCOUNT_POLICY)];
        char records[3][4096];
    } data;
} checkpoint_t;

_Static_assert(sizeof(checkpoint_t) <= 4 * 4096, "installer checkpoint budget");

static bool volume_ids(const char *root, unsigned char ids[2][8]) {
    char path[256];
    struct statfs fs;
    for (unsigned i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, i ? "home" : "etc");
        if (statfs(path, &fs)) return false;
        memcpy(ids[i], &fs.f_fsid, sizeof(ids[i]));
    }
    return true;
}

static bool read_backup(const char *root, install_accounts_t *db, unsigned char digest[32]) {
    checkpoint_t image;
    char path[256];
    struct stat st;
    unsigned char ids[2][8];
    if (!root || strlen(root) > 160 || geteuid()) return false;
    snprintf(path, sizeof(path), "%s/etc", root);
    if (lstat(path, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0755 || st.st_uid || st.st_gid) return false;
    snprintf(path, sizeof(path), "%s" ACCOUNT_BACKUP, root);
    if (lstat(path, &st) || !S_ISREG(st.st_mode) || (st.st_mode & 07777) != 0600 ||
        st.st_uid || st.st_gid || st.st_nlink != 1 || st.st_size != sizeof(image)) return false;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return false;
    ssize_t n = read(fd, &image, sizeof(image));
    if (close(fd) || n != sizeof(image) || image.data.version != 1 ||
        blake2b256(digest, &image.data, sizeof(image.data)) || memcmp(digest, image.digest, 32) ||
        memcmp(image.data.policy, ACCOUNT_POLICY, sizeof(ACCOUNT_POLICY)) ||
        !volume_ids(root, ids) || memcmp(ids, image.data.fsid, sizeof(ids))) return false;
    memcpy(db->records, image.data.records, sizeof(db->records));
    snprintf(path, sizeof(path), "%s/home", root);
    return install_accounts_validate(db, path) && !memcmp(db->records, image.data.records, sizeof(db->records));
}

bool account_backup_inspect(const char *root, unsigned char digest[32]) {
    install_accounts_t db;
    return read_backup(root, &db, digest);
}

static bool checkpoint_locked(const char *root, const install_accounts_t *db, bool verify_only) {
    install_accounts_t saved;
    unsigned char digest[32];
    if (read_backup(root, &saved, digest) && !memcmp(saved.records, db->records, sizeof(saved.records))) return true;
    if (verify_only) return false;
    checkpoint_t image = {.data = {.version = 1, .policy = ACCOUNT_POLICY}};
    memcpy(image.data.records, db->records, sizeof(image.data.records));
    return volume_ids(root, image.data.fsid) && !blake2b256(image.digest, &image.data, sizeof(image.data)) &&
           publish(root, ACCOUNT_BACKUP, &image, sizeof(image), 0600) &&
           read_backup(root, &saved, digest) && !memcmp(digest, image.digest, sizeof(digest));
}

/* The installer has an owner-only mount. On the active root callers instead
 * hold the exclusive sudoers lock throughout publication and verification. */
bool account_checkpoint(const char *root, bool verify_only) {
    install_accounts_t db;
    return root && *root && strlen(root) <= 160 && !geteuid() && install_accounts_read(root, &db) &&
           checkpoint_locked(root, &db, verify_only);
}

static bool create_home(const char *parent, const char *name, unsigned uid, unsigned gid) {
    char home[208], path[256];
    struct stat st;
    snprintf(home, sizeof(home), "%s/%s", parent, name);
    if (mkdir(home, 0700) && errno != EEXIST) return false;
    if (lstat(home, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700) return false;
    /* Ownership of the parent is the completion marker. Never walk children
     * after handing the directory to its owner. */
    if (st.st_uid == uid && st.st_gid == gid) return flush_dir(parent);
    if (st.st_uid || st.st_gid) return false;
    for (unsigned i = 1; account_dirs[i]; ++i) {
        snprintf(path, sizeof(path), "%s%s", home, account_dirs[i]);
        if (mkdir(path, 0700) && errno != EEXIST) return false;
        if (lstat(path, &st) || !S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700 ||
            ((st.st_uid || st.st_gid) && (st.st_uid != uid || st.st_gid != gid)) || chown(path, uid, gid)) return false;
    }
    return flush_dir(home) && !chown(home, uid, gid) && flush_dir(home) && flush_dir(parent);
}

static bool validate_intent(const transaction_t *tx, install_accounts_t *db) {
    unsigned char digest[32];
    if (tx->version != 1 || !checksum(tx, digest) || memcmp(tx->digest, digest, sizeof(digest)) ||
        tx->creating[32] || tx->invalidate[32]) return false;
    if (tx->invalidate[0] && !account_identity_valid(tx->invalidate, tx->invalidate)) return false;
    memcpy(db->records, tx->records, sizeof(db->records));
    return account_records_validate(db, tx->creating[0] ? tx->creating : NULL);
}

const char *account_diagnostic(account_state_t state) {
    switch (state) {
    case ACCOUNT_READY: return "account database verified";
    case ACCOUNT_REDO: return "verified account journal pending replay";
    case ACCOUNT_HOME_PENDING: return "verified journal with incomplete home creation; replay required";
    case ACCOUNT_BAD_JOURNAL: return "invalid account journal or inconsistent intent; restore from trusted backup";
    case ACCOUNT_INVALID: return "invalid accounts, sudoers or home ownership";
    default: return "account storage or locking I/O failure";
    }
}

static account_state_t failure(account_state_t invalid) {
    return errno && errno != ENOENT && errno != ENOTDIR && errno != ELOOP ? ACCOUNT_IO : invalid;
}

/* An interrupted mkdir is repairable only while root still owns the private
 * directory. Never descend into a directory handed over to a user. */
static account_state_t home_state(const char *parent, const char *name, unsigned uid, unsigned gid) {
    struct stat st;
    char path[256];
    for (unsigned i = 0; account_dirs[i]; ++i) {
        snprintf(path, sizeof(path), "%s/%s%s", parent, name, account_dirs[i]);
        if (lstat(path, &st)) {
            if (errno != ENOENT) return ACCOUNT_IO;
            if (!i) return ACCOUNT_HOME_PENDING;
            continue;
        }
        if (!S_ISDIR(st.st_mode) || (st.st_mode & 07777) != 0700) return ACCOUNT_INVALID;
        if (st.st_uid == uid && st.st_gid == gid) {
            if (!i) return ACCOUNT_REDO;
        } else if (st.st_uid || st.st_gid) return ACCOUNT_INVALID;
    }
    return ACCOUNT_HOME_PENDING;
}

static account_state_t inspect_locked(const char *root, install_accounts_t *db, transaction_t *tx,
                                      unsigned char journal[32]) {
    char path[256];
    struct stat st;
    memset(db, 0, sizeof(*db));
    if (journal) memset(journal, 0, 32);
    snprintf(path, sizeof(path), "%s" ACCOUNT_JOURNAL, root);
    if (lstat(path, &st)) {
        if (errno != ENOENT) return ACCOUNT_IO;
        errno = 0;
        return install_accounts_read(root, db) ? ACCOUNT_READY : failure(ACCOUNT_INVALID);
    }
    if (!S_ISREG(st.st_mode) || (st.st_mode & 07777) != 0600 || st.st_uid || st.st_gid ||
        st.st_nlink != 1 || st.st_size != sizeof(*tx)) return ACCOUNT_BAD_JOURNAL;
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return ACCOUNT_IO;
    ssize_t n = read(fd, tx, sizeof(*tx));
    if (close(fd) || n != sizeof(*tx)) return ACCOUNT_IO;
    snprintf(path, sizeof(path), "%s/home", root);
    if (!validate_intent(tx, db)) return ACCOUNT_BAD_JOURNAL;
    errno = 0;
    if (!account_homes_valid(db, path, tx->creating)) return failure(ACCOUNT_INVALID);
    if (journal) {
        struct { unsigned char image[32]; uint64_t ino; } identity = {.ino = st.st_ino};
        if (blake2b256(identity.image, tx, sizeof(*tx)) || blake2b256(journal, &identity, sizeof(identity)))
            return ACCOUNT_IO;
    }
    for (unsigned i = 0; i < db->count; ++i)
        if (!strcmp(tx->creating, db->users[i].name))
            return home_state(path, tx->creating, db->users[i].uid, db->users[i].gid);
    return ACCOUNT_REDO;
}

static bool invalidate_ticket(const char *root, const char *name) {
    char path[256];
    struct stat st;
    const char *dirs[] = {"/var", "/var/run"};
    for (unsigned i = 0; i < 2; ++i) {
        snprintf(path, sizeof(path), "%s%s", root, dirs[i]);
        if (lstat(path, &st)) return errno == ENOENT;
        if (!S_ISDIR(st.st_mode) || st.st_uid || (st.st_mode & 0022)) return false;
    }
    snprintf(path, sizeof(path), "%s/var/run/.sudo_%s", root, name);
    return discard(path);
}

static account_state_t replay_locked(const char *root, install_accounts_t *db) {
    transaction_t tx;
    account_state_t state = inspect_locked(root, db, &tx, NULL);
    char path[256], etc[256], home[168];
    if (state == ACCOUNT_READY) {
        snprintf(path, sizeof(path), "%s" STAGE, root);
        struct stat st;
        if (lstat(path, &st)) return errno == ENOENT ? ACCOUNT_READY : ACCOUNT_IO;
        return discard(path) ? ACCOUNT_READY : ACCOUNT_IO;
    }
    if (state != ACCOUNT_REDO && state != ACCOUNT_HOME_PENDING) return state;
    snprintf(home, sizeof(home), "%s/home", root);
    snprintf(etc, sizeof(etc), "%s/etc", root);
    if (!flush_dir(etc)) return ACCOUNT_IO;
    if (state == ACCOUNT_HOME_PENDING) {
        for (unsigned i = 0; i < db->count; ++i)
            if (!strcmp(tx.creating, db->users[i].name) &&
                !create_home(home, tx.creating, db->users[i].uid, db->users[i].gid)) return ACCOUNT_IO;
    } else if (tx.creating[0] && !flush_dir(home)) return ACCOUNT_IO;
    errno = 0;
    if (!install_accounts_validate(db, home)) return failure(ACCOUNT_INVALID);
    if (tx.invalidate[0] && !invalidate_ticket(root, tx.invalidate)) return ACCOUNT_IO;
    static const char *const paths[] = {"/etc/passwd", "/etc/shadow", "/etc/group"};
    for (unsigned i = 0; i < 3; ++i)
        if (!publish(root, paths[i], db->records[i], strlen(db->records[i]), i == 1 ? 0600 : 0644)) return ACCOUNT_IO;
    snprintf(path, sizeof(path), "%s" ACCOUNT_JOURNAL, root);
    if (!account_records_match(root, db) || !checkpoint_locked(root, db, false) ||
        !unlink(path) || !flush_dir(etc)) return ACCOUNT_IO;
    return inspect_locked(root, db, &tx, NULL);
}

/* Inspectors share the sudoers lock but, unlike authenticators, are allowed
 * to see a pending transaction. No staging file is touched in this mode. */
static account_state_t access_store(const char *root, install_accounts_t *db, unsigned char journal[32],
                                    bool write, int *held) {
    char path[256];
    errno = 0;
    if (geteuid() || !account_policy_valid(root)) return failure(ACCOUNT_INVALID);
    snprintf(path, sizeof(path), "%s/etc/sudoers", root);
    int fd = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return ACCOUNT_IO;
    account_state_t state = ACCOUNT_IO;
    if (!flock(fd, (write ? LOCK_EX : LOCK_SH) | (held ? 0 : LOCK_NB))) {
        errno = 0;
        if (!account_policy_valid(root)) state = failure(ACCOUNT_INVALID);
        else if (write) {
            mode_t saved = umask(0077);
            state = replay_locked(root, db);
            umask(saved);
        } else {
            transaction_t tx;
            state = inspect_locked(root, db, &tx, journal);
        }
    }
    if (held && state == ACCOUNT_READY) *held = fd;
    else if (close(fd)) return ACCOUNT_IO;
    return state;
}

account_state_t account_inspect(const char *root, install_accounts_t *db, unsigned char journal[32]) {
    account_state_t state = access_store(root, db, journal, false, NULL);
    if (state != ACCOUNT_READY && state != ACCOUNT_REDO && state != ACCOUNT_HOME_PENDING) {
        memset(db, 0, sizeof(*db));
        if (journal) memset(journal, 0, 32);
    }
    return state;
}

account_state_t account_replay(const char *root) {
    install_accounts_t db;
    return access_store(root, &db, NULL, true, NULL);
}

static account_state_t restore_locked(const char *root, const unsigned char expected[32]) {
    install_accounts_t saved, current;
    unsigned char digest[32];
    if (!read_backup(root, &saved, digest) || memcmp(expected, digest, 32)) return ACCOUNT_INVALID;
    transaction_t tx = {0};
    account_state_t state = inspect_locked(root, &current, &tx, NULL);
    if (state == ACCOUNT_READY || state == ACCOUNT_IO) return state;
    /* A structurally valid intent with conflicting home ownership is not
     * corruption of the journal. Never discard it to hide that conflict. */
    if (state == ACCOUNT_INVALID && tx.version) return ACCOUNT_INVALID;
    errno = 0;
    bool policy = account_policy_valid(root);
    if (!policy && failure(ACCOUNT_INVALID) == ACCOUNT_IO) return ACCOUNT_IO;
    if (state == ACCOUNT_REDO || state == ACCOUNT_HOME_PENDING) {
        /* A newer valid intent takes precedence even if its lock file was lost. */
        if (policy) return state;
    } else {
        for (unsigned i = 0; i < saved.count; ++i)
            if (!invalidate_ticket(root, saved.users[i].name)) return ACCOUNT_IO;
        tx = (transaction_t){.version = 1};
        memcpy(tx.records, saved.records, sizeof(tx.records));
        if (!checksum(&tx, tx.digest) || !publish(root, ACCOUNT_JOURNAL, &tx, sizeof(tx), 0600)) return ACCOUNT_IO;
    }
    /* The durable redo gates readers before any member of the set changes. */
    if (!policy && !publish(root, "/etc/sudoers", ACCOUNT_POLICY, sizeof(ACCOUNT_POLICY) - 1, 0440)) return ACCOUNT_IO;
    if (!account_policy_valid(root)) return ACCOUNT_INVALID;
    return replay_locked(root, &current);
}

/* Only initramfs PID 1 after draining rescue children can replace a damaged
 * lock inode. If it is missing, serialize on the private /etc directory. */
account_state_t account_restore_offline(const char *root, const unsigned char digest[32]) {
    if (getpid() != 1 || geteuid() || !root || strcmp(root, "/newroot")) return ACCOUNT_INVALID;
    struct stat st;
    int fd;
    if (!lstat("/newroot/etc/sudoers", &st)) {
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1) return ACCOUNT_INVALID;
        fd = open("/newroot/etc/sudoers", O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
    } else if (errno == ENOENT) {
        fd = open("/newroot/etc", O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
    } else return ACCOUNT_IO;
    if (fd < 0) return ACCOUNT_IO;
    account_state_t state = ACCOUNT_IO;
    if (!flock(fd, LOCK_EX | LOCK_NB)) {
        mode_t saved = umask(0077);
        state = restore_locked(root, digest);
        umask(saved);
    }
    return close(fd) ? ACCOUNT_IO : state;
}

int account_begin(install_accounts_t *db) {
    int fd = -1;
    if (!geteuid() && !setgid(0)) {
        umask(0077);
        access_store("", db, NULL, true, &fd);
        if (fd >= 0 && !checkpoint_locked("", db, false)) { close(fd); return -1; }
    }
    return fd;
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
    return checksum(&tx, tx.digest) && publish("", ACCOUNT_JOURNAL, &tx, sizeof(tx), 0600) &&
           replay_locked("", db) == ACCOUNT_READY;
}
