#include "../../szpontinstall/install_accounts.h"
#include <crypt.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

bool account_identity_valid(const char *name, const char *full) {
    static const char *const reserved[] = {"root", "daemon", "sshd", "wheel", "users", "szpont", "user", "nobody"};
    if (!name || !full || *name < 'a' || *name > 'z' || strnlen(name, 33) > 32 ||
        strspn(name, "abcdefghijklmnopqrstuvwxyz0123456789_-") != strlen(name)) return false;
    for (unsigned i = 0; i < sizeof(reserved) / sizeof(*reserved); ++i)
        if (!strcmp(name, reserved[i])) return false;
    if (!*full || *full == ' ' || strnlen(full, 65) > 64 || full[strlen(full)-1] == ' ') return false;
    for (const unsigned char *p = (const unsigned char *)full; *p; ++p)
        if (*p < 32 || *p == 127 || *p == ':' || *p == ',') return false;
    return true;
}

bool install_account_valid(const install_account_t *a) {
    return a && account_identity_valid(a->name, a->full_name) && memchr(a->hash, 0, sizeof(a->hash)) &&
           crypt_validhash(a->hash);
}

const char *install_account_prepare(install_account_t *a, const char *name, const char *full,
                                    const char *password, const char *repeat) {
    *a = (install_account_t){0};
    if (!account_identity_valid(name, full)) return "Invalid full name or invalid/reserved username.";
    if (!password || strlen(password) < 10 || strlen(password) > 126 || strpbrk(password, "\r\n"))
        return "Use a password of 10 to 126 bytes.";
    if (!repeat || strcmp(password, repeat)) return "Passwords do not match.";
    if (crypt_newhash(password, a->hash, sizeof(a->hash))) return "Password protection failed.";
    strcpy(a->name, name);
    strcpy(a->full_name, full);
    return NULL;
}

/* Keep system identities stable. The live users are omitted entirely; root
 * remains a sudo target, with no password login. */
static const struct { const char *path; mode_t mode; const char *format; } files[] = {
    {"etc/passwd", 0644, "root:x:0:0:root:/root:/bin/sh\n"
        "daemon:x:1:1:daemon:/usr/sbin:/bin/sh\nsshd:x:22:22:sshd privsep:/var/empty:/bin/sh\n"
        "%s:x:1000:1000:%s:/home/%s:/bin/sh\n"},
    {"etc/shadow", 0600, "root:!:::::::\ndaemon:*:::::::\nsshd:*:::::::\n%s:%s:::::::\n"},
    {"etc/group", 0644, "root:x:0:root\ndaemon:x:1:daemon\nsshd:x:22:\nwheel:x:10:root,%s\n"
        "users:x:100:%s\n%s:x:1000:%s\n"},
    {"etc/sudoers", 0440, "root ALL=(ALL:ALL) ALL\n%%wheel ALL=(ALL:ALL) ALL\n"},
};
const char *const account_dirs[] = {"", "/Documents", "/Desktop", "/Downloads", "/.config", "/Pictures", "/Music", "/Videos", NULL};

bool install_account_path(const char *path) {
    for (unsigned i = 0; i < sizeof(files)/sizeof(*files); ++i)
        if (!strcmp(path, files[i].path)) return true;
    return !strncmp(path, "home/", 5);
}

static bool metadata(const char *path, mode_t mode, unsigned id) {
    struct stat st;
    return !lstat(path, &st) && (st.st_mode & (S_IFMT | 07777)) == mode &&
           st.st_uid == id && st.st_gid == id && (S_ISDIR(mode) || st.st_nlink == 1);
}

static bool read_record(const char *path, char *buf, size_t size) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return false;
    size_t used = 0;
    while (used < size) {
        ssize_t n = read(fd, buf + used, size - used);
        if (n < 0) { close(fd); return false; }
        if (!n) break;
        used += n;
    }
    if (close(fd) || used == size || !used || memchr(buf, 0, used)) return false;
    buf[used] = 0;
    return true;
}

bool account_number(const char *text, unsigned *id) {
    if (!text || !*text || *text == '0') return false;
    unsigned value = 0;
    for (; *text; ++text) {
        unsigned digit = *text - '0';
        if (digit > 9 || value > (2147483647u - digit) / 10) return false;
        value = value * 10 + digit;
    }
    *id = value;
    return true;
}

static unsigned member(const install_accounts_t *a, const char *name) {
    for (unsigned i = 0; i < a->count; ++i)
        if (!strcmp(name, a->users[i].name)) return 1u << i;
    return 0;
}

/* System identities must match the live policy. Parse every variable field,
 * retaining record order (including supplementary group membership). */
bool install_accounts_validate(install_accounts_t *a, const char *home) {
    return account_plan_validate(a, home, NULL);
}

bool account_records_validate(install_accounts_t *a, const char *creating) {
    char buf[4096], path[256], names[KEEP_GROUPS][33];
    unsigned gids[KEEP_GROUPS], groups = 0, shadow = 0, admins = 0;
    unsigned enabled = 0, extra[KEEP_USERS] = {0};
    bool users_group = false;
    a->count = 0;
    memset(a->users, 0, sizeof(a->users));
    for (unsigned file = 0; file < 3; ++file) {
        const char *format = files[file].format;
        size_t prefix = (file == 2 ? strstr(format, "wheel:") : strchr(format, '%')) - format;
        size_t n = strnlen(a->records[file], sizeof(buf));
        if (n == sizeof(buf) || n <= prefix || a->records[file][n-1] != '\n' ||
            memcmp(a->records[file], format, prefix)) return false;
        /* Older redo images can contain the tail of a removed row. Only
         * text which will actually be published belongs in the snapshot. */
        memset(a->records[file] + n, 0, sizeof(buf) - n);
        strcpy(buf, a->records[file] + prefix);
        char *next = buf;
        while (next && *next) {
            char *row = strsep(&next, "\n");
            char *name = strsep(&row, ":"), *password = strsep(&row, ":");
            if (!row || !*name || strlen(name) > 32) return false;
            unsigned bit = member(a, name);
            if (file == 1) {
                if (!bit || (shadow & bit) || strcmp(row, "::::::") || strlen(password) >= 128) return false;
                if (strcmp(password, "!")) {
                    if (!crypt_validhash(password)) return false;
                    enabled |= bit;
                }
                shadow |= bit;
                continue;
            }
            unsigned id;
            if (strcmp(password, "x") || !account_number(strsep(&row, ":"), &id) || id >= 65535 || !row) return false;
            if (!file) {
                unsigned gid;
                if (bit || a->count == KEEP_USERS || id < 1000 || !account_number(strsep(&row, ":"), &gid) ||
                    (gid < 1000 && gid != 100)) return false;
                char *full = strsep(&row, ":");
                snprintf(path, sizeof(path), "/home/%s:/bin/sh", name);
                if (!row || !account_identity_valid(name, full) || strcmp(row, path)) return false;
                for (unsigned i = 0; i < a->count; ++i) if (id == a->users[i].uid) return false;
                strcpy(a->users[a->count].name, name);
                a->users[a->count].uid = id;
                a->users[a->count++].gid = gid;
                continue;
            }
            if (groups == KEEP_GROUPS) return false;
            for (unsigned i = 0; i < groups; ++i)
                if (!strcmp(names[i], name) || gids[i] == id) return false;
            if (id == 10) {
                if (strcmp(name, "wheel") || strncmp(row, "root,", 5)) return false;
                row += 5;
            } else if (id == 100) {
                if (strcmp(name, "users")) return false;
                users_group = true;
            } else if (id < 101 || !account_identity_valid(name, name)) return false;
            strcpy(names[groups], name);
            gids[groups++] = id;
            unsigned mask = 0;
            if (*row) while (row) {
                bit = member(a, strsep(&row, ","));
                if (!bit || (mask & bit)) return false;
                unsigned index = __builtin_ctz(bit);
                if (id != a->users[index].gid && ++extra[index] >= 32) return false;
                mask |= bit;
            }
            if (id == 10) admins = mask;
        }
    }
    for (unsigned i = 0; i < a->count; ++i) {
        unsigned j = 0;
        while (j < groups && gids[j] != a->users[i].gid) ++j;
        if (j == groups) return false;
    }
    return users_group && (!creating || member(a, creating)) && (admins & enabled) && shadow == (1u << a->count) - 1;
}

bool account_homes_valid(const install_accounts_t *a, const char *home, const char *creating) {
    if (!metadata(home, S_IFDIR | 0755, 0)) return false;
    for (unsigned i = 0; i < a->count; ++i) {
        char path[256];
        struct stat st;
        if (creating && !strcmp(creating, a->users[i].name)) continue;
        int n = snprintf(path, sizeof(path), "%s/%s", home, a->users[i].name);
        if (n < 0 || n >= (int)sizeof(path) || lstat(path, &st) || !S_ISDIR(st.st_mode) ||
            (st.st_mode & 07722) != 0700 || st.st_uid != a->users[i].uid || st.st_gid != a->users[i].gid)
            return false;
    }
    return true;
}

bool account_plan_validate(install_accounts_t *a, const char *home, const char *creating) {
    return account_records_validate(a, creating) && account_homes_valid(a, home, creating);
}

bool account_policy_valid(const char *root) {
    char path[256], policy[128], expected[128];
    if (!root || strlen(root) > 160) return false;
    snprintf(path, sizeof(path), "%s/etc", root);
    if (!metadata(path, S_IFDIR | 0755, 0)) return false;
    snprintf(path, sizeof(path), "%s/%s", root, files[3].path);
    snprintf(expected, sizeof(expected), files[3].format, "");
    return metadata(path, S_IFREG | files[3].mode, 0) && read_record(path, policy, sizeof(policy)) &&
           !strcmp(policy, expected);
}

static bool read_records(const char *root, install_accounts_t *a) {
    char path[256];
    memset(a, 0, sizeof(*a));
    if (!account_policy_valid(root)) return false;
    for (unsigned i = 0; i < 3; ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, files[i].path);
        if (!metadata(path, S_IFREG | files[i].mode, 0) ||
            !read_record(path, a->records[i], sizeof(a->records[i]))) return false;
    }
    snprintf(path, sizeof(path), "%s/home", root);
    return install_accounts_validate(a, path);
}

bool install_accounts_read(const char *root, install_accounts_t *a) {
    char path[256];
    struct stat journal;
    snprintf(path, sizeof(path), "%s" ACCOUNT_JOURNAL, root);
    return lstat(path, &journal) && errno == ENOENT && read_records(root, a);
}

/* Only the writer may inspect the new records before retiring its redo. */
bool account_records_match(const char *root, const install_accounts_t *expected) {
    install_accounts_t actual;
    if (!read_records(root, &actual)) return false;
    for (unsigned i = 0; i < 3; ++i)
        if (strcmp(actual.records[i], expected->records[i])) return false;
    return true;
}

bool install_accounts_restore(const char *root, const install_accounts_t *a, bool verify) {
    if (verify) {
        install_accounts_t actual;
        return install_accounts_read(root, &actual) && !memcmp(&actual, a, sizeof(actual));
    }
    char path[256], policy[128];
    snprintf(policy, sizeof(policy), files[3].format, "");
    for (unsigned i = 0; i < 4; ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, files[i].path);
        const char *text = i == 3 ? policy : a->records[i];
        int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) return false;
        ssize_t n = write(fd, text, strlen(text));
        if (close(fd) || n != (ssize_t)strlen(text) || chown(path, 0, 0) || chmod(path, files[i].mode)) return false;
    }
    return true;
}

static bool account_pass(const char *root, const install_account_t *expected, bool create, bool resume) {
    const install_account_t *a = expected;
    if (!install_account_valid(expected)) return false;
    char path[256], text[512], actual[512];
    if (!root || !*root || strlen(root) > 160) return false;
    snprintf(path, sizeof(path), "%s/etc", root);
    if (!metadata(path, S_IFDIR | 0755, 0)) return false;
    snprintf(path, sizeof(path), "%s/home", root);
    if (!metadata(path, S_IFDIR | 0755, 0)) return false;
    for (unsigned i = 0; i < sizeof(files)/sizeof(*files); ++i) {
        snprintf(path, sizeof(path), "%s/%s", root, files[i].path);
        if (!create) {
            if (!metadata(path, S_IFREG | files[i].mode, 0) || !read_record(path, actual, sizeof(actual))) return false;
        }
        const char *second = i == 0 ? a->full_name : i == 1 ? a->hash : a->name;
        int n = snprintf(text, sizeof(text), files[i].format, a->name, second, a->name, a->name);
        if (n <= 0 || (size_t)n >= sizeof(text)) return false;
        if (create) {
            if (resume) {
                struct stat st;
                if (!lstat(path, &st)) {
                    if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid || unlink(path)) return false;
                } else if (errno != ENOENT) return false;
            }
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (fd < 0) return false;
            ssize_t written = write(fd, text, n);
            if (close(fd) || written != n || chown(path, 0, 0) || chmod(path, files[i].mode)) return false;
        } else if (strcmp(actual, text)) return false;
    }
    for (unsigned i = 0; account_dirs[i]; ++i) {
        snprintf(path, sizeof(path), "%s/home/%s%s", root, a->name, account_dirs[i]);
        if (create) {
            if (mkdir(path, 0700) && !(resume && errno == EEXIST &&
                (metadata(path, S_IFDIR | 0700, 0) || metadata(path, S_IFDIR | 0700, 1000)))) return false;
            if (chown(path, 1000, 1000) || chmod(path, 0700)) return false;
        }
        if (!metadata(path, S_IFDIR | 0700, 1000)) return false;
    }
    return true;
}

bool install_accounts_write(const char *root, const install_account_t *a) {
    return account_pass(root, a, true, false);
}

bool install_accounts_resume(const char *root, const install_account_t *a) {
    return account_pass(root, a, true, true);
}

bool install_accounts_verify(const char *root, const install_account_t *expected) {
    if (!expected) {
        install_accounts_t accounts;
        return install_accounts_read(root, &accounts);
    }
    /* The exact factory image must also be accepted by PID 1 and keep-home. */
    install_accounts_t accounts;
    return account_pass(root, expected, false, false) && install_accounts_read(root, &accounts);
}
