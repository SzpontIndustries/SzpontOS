/* Exercise the same replace-and-sync sequence as SzpontEdit and Settings. */
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "homecheck line %d: %s (errno=%d)\n", __LINE__, #expr, errno); return 1; } } while (0)
#define HOME "/home/szpont"
#define PERSIST HOME "/persist.txt"
#define CONFIG HOME "/.config/szpontos"
#define DOC HOME "/Documents/desktop-check.txt"
#define LOSS_DOC HOME "/Documents/power-loss.txt"
#define LOSS_TEMP LOSS_DOC ".new"
#define PROFILE CONFIG "/appearance.conf"

static const char document[] = "Zażółć gęślą jaźń\nSzpontOS\n";
static const char draft[] = "Zażółć gęślą jaźń\nWersja 1\n";
static const char updated[] = "persistent-home-updated\n";
static const char appearance[] = "theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n";
static const char appearance_updated[] = "theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n";

static int commit_file(int fd, const char *temp, const char *dir, const char *file,
                       const char *data, mode_t mode) {
    CHECK(fd >= 0 && fchmod(fd, mode) == 0);
    CHECK(write(fd, data, strlen(data)) == (ssize_t)strlen(data));
    CHECK(fsync(fd) == 0 && close(fd) == 0);
    CHECK(rename(temp, file) == 0);
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0 && fsync(fd) == 0 && close(fd) == 0);
    return 0;
}

static int save(const char *dir, const char *file, const char *data, mode_t mode) {
    char temp[128];
    snprintf(temp, sizeof(temp), "%s/.szpont-XXXXXX", dir);
    return commit_file(mkstemp(temp), temp, dir, file, data, mode);
}

static int verify(int fd, const char *data, mode_t mode, int links, int close_fd) {
    char buf[128];
    struct stat st;
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
    CHECK(st.st_uid == 1000 && st.st_gid == 1000 && (st.st_mode & 07777) == mode);
    CHECK(st.st_size == (off_t)strlen(data) && st.st_nlink == (unsigned)links);
    CHECK(lseek(fd, 0, SEEK_SET) == 0);
    CHECK(read(fd, buf, sizeof(buf)) == st.st_size && !memcmp(buf, data, st.st_size));
    if (close_fd) CHECK(close(fd) == 0);
    return 0;
}

static int verify_appearance(const char *data) {
    struct stat st;
    CHECK(!lstat(PROFILE, &st) && S_ISREG(st.st_mode));
    return verify(open(PROFILE, O_RDONLY), data, 0600, 1, 1);
}

int main(int argc, char **argv) {
    CHECK(argc == 2);
    CHECK(!setgid(1000) && !setuid(1000));
    CHECK(getuid() == 1000 && geteuid() == 1000 && getgid() == 1000 && getegid() == 1000);
    struct statfs fs;
    CHECK(!statfs(HOME, &fs) && fs.f_type == 0xef53 && !(fs.f_flags & ST_RDONLY));
    CHECK(!chdir(HOME));
    if (!strcmp(argv[1], "loss-draft") || !strcmp(argv[1], "loss-save")) {
        struct stat st;
        int initial = !strcmp(argv[1], "loss-draft");
        if (initial) {
            CHECK(!mkdir("Documents", 0755) || errno == EEXIST);
            CHECK(lstat(LOSS_DOC, &st) == -1 && errno == ENOENT);
        } else {
            CHECK(!verify(open(LOSS_DOC, O_RDONLY), draft, 0640, 1, 1));
        }
        const char *data = initial ? draft : document;
        int fd = open(LOSS_TEMP, O_CREAT | O_EXCL | O_WRONLY, 0600);
        CHECK(!commit_file(fd, LOSS_TEMP, HOME "/Documents", LOSS_DOC, data, 0640));
        CHECK(lstat(LOSS_TEMP, &st) == -1 && errno == ENOENT);
        CHECK(!verify(open(LOSS_DOC, O_RDONLY), data, 0640, 1, 1));
        puts("HOMECHECK_PASS uid=1000 gid=1000");
        return 0;
    }
    if (!strcmp(argv[1], "verify-updated")) {
        struct stat st;
        CHECK(!lstat(PERSIST, &st) && S_ISREG(st.st_mode));
        CHECK(!verify(open(PERSIST, O_RDONLY), updated, 0600, 1, 1));
        CHECK(!verify_appearance(appearance_updated));
        puts("HOMECHECK_PASS uid=1000 gid=1000");
        return 0;
    }
    if (!strcmp(argv[1], "create") || !strcmp(argv[1], "update")) {
        const char *data = "persistent-home\n";
        if (!strcmp(argv[1], "update")) {
            int old_profile = open(PROFILE, O_RDONLY);
            CHECK(!verify(old_profile, appearance, 0600, 1, 0));
            CHECK(!save(CONFIG, PROFILE, appearance_updated, 0600));
            CHECK(!verify(old_profile, appearance, 0600, 0, 1));
            CHECK(!verify_appearance(appearance_updated));
            CHECK(!verify(open(PERSIST, O_RDONLY), data, 0600, 1, 1));
            data = updated;
        } else {
            struct stat st;
            CHECK(lstat(PERSIST, &st) == -1 && errno == ENOENT);
            CHECK(!mkdir(CONFIG, 0700) || errno == EEXIST);
            CHECK(lstat(PROFILE, &st) == -1 && errno == ENOENT);
            CHECK(!save(CONFIG, PROFILE, appearance, 0600));
        }
        CHECK(!verify_appearance(!strcmp(argv[1], "update") ? appearance_updated : appearance));
        CHECK(!save(HOME, PERSIST, data, 0600));
        CHECK(!verify(open(PERSIST, O_RDONLY), data, 0600, 1, 1));
        puts("HOMECHECK_PASS uid=1000 gid=1000");
        return 0;
    }
    CHECK(!strcmp(argv[1], "save") || !strcmp(argv[1], "verify"));
    if (!strcmp(argv[1], "save")) {
        CHECK(!mkdir(CONFIG, 0700) || errno == EEXIST);
        CHECK(!save(HOME "/Documents", DOC, "draft", 0640));
        int original = open(DOC, O_RDONLY);
        CHECK(original >= 0 && !save(HOME "/Documents", DOC, document, 0640));
        CHECK(!verify(original, "draft", 0640, 0, 1));
        int lock = open(CONFIG "/.appearance.lock", O_CREAT | O_RDWR, 0600);
        CHECK(lock >= 0 && !flock(lock, LOCK_EX));
        CHECK(!save(CONFIG, PROFILE, "theme=dark\n", 0600));
        CHECK(!save(CONFIG, PROFILE, appearance, 0600));
        CHECK(!close(lock));
    }
    CHECK(!verify(open(DOC, O_RDONLY), document, 0640, 1, 1));
    CHECK(!verify_appearance(appearance));
    puts("HOMECHECK_PASS");
    return 0;
}
