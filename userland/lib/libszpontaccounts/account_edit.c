#include <SzpontAccounts/account_edit.h>
#include <SzpontAccounts/account_store.h>
#include <SzpontAccounts/terminal_auth.h>
#include <dirent.h>
#include <grp.h>
#include <stdarg.h>
#include <string.h>

int account_failure(const char *tool, const char *reason) {
    if (!geteuid()) {
        install_accounts_t db;
        account_state_t state = account_inspect("", &db, NULL);
        if (state != ACCOUNT_READY) {
            fprintf(stderr, "%s: %s\n", tool, account_diagnostic(state));
            if (state == ACCOUNT_REDO || state == ACCOUNT_HOME_PENDING)
                fputs("Run passwd --recover as root and verify the result before retrying.\n", stderr);
            return 3;
        }
    }
    fprintf(stderr, "%s: %s\n", tool, reason);
    return 1;
}

static bool append(char *text, const char *format, ...) {
    size_t used = strlen(text), left = sizeof(((install_accounts_t *)0)->records[0]) - used;
    va_list args;
    va_start(args, format);
    int n = vsnprintf(text + used, left, format, args);
    va_end(args);
    return n >= 0 && (size_t)n < left;
}

/* Inputs are already validated, including a terminating newline on every row. */
static char *find_row(char *text, const char *name) {
    size_t n = strlen(name);
    for (char *p = text; *p; p = strchr(p, '\n') + 1)
        if (!strncmp(p, name, n) && p[n] == ':') return p;
    return NULL;
}

static void remove_row(char *row) {
    char *rest = strchr(row, '\n') + 1;
    memmove(row, rest, strlen(rest) + 1);
}

/* A retained home reserves its owner's numeric identity, even after a
 * keep-home reinstall. Ext2 stores owners in 16-bit inode fields. */
static bool allocate_id(install_accounts_t *db, const char *requested, bool group, unsigned *id) {
    unsigned char taken[8192] = {0};
    if (group) {
        char text[4096];
        strcpy(text, db->records[2]);
        char *next = text;
        while (next && *next) {
            char *row = strsep(&next, "\n");
            strsep(&row, ":");
            strsep(&row, ":");
            unsigned gid;
            if (account_number(strsep(&row, ":"), &gid) && gid < 65536) taken[gid / 8] |= 1u << (gid % 8);
        }
    } else {
        for (unsigned i = 0; i < db->count; ++i) {
            unsigned uid = db->users[i].uid;
            if (uid < 65536) taken[uid / 8] |= 1u << (uid % 8);
        }
    }
    DIR *dir = opendir("/home");
    if (!dir) return false;
    for (;;) {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry) break;
        char path[160];
        struct stat st;
        snprintf(path, sizeof(path), "/home/%s", entry->d_name);
        if (lstat(path, &st)) { closedir(dir); return false; }
        unsigned owner = group ? st.st_gid : st.st_uid;
        if (owner < 65536) taken[owner / 8] |= 1u << (owner % 8);
    }
    int error = errno;
    if (closedir(dir) || error) return false;
    if (requested) {
        return account_number(requested, id) && *id >= (group ? 101u : 1000u) && *id < 65535 &&
               !(taken[*id / 8] & (1u << (*id % 8)));
    }
    for (*id = 1000; *id < 65535; ++*id)
        if (!(taken[*id / 8] & (1u << (*id % 8)))) return true;
    return false;
}

bool account_add_group(const char *name, const char *requested) {
    if (getuid() || !account_identity_valid(name, name)) return false;
    install_accounts_t db;
    int fd = account_begin(&db);
    if (fd < 0) return false;
    unsigned gid;
    bool ok = allocate_id(&db, requested, true, &gid) &&
              append(db.records[2], "%s:x:%u:\n", name, gid) && account_commit(&db, NULL, NULL);
    close(fd);
    return ok;
}

static struct group *resolve(const char *key) {
    unsigned id;
    return account_number(key, &id) ? getgrgid(id) : getgrnam(key);
}

static bool edit_groups(install_accounts_t *db, const char *name, unsigned primary,
                        const char *extra, bool adding) {
    unsigned ids[KEEP_GROUPS], count = 0;
    if (extra) {
        char list[2048];
        if (!*extra || strlen(extra) >= sizeof(list)) return false;
        strcpy(list, extra);
        char *rest = list;
        while (rest) {
            struct group *g = resolve(strsep(&rest, ","));
            if (!g || count == KEEP_GROUPS || (g->gr_gid < 100 && g->gr_gid != 10)) return false;
            for (unsigned i = 0; i < count; ++i) if (ids[i] == g->gr_gid) return false;
            ids[count++] = g->gr_gid;
        }
    }
    char text[4096], *next = text, *out = db->records[2];
    strcpy(text, out);
    *out = 0;
    while (next && *next) {
        char *row = strsep(&next, "\n");
        char *group = strsep(&row, ":");
        strsep(&row, ":");
        char *number = strsep(&row, ":");
        unsigned gid = 0;
        account_number(number, &gid);
        bool include = gid == 100 || gid == primary;
        for (unsigned i = 0; i < count; ++i) if (ids[i] == gid) include = true;
        char *start = out + strlen(out);
        if (!append(out, "%s:x:%s:", group, number)) return false;
        bool any = false;
        while (row && *row) {
            char *member = strsep(&row, ",");
            if (!adding && !strcmp(member, name)) continue;
            if (!append(out, "%s%s", any ? "," : "", member)) return false;
            any = true;
        }
        if (!adding && !any && gid == primary && !strcmp(group, name)) {
            bool shared = false;
            for (unsigned i = 0; i < db->count; ++i)
                if (db->users[i].gid == gid && strcmp(db->users[i].name, name)) shared = true;
            if (!shared) { *start = 0; continue; }
        }
        if (adding && include && !append(out, "%s%s", any ? "," : "", name)) return false;
        if (!append(out, "\n")) return false;
    }
    return true;
}

bool account_add_user(const user_options_t *o) {
    const char *full = o->full ? o->full : o->name;
    if (getuid() || !account_identity_valid(o->name, full)) return false;
    char home[64];
    snprintf(home, sizeof(home), "/home/%s", o->name);
    if ((o->home && strcmp(home, o->home)) || (o->shell && strcmp(o->shell, "/bin/sh"))) return false;
    install_accounts_t db;
    int fd = account_begin(&db);
    if (fd < 0) return false;
    unsigned uid, gid;
    bool ok = false;
    if (!allocate_id(&db, o->uid, false, &uid)) goto done;
    if (o->primary) {
        struct group *g = resolve(o->primary);
        if (!g || g->gr_gid >= 65535 || (g->gr_gid < 1000 && g->gr_gid != 100)) goto done;
        gid = g->gr_gid;
    } else {
        if (!allocate_id(&db, NULL, true, &gid) || !append(db.records[2], "%s:x:%u:\n", o->name, gid)) goto done;
    }
    ok = append(db.records[0], "%s:x:%u:%u:%s:%s:/bin/sh\n", o->name, uid, gid, full, home) &&
         append(db.records[1], "%s:!:::::::\n", o->name) &&
         edit_groups(&db, o->name, gid, o->extra, true) && account_commit(&db, o->name, o->name);
done:
    close(fd);
    return ok;
}

bool account_delete_user(const char *name) {
    if (getuid() || !account_identity_valid(name, name)) return false;
    install_accounts_t db;
    int fd = account_begin(&db);
    if (fd < 0) return false;
    bool ok = false;
    for (unsigned i = 0; i < db.count; ++i) {
        if (strcmp(name, db.users[i].name)) continue;
        remove_row(find_row(db.records[0], name));
        remove_row(find_row(db.records[1], name));
        ok = edit_groups(&db, name, db.users[i].gid, NULL, false) && account_commit(&db, NULL, name);
        break;
    }
    close(fd);
    return ok;
}

bool account_password(const char *target) {
    uid_t caller = getuid();
    install_accounts_t db;
    int fd = account_begin(&db);
    if (fd < 0) return false;
    unsigned i = 0;
    while (i < db.count && (target ? strcmp(target, db.users[i].name) != 0 : db.users[i].uid != caller)) ++i;
    close(fd);
    if (i == db.count || (caller && caller != db.users[i].uid)) return false;
    char name[33], old[128], password[128] = {0}, repeat[128] = {0};
    strcpy(name, db.users[i].name);
    char *hash = find_row(db.records[1], name) + strlen(name) + 1;
    size_t length = strcspn(hash, ":");
    memcpy(old, hash, length);
    old[length] = 0;
    install_account_t account;
    bool ok = (!caller || (terminal_line("Current password: ", password, sizeof(password), true) &&
                           !crypt_checkpass(password, old))) &&
              terminal_line("New password (10-126 bytes): ", password, sizeof(password), true) &&
              terminal_line("Retype new password: ", repeat, sizeof(repeat), true) &&
              !install_account_prepare(&account, name, name, password, repeat);
    erase_secret(password, sizeof(password));
    erase_secret(repeat, sizeof(repeat));
    if (!ok) return false;
    /* Never hold the writer lock over a terminal read. Recheck the identity
     * and old verifier under lock, merging unrelated concurrent changes. */
    unsigned uid = db.users[i].uid;
    fd = account_begin(&db);
    if (fd < 0) return false;
    char *row = find_row(db.records[1], name);
    hash = row ? row + strlen(name) + 1 : NULL;
    ok = false;
    for (i = 0; i < db.count; ++i) {
        if (db.users[i].uid != uid || strcmp(name, db.users[i].name)) continue;
        if (!hash || strncmp(hash, old, length) || hash[length] != ':') break;
        remove_row(row);
        ok = append(db.records[1], "%s:%s:::::::\n", name, account.hash) && account_commit(&db, NULL, name);
        break;
    }
    close(fd);
    return ok;
}
