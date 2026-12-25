#include "install_accounts.h"
#include <crypt.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static bool identity_valid(const char *name, const char *full) {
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
    return a && identity_valid(a->name, a->full_name) && memchr(a->hash, 0, sizeof(a->hash)) &&
           crypt_validhash(a->hash);
}

const char *install_account_prepare(install_account_t *a, const char *name, const char *full,
                                    const char *password, const char *repeat) {
    *a = (install_account_t){0};
    if (!identity_valid(name, full)) return "Invalid full name or invalid/reserved username.";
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
static const char *const dirs[] = {"", "/Documents", "/Desktop", "/Downloads", "/.config", "/Pictures", "/Music", "/Videos"};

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

/* Extract only the variable fields. Exact regeneration below checks every
 * delimiter, service record, UID, membership and the absence of extra rows. */
static bool recover(install_account_t *a, unsigned index, char *text) {
    for (int i = 0; i < 3; i++) {
        text = strchr(text, '\n');
        if (!text) return false;
        ++text;
    }
    char *end = strchr(text, ':');
    if (!end || end - text > 32) return false;
    *end = 0;
    if (!index) strcpy(a->name, text);
    text = end + 1;
    if (!index) {
        const char prefix[] = "x:1000:1000:";
        if (strncmp(text, prefix, sizeof(prefix)-1)) return false;
        text += sizeof(prefix)-1;
    }
    end = strchr(text, ':');
    if (!end || end - text >= (index ? (int)sizeof(a->hash) : (int)sizeof(a->full_name))) return false;
    *end = 0;
    strcpy(index ? a->hash : a->full_name, text);
    return index ? install_account_valid(a) : identity_valid(a->name, a->full_name);
}

static bool account_pass(const char *root, const install_account_t *expected, bool create) {
    install_account_t disk = {0};
    const install_account_t *a = expected ? expected : &disk;
    if ((create || expected) && !install_account_valid(expected)) return false;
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
            if (!expected && i < 2) {
                strcpy(text, actual);
                if (!recover(&disk, i, text)) return false;
            }
        }
        const char *second = i == 0 ? a->full_name : i == 1 ? a->hash : a->name;
        int n = snprintf(text, sizeof(text), files[i].format, a->name, second, a->name, a->name);
        if (n <= 0 || (size_t)n >= sizeof(text)) return false;
        if (create) {
            int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
            if (fd < 0) return false;
            ssize_t written = write(fd, text, n);
            if (close(fd) || written != n || chown(path, 0, 0) || chmod(path, files[i].mode)) return false;
        } else if (strcmp(actual, text)) return false;
    }
    for (unsigned i = 0; i < sizeof(dirs)/sizeof(*dirs); ++i) {
        snprintf(path, sizeof(path), "%s/home/%s%s", root, a->name, dirs[i]);
        if (create && (mkdir(path, 0700) || chown(path, 1000, 1000) || chmod(path, 0700))) return false;
        if (!metadata(path, S_IFDIR | 0700, 1000)) return false;
    }
    return true;
}

bool install_accounts_write(const char *root, const install_account_t *a) {
    return account_pass(root, a, true);
}

bool install_accounts_verify(const char *root, const install_account_t *expected) {
    return account_pass(root, expected, false);
}
