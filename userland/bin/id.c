#include <stdio.h>
#include <unistd.h>
#include <pwd.h>
#include <grp.h>

int main(int argc, char *argv[]) {
    (void)argc;
    (void)argv;

    uid_t uid = getuid();
    gid_t gid = getgid();
    uid_t euid = geteuid();
    gid_t egid = getegid();

    struct passwd *pw = getpwuid(uid);
    struct group *gr = getgrgid(gid);

    const char *uname = pw ? pw->pw_name : "unknown";
    const char *gname = gr ? gr->gr_name : "unknown";

    printf("uid=%d(%s) gid=%d(%s)", (int)uid, uname, (int)gid, gname);

    if (euid != uid) {
        struct passwd *epw = getpwuid(euid);
        printf(" euid=%d(%s)", (int)euid, epw ? epw->pw_name : "unknown");
    }

    if (egid != gid) {
        struct group *egr = getgrgid(egid);
        printf(" egid=%d(%s)", (int)egid, egr ? egr->gr_name : "unknown");
    }

    gid_t groups[32];
    int count = getgroups(32, groups);
    if (count < 0) { perror("id: getgroups"); return 1; }
    gr = getgrgid(gid);
    printf(" groups=%u(%s)", gid, gr ? gr->gr_name : "unknown");
    for (int i = 0; i < count; ++i) {
        if (groups[i] == gid) continue;
        gr = getgrgid(groups[i]);
        printf(",%u(%s)", groups[i], gr ? gr->gr_name : "unknown");
    }
    putchar('\n');
    return 0;
}
