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
#define CONFIG HOME "/.config/szpontos"
#define DOC HOME "/Documents/desktop-check.txt"
#define PROFILE CONFIG "/appearance.conf"

static const char document[] = "Zażółć gęślą jaźń\nSzpontOS\n";
static const char appearance[] = "theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n";

static int save(const char *dir, const char *file, const char *data, mode_t mode) {
    char temp[128];
    snprintf(temp, sizeof(temp), "%s/.szpont-XXXXXX", dir);
    int fd = mkstemp(temp);
    CHECK(fd >= 0 && fchmod(fd, mode) == 0);
    CHECK(write(fd, data, strlen(data)) == (ssize_t)strlen(data));
    CHECK(fsync(fd) == 0 && close(fd) == 0);
    CHECK(rename(temp, file) == 0);
    fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    CHECK(fd >= 0 && fsync(fd) == 0 && close(fd) == 0);
    return 0;
}

static int verify(int fd, const char *data, mode_t mode, int links) {
    char buf[128];
    struct stat st;
    CHECK(fd >= 0 && fstat(fd, &st) == 0 && S_ISREG(st.st_mode));
    CHECK(st.st_uid == 1000 && st.st_gid == 1000 && (st.st_mode & 07777) == mode);
    CHECK(st.st_size == (off_t)strlen(data) && st.st_nlink == (unsigned)links);
    CHECK(read(fd, buf, sizeof(buf)) == st.st_size && !memcmp(buf, data, st.st_size));
    CHECK(close(fd) == 0);
    return 0;
}

int main(int argc, char **argv) {
    CHECK(argc == 2 && (!strcmp(argv[1], "save") || !strcmp(argv[1], "verify")));
    struct statfs fs;
    CHECK(!statfs(HOME, &fs) && fs.f_type == 0xef53 && !(fs.f_flags & ST_RDONLY));
    CHECK(!setgid(1000) && !setuid(1000) && !chdir(HOME));
    if (!strcmp(argv[1], "save")) {
        CHECK(!mkdir(CONFIG, 0700) || errno == EEXIST);
        CHECK(!save(HOME "/Documents", DOC, "draft", 0640));
        int original = open(DOC, O_RDONLY);
        CHECK(original >= 0 && !save(HOME "/Documents", DOC, document, 0640));
        CHECK(!verify(original, "draft", 0640, 0));
        int lock = open(CONFIG "/.appearance.lock", O_CREAT | O_RDWR, 0600);
        CHECK(lock >= 0 && !flock(lock, LOCK_EX));
        CHECK(!save(CONFIG, PROFILE, "theme=dark\n", 0600));
        CHECK(!save(CONFIG, PROFILE, appearance, 0600));
        CHECK(!close(lock));
    }
    CHECK(!verify(open(DOC, O_RDONLY), document, 0640, 1));
    CHECK(!verify(open(PROFILE, O_RDONLY), appearance, 0600, 1));
    puts("HOMECHECK_PASS");
    return 0;
}
