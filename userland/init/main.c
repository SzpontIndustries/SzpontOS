/*
 * SzpontOS - Full-featured Init Process (PID 1) & Session Supervisor
 * (C) Copyright by Szpont Industries. All rights reserved.
 *
 * Inspired by 4.4BSD & FreeBSD init(8), NOTES, and pathnames.h.
 * Features:
 *   - Finite State Machine (Single-User, Runcom, Read-TTYs, Multi-User, Clean-TTYs, Catatonia, Death)
 *   - POSIX Zombie & Orphan Reaper (adopts and collects all orphaned background processes)
 *   - Session Supervisor with Anti-Thrashing Hysteresis
 *   - Dynamic Terminal Configuration via /etc/ttys
 *   - BSD RC Subsystem Orchestration (/etc/rc, /etc/rc.shutdown)
 *   - Signal Handling (SIGHUP, SIGTERM, SIGINT, SIGUSR1, SIGUSR2, SIGTSTP, SIGCHLD)
 *   - Client Mode (telinit / init [0|1|6|q|c])
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdbool.h>
#include <unistd.h>
#include <fcntl.h>
#include <signal.h>
#include <errno.h>
#include <time.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/mount.h>
#include <sys/reboot.h>
#include <sys/ioctl.h>
#include <mntent.h>
#include <dirent.h>
#include <termios.h>
#include <sys/kd.h>
#include "../login_session.h"
#include "../install_session.h"
#include "../account_store.h"
#include "../install_identity.h"
#include "../install_library.h"
#include "boot_options.h"
#include "root_device.h"

static const char *boot_mounts[] = {"dev", "proc", "sys", "tmp", "run"};
static enum { POLICY_RESCUE, POLICY_LIVE, POLICY_INSTALLED } policy = POLICY_RESCUE;

static bool is_boot_directory(const char *path) {
    struct stat st;
    return lstat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

/* Only pass verified directory prefixes to lstat/readlink: following even
 * an intermediate absolute link in the live namespace could reach ramfs. */
static bool valid_boot_library(const char *library, identity_status_t *failure) {
    char path[256] = "/newroot/";
    char *name = path + strlen(path);
    if (strlen(path) + strlen(library) >= sizeof(path)) return false;
    strcpy(name, library);
    unsigned hops = 0;
    for (;;) {
        char *part = name;
        struct stat st;
        char *slash;
        /* VFS retains at most 64 components, including newroot. */
        unsigned depth = 1;
        for (;;) {
            if (++depth > 64 || !*part) return false;
            slash = strchr(part, '/');
            if (slash) *slash = 0;
            if (lstat(path, &st)) { *failure = errno == ENOENT ? IDENTITY_MISSING : IDENTITY_IO; return false; }
            if (S_ISLNK(st.st_mode)) break;
            if (!slash) {
                bool valid = valid_boot_permissions(st.st_uid, st.st_gid, st.st_mode) && S_ISREG(st.st_mode) && st.st_size > 0;
                if (!valid) *failure = IDENTITY_INVALID;
                return valid;
            }
            if (!valid_boot_directory_metadata(&st)) { *failure = IDENTITY_INVALID; return false; }
            *slash = '/';
            part = slash + 1;
        }

        /* The hop budget also bounds cycles, including growing suffixes. */
        if (++hops > 16) { *failure = IDENTITY_INVALID; return false; }
        char target[256], expanded[256];
        ssize_t len = readlink(path, target, sizeof(target));
        if (len < 0) { *failure = IDENTITY_IO; return false; }
        if (!len || (size_t)len >= sizeof(target) || len != st.st_size || memchr(target, 0, len)) {
            *failure = IDENTITY_INVALID; return false;
        }
        target[len] = 0;
        if (slash) *slash = '/';
        size_t prefix = target[0] == '/' ? 0 : (size_t)(part - name);
        memcpy(expanded, name, prefix);
        int n = snprintf(expanded + prefix, sizeof(expanded) - prefix, "%s%s", target, slash ? slash : "");
        if (n < 0 || prefix + n >= sizeof(expanded) || !normalize_library(expanded) ||
            (size_t)(name - path) + strlen(expanded) >= sizeof(path)) { *failure = IDENTITY_INVALID; return false; }
        strcpy(name, expanded);
    }
}

static const char *identity_status_name(identity_status_t status) {
    switch (status) {
    case IDENTITY_MISSING: return "missing";
    case IDENTITY_INVALID: return "invalid";
    case IDENTITY_IO: return "I/O error reading";
    default: return "invalid";
    }
}

static const char *invalid_install_path(install_identity_t id, identity_status_t *status, char home[37]) {
    if (id.etc != IDENTITY_VALID) { *status = id.etc; return "/etc"; }
    if (id.commit != IDENTITY_VALID) { *status = id.commit; return "/" INSTALL_COMMIT_PATH; }
    if (id.fstab != IDENTITY_VALID) { *status = id.fstab; return "/" INSTALL_FSTAB_PATH; }
    strcpy(home, id.home);
    return NULL;
}

static int move_boot_mount(const char *prefix, size_t i, bool reverse) {
    char original[64], nested[128];
    snprintf(original, sizeof(original), "/%s", boot_mounts[i]);
    snprintf(nested, sizeof(nested), "%s/%s", prefix, boot_mounts[i]);
    return mount(reverse ? nested : original, reverse ? original : nested, NULL, MS_MOVE, NULL);
}

static bool switch_boot_root(const char *prefix, const char *old_root) {
    size_t moved = 0;
    const size_t count = sizeof(boot_mounts) / sizeof(boot_mounts[0]);
    while (moved < count && !move_boot_mount(prefix, moved, false)) ++moved;
    if (moved == count && !pivot_root(prefix, old_root)) return true;
    while (moved) {
        if (move_boot_mount(prefix, --moved, true)) perror("[BOOT] Cannot restore system mount");
    }
    return false;
}

/* Procfs appends LF only if it fits. Read through EOF even at the kernel
 * limit, reserving space for the optional LF and one overflow byte. */
static bool read_boot_cmdline(char line[BOOT_CMDLINE_LIMIT + 2]) {
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) return false;
    size_t used = 0;
    while (used < BOOT_CMDLINE_LIMIT + 2) {
        ssize_t n = read(fd, line + used, BOOT_CMDLINE_LIMIT + 2 - used);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) { close(fd); return false; }
        if (!n) break;
        used += n;
    }
    close(fd);
    if (used && line[used - 1] == '\n') --used;
    if (used > BOOT_CMDLINE_LIMIT || memchr(line, 0, used)) return false;
    line[used] = 0;
    return true;
}

/* No shell, rc scripts or login processes while account state is uncertain.
 * A valid mounted intent can wait for the installed writer after pivot. */
static void require_accounts(const char *root) {
    install_accounts_t db;
    account_state_t state = ACCOUNT_IO;
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        if (attempt) sleep(attempt);
        state = *root ? account_inspect(root, &db, NULL) : account_replay(root);
        if (state != ACCOUNT_IO) break;
    }
    for (;;) {
        if (*root && (state == ACCOUNT_REDO || state == ACCOUNT_HOME_PENDING)) {
            fprintf(stderr, "[BOOT] %s; replay after root switch\n", account_diagnostic(state));
            return;
        }
        if (state == ACCOUNT_READY) {
            state = account_inspect(root, &db, NULL);
            if (state == ACCOUNT_READY) return;
        }
        fprintf(stderr, "[BOOT] Account repair: %s. Login disabled.\n"
                "For offline repair boot live media, mount root and home, then use passwd --check /mnt.\n"
                "account repair [check/retry/reboot/poweroff]> ", account_diagnostic(state));
        fflush(stderr);
        char command[32];
        if (!fgets(command, sizeof(command), stdin)) {
            clearerr(stdin);
            sleep(2);
            continue;
        }
        command[strcspn(command, "\r\n")] = 0;
        if (!strcmp(command, "check")) state = account_inspect(root, &db, NULL);
        else if (!strcmp(command, "retry")) state = *root ? account_inspect(root, &db, NULL) : account_replay(root);
        else if (!strcmp(command, "reboot") || !strcmp(command, "poweroff")) {
            sync();
            reboot(!strcmp(command, "reboot") ? RB_AUTOBOOT : RB_POWER_OFF);
        }
    }
}

/* The same PID 1 runs from initramfs and then execs the installed init. All
 * probing happens before services or sessions can retain the old namespace. */
static void boot_system_root(char *argv[]) {
    char line[BOOT_CMDLINE_LIMIT + 2];
    /* The active disk root is authoritative even without a commit option or
     * when procfs is temporarily unavailable after pivot_root. */
    struct statfs fs;
    if (getenv("SZPONT_DISK_ROOT") || (statfs("/", &fs) == 0 && fs.f_type == 0xef53)) {
        policy = POLICY_INSTALLED;
        return;
    }
    struct boot_options options;
    if (!read_boot_cmdline(line)) {
        fprintf(stderr, "[BOOT] Cannot read complete /proc/cmdline; using rescue\n");
        return;
    }
    switch (parse_boot_options(line, &options)) {
    case BOOT_LIVE:
        policy = POLICY_LIVE;
        return;
    case BOOT_RESCUE:
        return;
    case BOOT_INVALID:
        fprintf(stderr, "[BOOT] Invalid root boot options; using rescue\n");
        return;
    case BOOT_ROOT:
        break;
    }
    struct root_entry *snapshot = NULL;
    struct root_device root = find_root_device(options.partuuid, &snapshot);
    switch (root.status) {
    case ROOT_MISSING:
        fprintf(stderr, "[BOOT] Root device for PARTUUID=%s not found; using rescue\n", options.partuuid);
        return;
    case ROOT_AMBIGUOUS:
        fprintf(stderr, "[BOOT] Ambiguous root PARTUUID; using rescue\n");
        return;
    case ROOT_INCOMPLETE:
        fprintf(stderr, "[BOOT] Incomplete block inventory at %s: %s; using rescue\n",
                root.path, root.reason);
        return;
    case ROOT_SCAN_ERROR:
        fprintf(stderr, "[BOOT] Cannot enumerate /sys/class/block for PARTUUID=%s (%s); using rescue\n",
                options.partuuid, strerror(root.error));
        return;
    case ROOT_FOUND:
        break;
    }
    const char *device = root.path;
    if (options.require_commit && !root.healthy_gpt) {
        fputs("[BOOT] Installed root requires a healthy GPT; using rescue\n", stderr);
        free_inventory(snapshot);
        return;
    }
    if (mount(device, "/newroot", "ext2", options.readonly ? MS_RDONLY : 0, NULL)) {
        int error = errno;
        fprintf(stderr, "[BOOT] Cannot mount %s on /newroot for PARTUUID=%s (%s); using rescue\n",
                device, options.partuuid, strerror(error));
        free_inventory(snapshot);
        return;
    }
    bool home_mounted = false;
    identity_status_t identity_status = IDENTITY_UNCHECKED;
    char home_uuid[37] = {0};
    install_identity_t initial = {0};
    if (options.require_commit) initial = check_install_identity("/newroot", options.partuuid, IDENTITY_BOOT);
    const char *rejected = options.require_commit ? invalid_install_path(initial, &identity_status, home_uuid) : NULL;
    if (rejected) {
        fprintf(stderr, "[BOOT] %s %s for PARTUUID=%s; using rescue\n",
                identity_status_name(identity_status), rejected, options.partuuid);
        goto reject;
    }
    struct stat st;
    const char *failure = NULL;
    if (lstat("/newroot/bin", &st)) {
        failure = errno == ENOENT ? "missing" : "I/O error reading";
        rejected = "/bin";
    } else if (!valid_boot_directory_metadata(&st)) {
        failure = "invalid metadata";
        rejected = "/bin";
    } else if (lstat("/newroot/bin/init", &st)) {
        failure = errno == ENOENT ? "missing" : "I/O error reading";
        rejected = "/bin/init";
    } else if (!S_ISREG(st.st_mode) || !valid_init_metadata(st.st_uid, st.st_gid, st.st_mode, st.st_size)) {
        failure = "invalid metadata or content";
        rejected = "/bin/init";
    } else if (access("/newroot/bin/init", X_OK)) {
        failure = errno == ENOENT ? "missing" : "I/O error reading";
        rejected = "/bin/init";
    } else rejected = NULL;
    if (rejected) {
        fprintf(stderr, "[BOOT] %s %s; using rescue\n", failure, rejected);
        goto reject;
    }
    const char *libraries[] = {"lib/libc.so", "lib/libm.so", "lib/libszpontaccounts.so"};
    for (size_t i = 0; i < sizeof(libraries) / sizeof(libraries[0]); ++i) {
        identity_status_t library_status = IDENTITY_INVALID;
        if (valid_boot_library(libraries[i], &library_status)) continue;
        fprintf(stderr, "[BOOT] %s library /%s; using rescue\n", identity_status_name(library_status), libraries[i]);
        goto reject;
    }
    bool valid = true;
    for (size_t i = 0; i < sizeof(boot_mounts) / sizeof(boot_mounts[0]); ++i) {
        char path[128];
        snprintf(path, sizeof(path), "/newroot/%s", boot_mounts[i]);
        if (!is_boot_directory(path)) valid = false;
    }
    if (!valid || !is_boot_directory("/newroot/rescue")) {
        fprintf(stderr, "[BOOT] Missing or invalid mount directories; using rescue\n");
        goto reject;
    }
    if (*home_uuid) {
        struct root_device pair = recheck_boot_devices(snapshot, options.partuuid, home_uuid);
        if (pair.status != ROOT_FOUND || !is_boot_directory("/newroot/home") ||
            mount(pair.home_path, "/newroot/home", "ext2", options.readonly ? MS_RDONLY : 0, NULL)) {
            fprintf(stderr, "[BOOT] Cannot verify or mount required /home PARTUUID=%s: %s; using rescue\n",
                    home_uuid, pair.reason ? pair.reason : "unavailable or ambiguous device");
            goto reject;
        }
        home_mounted = true;
    }
    if (options.require_commit) require_accounts("/newroot");
    struct root_device checked = recheck_boot_devices(snapshot, options.partuuid, home_uuid);
    if (checked.status != ROOT_FOUND) {
        fprintf(stderr, "[BOOT] Cannot revalidate boot devices: %s; using rescue\n",
                checked.reason ? checked.reason : "incomplete or ambiguous inventory");
        goto reject;
    }
    if (options.require_commit) {
        install_identity_t final = check_install_identity("/newroot", options.partuuid, IDENTITY_BOOT);
        char final_home[37];
        if (invalid_install_path(final, &identity_status, final_home) || strcmp(home_uuid, final_home) ||
            memcmp(&initial.volumes, &final.volumes, sizeof(final.volumes))) {
            fputs("[BOOT] Installation identity changed; using rescue\n", stderr);
            goto reject;
        }
        /* Older v1 markers only recorded PARTUUIDs. */
        if (memcmp(final.volumes.root, (uint8_t[16]){0}, 16) &&
            (!boot_volume_matches(checked.path, final.volumes.root) ||
             (home_mounted && !boot_volume_matches(checked.home_path, final.volumes.home)))) {
            fputs("[BOOT] Ext2 identity mismatch; using rescue\n", stderr);
            goto reject;
        }
    }
    if (!switch_boot_root("/newroot", "/newroot/rescue")) {
        fprintf(stderr, "[BOOT] Cannot switch root; using rescue\n");
        goto reject;
    }
    free_inventory(snapshot);
    printf("[BOOT] Starting /bin/init from %s as PID 1\n", device);
    char *env[] = {"PATH=/bin:/usr/bin:/usr/tbin:/usr/sbin", "HOME=/root", "USER=root", "TERM=xterm-256color",
                   "SZPONT_DISK_ROOT=1", NULL};
    execve("/bin/init", argv, env);
    int exec_error = errno;
    const char *exec_category = exec_error == ENOENT ? "missing" :
                                exec_error == ENOEXEC ? "invalid content" :
                                exec_error == EACCES ? "invalid metadata" : "I/O error reading";
    fprintf(stderr, "[BOOT] Cannot start /bin/init (%s: %s); restoring rescue\n",
            exec_category, strerror(exec_error));
    /* /rescue/newroot is the original mount directory in the initramfs. */
    if (*home_uuid && umount("/home")) perror("[BOOT] Cannot unmount /home");
    if (switch_boot_root("/rescue", "/rescue/newroot")) {
        umount("/newroot");
        return;
    }
    fprintf(stderr, "[BOOT] Cannot restore rescue namespace\n");
    for (;;) pause();

reject:
    if (home_mounted && umount("/newroot/home")) perror("[BOOT] Cannot unmount rejected home");
    if (umount("/newroot")) perror("[BOOT] Cannot unmount rejected root");
    free_inventory(snapshot);
}

#define COLOR_RESET   "\033[0m"
#define COLOR_BOLD    "\033[1m"
#define COLOR_RED     "\033[1;31m"
#define COLOR_GREEN   "\033[1;32m"
#define COLOR_YELLOW  "\033[1;33m"
#define COLOR_BLUE    "\033[1;34m"
#define COLOR_CYAN    "\033[1;36m"
#define COLOR_WHITE   "\033[1;37m"

#define PATH_CONSOLE  "/dev/console"
#define PATH_TTYS     "/etc/ttys"
#define PATH_RC       "/etc/rc"
#define PATH_RCCONF   "/etc/rc.conf"
#define PATH_SHUTDOWN "/etc/rc.shutdown"
#define PATH_BSHELL   "/bin/sh"
static inline const char *get_startx_path(void) {
    if (access("/usr/bin/startx", X_OK) == 0) return "/usr/bin/startx";
    return "/bin/startx";
}
#define PATH_STARTX   (get_startx_path())

/* Anti-thrashing timing constants (from FreeBSD init) */
#define GETTY_SPACING 5  /* Minimum seconds a session must run before exit */
#define GETTY_NSPACE  4  /* Max rapid crashes allowed before throttling */
#define GETTY_SLEEP   15 /* Seconds to sleep when throttling */

#define SE_OFF        0x0
#define SE_ON         0x1
#define SE_IFEXISTS   0x2
#define SE_SECURE     0x4

typedef enum { SESSION_READY, SESSION_RUNNING, SESSION_REAPED, SESSION_CLEANING } session_phase_t;

typedef struct session {
    char device[64];
    char command[128];
    char type[32];
    int flags;
    pid_t pid;
    session_phase_t phase;
    pid_t leader, revoker;
    time_t cleanup_at;
    time_t started;
    int respawn_count;
    bool is_desktop, running_desktop;
    int resume;
    session_parent_t runtime;
    time_t retry_at;
    struct termios initial;
    bool have_initial;
    struct session *next;
} session_t;

typedef enum {
    STATE_SINGLE_USER,
    STATE_RUNCOM,
    STATE_READ_TTYS,
    STATE_MULTI_USER,
    STATE_CLEAN_TTYS,
    STATE_CATATONIA,
    STATE_DEATH
} init_state_t;

static session_t *g_sessions = NULL;
static volatile sig_atomic_t g_requested_signal = 0;
static unsigned int g_reboot_cmd = RB_AUTOBOOT;
static bool g_fastboot = false;
static bool g_boot_desktop = true;

static bool is_desktop_configured(void) {
    if (access(PATH_STARTX, X_OK) != 0) {
        return false;
    }
    FILE *f = fopen(PATH_RCCONF, "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == '\n' || *p == '\0') continue;
            if (strncmp(p, "x11_enable", 10) == 0 || strncmp(p, "desktop_enable", 14) == 0) {
                if (strstr(p, "\"NO\"") || strstr(p, "'NO'") || strstr(p, "=NO") ||
                    strstr(p, "=no") || strstr(p, "\"no\"")) {
                    fclose(f);
                    return false;
                }
            }
        }
        fclose(f);
    }
    return true;
}

static void sig_handler(int sig) {
    g_requested_signal = sig;
}

static time_t session_time(void) {
    struct timespec now;
    return clock_gettime(CLOCK_MONOTONIC, &now) ? time(NULL) : now.tv_sec;
}

static session_t *find_session_by_pid(pid_t pid) {
    for (session_t *s = g_sessions; s != NULL; s = s->next) {
        if (s->pid == pid || s->revoker == pid) {
            return s;
        }
    }
    return NULL;
}

static const char *session_command(const session_t *sp) {
    if (sp->is_desktop) return PATH_STARTX;
    return policy == POLICY_INSTALLED ? "/bin/login" : sp->command;
}

static void session_reaped(session_t *sp) {
    sp->leader = sp->pid;
    sp->pid = 0;
    sp->phase = SESSION_REAPED;
}

/* PR_SZPONT_REVOKE can wait for a driver for 30 seconds. Keep the scope
 * key in init and reap the helper through the normal child dispatcher. */
static void finish_session(session_t *sp, time_t now) {
    if (sp->revoker || now < sp->cleanup_at) return;
    if (sp->phase == SESSION_REAPED) {
        pid_t child = fork();
        if (!child) _exit(revoke_session(sp->leader) ? 1 : 0);
        if (child < 0) {
            perror("[INIT] fork session revoker");
            sp->cleanup_at = now + 1;
        } else sp->revoker = child;
        return;
    }
    if (sp->phase != SESSION_CLEANING) return;
    int result = sp->runtime.inode ? cleanup_batch(&sp->runtime, true, false) : 0;
    if (result < 0) {
        perror("[INIT] remove runtime");
        sp->cleanup_at = now + 1;
    } else if (!result) {
        memset(&sp->runtime, 0, sizeof(sp->runtime));
        sp->leader = 0;
        sp->cleanup_at = 0;
        sp->phase = SESSION_READY;
    }
}

static pid_t start_session(session_t *sp) {
    if (sp->phase != SESSION_READY || !(sp->flags & SE_ON) || sp->retry_at > session_time()) return 0;
    sp->retry_at = 0;
    char devpath[128];
    if (sp->device[0] == '/') {
        strncpy(devpath, sp->device, sizeof(devpath) - 1);
    } else {
        snprintf(devpath, sizeof(devpath), "/dev/%s", sp->device);
    }

    if (sp->flags & SE_IFEXISTS) {
        struct stat st;
        if (stat(devpath, &st) != 0) {
            return 0; /* Device does not exist; skip */
        }
    }

    if (!sp->have_initial) {
        int fd = open(devpath, O_RDWR | O_NOCTTY);
        if (fd >= 0) {
            sp->have_initial = tcgetattr(fd, &sp->initial) == 0;
            close(fd);
        }
    }
    char runtime_env[96], inode_env[64];
    if (policy == POLICY_INSTALLED || sp->is_desktop) {
        if (create_session_parent(&sp->runtime)) {
            perror("[INIT] create session runtime");
            if (sp->runtime.inode) sp->phase = SESSION_CLEANING;
            sp->retry_at = session_time() + GETTY_SLEEP;
            return -1;
        }
        snprintf(runtime_env, sizeof(runtime_env), SESSION_PARENT "=%s", sp->runtime.path);
        snprintf(inode_env, sizeof(inode_env), SESSION_INODE "=%lu", (unsigned long)sp->runtime.inode);
    }
    pid_t pid = fork();
    if (pid < 0) {
        sp->retry_at = session_time() + GETTY_SLEEP;
        perror("[INIT] fork session");
        if (sp->runtime.inode) sp->phase = SESSION_CLEANING;
        return -1;
    }
    if (pid == 0) {
        if (setsid() < 0 || prctl(PR_SZPONT_TERMINAL, 0UL, 0UL, 0UL, 0UL)) _exit(126);
        int fd = open(devpath, O_RDWR);
        if (fd < 0 || ioctl(fd, TIOCSCTTY, NULL) || tcsetpgrp(fd, getpgrp()) ||
            dup2(fd, STDIN_FILENO) < 0 || dup2(fd, STDOUT_FILENO) < 0 || dup2(fd, STDERR_FILENO) < 0)
            _exit(126);
        if (fd > 2) close(fd);
        if (!strcmp(devpath, PATH_CONSOLE)) {
            ioctl(0, KDSETMODE, (void *)KD_TEXT);
            ioctl(0, KDSKBMODE, (void *)K_XLATE);
        }
        if (sp->have_initial && tcsetattr(0, TCSAFLUSH, &sp->initial)) _exit(126);

        /* Reset signal handlers */
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTERM, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);

        char term_env[64];
        snprintf(term_env, sizeof(term_env), "TERM=%s", sp->type[0] ? sp->type : "xterm-256color");
        session_settings_t region = session_settings(0);

        char *envp[] = {
            "PATH=/bin:/usr/bin:/usr/tbin:/usr/local/bin:/usr/sbin:/sbin",
            "USER=root",
            "LOGNAME=root",
            "HOME=/root",
            "SHELL=/bin/sh",
            "ENV=/etc/shrc",
            "COLORTERM=truecolor",
            term_env,
            region.lang, region.layout, region.zone,
            NULL, NULL, NULL, NULL, NULL
        };
        size_t next = sizeof(envp) / sizeof(envp[0]) - 5;
        if (sp->runtime.inode) {
            envp[next++] = runtime_env;
            envp[next++] = inode_env;
        }
        if (policy == POLICY_LIVE) envp[next++] = "SZPONT_LIVE=1";
        if (sp->is_desktop && sp->resume)
            envp[next++] = sp->resume == INSTALL_SESSION_START && policy == POLICY_LIVE ?
                           SESSION_RESUME "=install" : SESSION_RESUME "=login";

        const char *cmd_to_run = session_command(sp);
        if (policy == POLICY_INSTALLED) {
            char *args[] = {(char *)cmd_to_run, NULL};
            execve(cmd_to_run, args, envp);
            perror(cmd_to_run);
            _exit(127);
        }

        /* Parse command into argv array */
        char cmd_copy[128];
        strncpy(cmd_copy, cmd_to_run, sizeof(cmd_copy) - 1);
        cmd_copy[sizeof(cmd_copy) - 1] = '\0';

        char *argv[16];
        int argc = 0;
        char *token = strtok(cmd_copy, " \t");
        while (token && argc < 15) {
            argv[argc++] = token;
            token = strtok(NULL, " \t");
        }
        argv[argc] = NULL;

        char exec_bin[128];
        if (argc == 0) {
            strncpy(exec_bin, PATH_BSHELL, sizeof(exec_bin) - 1);
            argv[0] = "-sh";
            argv[1] = NULL;
        } else {
            strncpy(exec_bin, argv[0], sizeof(exec_bin) - 1);
            if (!sp->is_desktop && (strcmp(argv[0], PATH_BSHELL) == 0 || strcmp(argv[0], "/bin/sh") == 0)) {
                argv[0] = "-sh";
            }
        }
        exec_bin[sizeof(exec_bin) - 1] = '\0';

        execve(exec_bin, argv, envp);


        /* Fallback if execve failed */
        char *fallback_argv[] = {PATH_BSHELL, NULL};
        execve(fallback_argv[0], fallback_argv, envp);

        _exit(127);
    }

    sp->pid = pid;
    sp->resume = 0;
    sp->phase = SESSION_RUNNING;
    sp->running_desktop = sp->is_desktop;
    sp->started = session_time();
    printf(COLOR_GREEN "[INIT] Started %s session '%s' on %s (PID %d)" COLOR_RESET "\n",
           sp->is_desktop ? "graphical desktop" : "terminal",
           session_command(sp),
           sp->device, pid);
    return pid;
}

static void parse_ttys(void) {
    /* Installed terminals have independent line disciplines. Live and rescue
     * text mode retain the traditional combined keyboard/COM1 console. */
    bool separate = policy == POLICY_INSTALLED || (g_boot_desktop && access(PATH_STARTX, X_OK) == 0);
    FILE *f = fopen(PATH_TTYS, "r");
    if (!f && g_sessions) return; /* Keep the active configuration on a failed reload. */
    for (session_t *s = g_sessions; s; s = s->next) {
        if (s->is_desktop || !strcmp(s->device, "serial")) separate = true;
        s->flags = SE_OFF;
    }
    if (!f) {
        printf(COLOR_YELLOW "[INIT] Warning: %s not found. Using default console configuration." COLOR_RESET "\n", PATH_TTYS);
        session_t *s1 = (session_t *)calloc(1, sizeof(session_t));
        strcpy(s1->device, "console");
        strcpy(s1->command, PATH_BSHELL);
        strcpy(s1->type, "xterm-256color");
        s1->flags = SE_ON | SE_SECURE;
        s1->next = g_sessions;
        g_sessions = s1;

        if (!separate) return;
        session_t *s2 = (session_t *)calloc(1, sizeof(session_t));
        strcpy(s2->device, "serial");
        strcpy(s2->command, PATH_BSHELL);
        strcpy(s2->type, "vt100");
        s2->flags = SE_ON | SE_IFEXISTS | SE_SECURE;
        s2->next = g_sessions;
        g_sessions = s2;
        return;
    }

    char line[256];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == '\n' || *p == '\r' || *p == '\0') {
            continue;
        }

        char dev[64] = {0};
        char cmd[128] = {0};
        char type[32] = {0};
        char status[32] = {0};

        /* Read device */
        int n = 0;
        while (*p && *p != ' ' && *p != '\t' && n < 63) {
            dev[n++] = *p++;
        }
        dev[n] = '\0';
        while (*p == ' ' || *p == '\t') p++;

        /* Read command (possibly in quotes) */
        n = 0;
        if (*p == '"') {
            p++;
            while (*p && *p != '"' && n < 127) {
                cmd[n++] = *p++;
            }
            if (*p == '"') p++;
        } else {
            while (*p && *p != ' ' && *p != '\t' && n < 127) {
                cmd[n++] = *p++;
            }
        }
        cmd[n] = '\0';
        while (*p == ' ' || *p == '\t') p++;

        /* Read type */
        n = 0;
        while (*p && *p != ' ' && *p != '\t' && n < 31) {
            type[n++] = *p++;
        }
        type[n] = '\0';
        while (*p == ' ' || *p == '\t') p++;

        /* Read status */
        n = 0;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && n < 31) {
            status[n++] = *p++;
        }
        status[n] = '\0';

        if (dev[0] == '\0' || cmd[0] == '\0') {
            continue;
        }

        int flags = SE_OFF;
        if (strcmp(status, "on") == 0) {
            flags |= SE_ON;
        } else if (strcmp(status, "onifdesktop") == 0 && separate) {
            flags |= SE_ON | SE_IFEXISTS;
        } else if (strcmp(status, "onifexists") == 0) {
            flags |= (SE_ON | SE_IFEXISTS);
        } else if (strcmp(status, "onifconsole") == 0) {
            flags |= (SE_ON | SE_IFEXISTS);
        }

        /* Check for 'secure' keyword in rest of line */
        if (strstr(p, "secure") != NULL) {
            flags |= SE_SECURE;
        }

        session_t *s = g_sessions;
        while (s && strcmp(s->device, dev)) s = s->next;
        if (!s) {
            s = calloc(1, sizeof(*s));
            if (!s) break;
            strcpy(s->device, dev);
            s->next = g_sessions;
            g_sessions = s;
        }
        strncpy(s->command, cmd, sizeof(s->command) - 1);
        strncpy(s->type, type[0] ? type : "xterm-256color", sizeof(s->type) - 1);
        s->flags = flags;
    }
    fclose(f);
}

/* ========================================================================= */
/* State Machine Implementations                                             */
/* ========================================================================= */

static init_state_t state_single_user(void) {
    if (policy == POLICY_INSTALLED) {
        g_boot_desktop = false;
        return STATE_READ_TTYS;
    }
    printf("\n" COLOR_YELLOW "========================================================" COLOR_RESET "\n");
    printf("  " COLOR_BOLD COLOR_RED "[INIT] ENTERING SINGLE-USER MAINTENANCE MODE" COLOR_RESET "\n");
    printf("  " COLOR_WHITE "Type 'exit' to boot into multi-user mode." COLOR_RESET "\n");
    printf(COLOR_YELLOW "========================================================" COLOR_RESET "\n\n");

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open(PATH_CONSOLE, O_RDWR);
        if (fd >= 0) {
            ioctl(fd, TIOCSCTTY, 0);
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        char *argv[] = {PATH_BSHELL, NULL};
        session_settings_t region = session_settings(0);
        char *envp[] = {
            "PATH=/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin",
            "USER=root",
            "LOGNAME=root",
            "HOME=/root",
            "SHELL=/bin/sh",
            "TERM=xterm-256color",
            "COLORTERM=truecolor",
            region.lang, region.layout, region.zone,
            NULL
        };
        execve(argv[0], argv, envp);
        _exit(1);
    }

    if (pid > 0) {
        int status = 0;
        /* Read pending notifications just like the multi-user supervisor.
         * A shutdown request must not wait for the maintenance shell to exit. */
        for (;;) {
            sigset_t pending = 0;
            sigpending(&pending);
            if (g_requested_signal) pending |= (1U << g_requested_signal);
            const int shutdown_signals[] = {SIGINT, SIGUSR2, SIGUSR1, SIGTERM};
            for (size_t i = 0; i < sizeof(shutdown_signals) / sizeof(shutdown_signals[0]); ++i) {
                if (pending & (1U << shutdown_signals[i])) {
                    g_requested_signal = shutdown_signals[i];
                    return STATE_DEATH;
                }
            }
            pid_t done = waitpid(pid, &status, WNOHANG);
            if (done == pid || (done < 0 && errno != EINTR)) break;
            usleep(100000);
        }
    }

    printf(COLOR_CYAN "[INIT] Exited single-user mode. Resuming standard startup..." COLOR_RESET "\n");
    return STATE_RUNCOM;
}

static init_state_t state_runcom(void) {
    printf(COLOR_CYAN "[INIT] Starting system initialization script (%s)..." COLOR_RESET "\n", PATH_RC);

    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int fd = open(PATH_CONSOLE, O_RDWR);
        if (fd >= 0) {
            ioctl(fd, TIOCSCTTY, 0);
            dup2(fd, STDIN_FILENO);
            dup2(fd, STDOUT_FILENO);
            dup2(fd, STDERR_FILENO);
            if (fd > 2) close(fd);
        }
        char *argv[] = {PATH_BSHELL, PATH_RC, g_fastboot ? "fastboot" : "autoboot", NULL};
        session_settings_t region = session_settings(0);
        char *envp[] = {
            "PATH=/bin:/usr/bin:/usr/tbin:/usr/local/bin:/sbin:/usr/sbin",
            "USER=root",
            "LOGNAME=root",
            "HOME=/root",
            "SHELL=/bin/sh",
            "TERM=xterm-256color",
            "COLORTERM=truecolor",
            region.lang, region.layout, region.zone,
            NULL
        };
        execve(argv[0], argv, envp);
        _exit(127);
    }

    if (pid < 0) {
        printf(COLOR_RED "[INIT] Failed to fork %s: %s" COLOR_RESET "\n", PATH_RC, strerror(errno));
        return STATE_SINGLE_USER;
    }

    int status = 0;
    while (waitpid(pid, &status, 0) != pid) {
        if (g_requested_signal == SIGINT || g_requested_signal == SIGUSR2 ||
            g_requested_signal == SIGUSR1 || g_requested_signal == SIGTERM) {
            return STATE_DEATH;
        }
    }

    if (WIFEXITED(status) && WEXITSTATUS(status) == 0) {
        printf(COLOR_GREEN "[INIT] System initialization (%s) completed successfully." COLOR_RESET "\n", PATH_RC);
        return STATE_READ_TTYS;
    } else {
        printf(COLOR_RED "[INIT] %s exited with status %d! Dropping to single-user mode." COLOR_RESET "\n",
               PATH_RC, WEXITSTATUS(status));
        return STATE_SINGLE_USER;
    }
}

static init_state_t state_read_ttys(void) {
    printf(COLOR_CYAN "[INIT] Loading terminal sessions configuration..." COLOR_RESET "\n");
    /* Keep unfinished cleanup across maintenance mode and cancelled shutdown. */
    parse_ttys();

    for (session_t *s = g_sessions; s != NULL; s = s->next) {
        if ((s->flags & SE_ON) && s->pid == 0 && !s->retry_at) {
            if (g_boot_desktop && strcmp(s->device, "console") == 0 && access(PATH_STARTX, X_OK) == 0) {
                s->is_desktop = true;
                g_boot_desktop = false;
            }
            start_session(s);
        }
    }

    return STATE_MULTI_USER;
}

static init_state_t state_multi_user(void) {
    while (1) {
        /* Check pending signals via sigpending() and signal handler */
        sigset_t pending = 0;
        sigpending(&pending);
        if (g_requested_signal != 0) {
            pending |= (1U << g_requested_signal);
            g_requested_signal = 0;
        }

        if (pending != 0) {
            if (pending & (1U << SIGHUP)) {
                printf(COLOR_CYAN "[INIT] Received SIGHUP: Reloading /etc/ttys configuration..." COLOR_RESET "\n");
                return STATE_CLEAN_TTYS;
            } else if (pending & (1U << SIGINT)) {
                printf(COLOR_YELLOW "[INIT] Received SIGINT: Initiating system reboot..." COLOR_RESET "\n");
                g_reboot_cmd = RB_AUTOBOOT;
                return STATE_DEATH;
            } else if (pending & (1U << SIGUSR2)) {
                printf(COLOR_YELLOW "[INIT] Received SIGUSR2: Initiating system poweroff..." COLOR_RESET "\n");
                g_reboot_cmd = RB_POWER_OFF;
                return STATE_DEATH;
            } else if (pending & (1U << SIGUSR1)) {
                printf(COLOR_YELLOW "[INIT] Received SIGUSR1: Initiating system halt..." COLOR_RESET "\n");
                g_reboot_cmd = RB_HALT_SYSTEM;
                return STATE_DEATH;
            } else if (pending & (1U << SIGTERM)) {
                printf(COLOR_YELLOW "[INIT] Received SIGTERM: Transitioning to single-user mode..." COLOR_RESET "\n");
                g_reboot_cmd = 0;
                return STATE_DEATH;
            } else if (pending & (1U << SIGTSTP)) {
                printf(COLOR_YELLOW "[INIT] Received SIGTSTP: Entering catatonic mode (sessions paused)..." COLOR_RESET "\n");
                return STATE_CATATONIA;
            } else if (pending & (1U << SIGWINCH)) {
                /* Switch console session to graphical desktop (Runlevel 5) */
                session_t *con = NULL;
                for (session_t *s = g_sessions; s != NULL; s = s->next) {
                    if (strcmp(s->device, "console") == 0) {
                        con = s;
                        break;
                    }
                }
                if (con && !con->is_desktop && access(PATH_STARTX, X_OK) == 0) {
                    printf(COLOR_CYAN "[INIT] Switching session on console to graphical desktop (Runlevel 5)..." COLOR_RESET "\n");
                    con->is_desktop = true;
                    if (con->pid > 0) {
                        kill(con->pid, SIGTERM);
                    } else {
                        start_session(con);
                    }
                }
            } else if (pending & (1U << SIGURG)) {
                /* Switch console session to TTY shell (Runlevel 3) */
                session_t *con = NULL;
                for (session_t *s = g_sessions; s != NULL; s = s->next) {
                    if (strcmp(s->device, "console") == 0) {
                        con = s;
                        break;
                    }
                }
                if (con && con->is_desktop) {
                    printf(COLOR_CYAN "[INIT] Switching session on console to TTY shell (Runlevel 3)..." COLOR_RESET "\n");
                    con->is_desktop = false;
                    if (con->pid > 0) {
                        kill(con->pid, SIGTERM);
                    } else {
                        start_session(con);
                    }
                }
            }
        }

        /* One reap path for managers and orphans. Backoff is per terminal:
         * a missing executable must not stall PID 1 or the other login. */
        bool delayed = false;
        time_t now = session_time();
        for (session_t *s = g_sessions; s; s = s->next) {
            bool finishing = s->phase == SESSION_REAPED || s->phase == SESSION_CLEANING;
            if (finishing) finish_session(s, now);
            if (s->phase == SESSION_READY && (s->flags & SE_ON) && (finishing || s->retry_at))
                start_session(s);
            if ((s->phase == SESSION_REAPED && !s->revoker) || s->phase == SESSION_CLEANING ||
                ((s->flags & SE_ON) && s->retry_at)) delayed = true;
        }
        int status;
        pid_t pid = waitpid(-1, &status, delayed ? WNOHANG : 0);
        if (pid <= 0) {
            if (!pid || errno == ECHILD) usleep(100000);
            continue;
        }
        session_t *sp = find_session_by_pid(pid);
        if (!sp) continue;
        now = session_time();
        if (pid == sp->revoker) {
            sp->revoker = 0;
            if (WIFEXITED(status) && !WEXITSTATUS(status)) sp->phase = SESSION_CLEANING;
            else {
                fprintf(stderr, "[INIT] Retrying scope %d on %s\n", sp->leader, sp->device);
                sp->cleanup_at = now + 1;
            }
            continue;
        }
        session_reaped(sp);
        if (!(sp->flags & SE_ON)) continue;
        if (now - sp->started < GETTY_SPACING) ++sp->respawn_count;
        else sp->respawn_count = 0;
        if (sp->running_desktop && sp->is_desktop && WIFEXITED(status) &&
            (WEXITSTATUS(status) == SESSION_ROTATE || WEXITSTATUS(status) == INSTALL_SESSION_START)) {
            /* Only pass the intent through the revocation/cleanup barrier. */
            sp->resume = WEXITSTATUS(status);
        } else if (sp->running_desktop && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            sp->is_desktop = false;
            printf("[INIT] Graphical session ended. Returning to %s on %s.\n", session_command(sp), sp->device);
        }
        if (sp->respawn_count >= GETTY_NSPACE) {
            sp->retry_at = now + GETTY_SLEEP;
            sp->respawn_count = 0;
            fprintf(stderr, "[INIT] Delaying restart on %s for %d seconds\n", sp->device, GETTY_SLEEP);
        }
    }
}

static init_state_t state_clean_ttys(void) {
    /* Reload configuration and update active sessions */
    parse_ttys();

    for (session_t *s = g_sessions; s != NULL; s = s->next) {
        if ((s->flags & SE_ON) && s->pid == 0 && !s->retry_at) {
            start_session(s);
        } else if (!(s->flags & SE_ON) && s->pid > 0) {
            kill(s->pid, SIGHUP);
        }
    }

    return STATE_MULTI_USER;
}

static init_state_t state_catatonia(void) {
    while (1) {
        pause();
        if (g_requested_signal == SIGHUP) {
            g_requested_signal = 0;
            return STATE_CLEAN_TTYS;
        } else if (g_requested_signal == SIGINT || g_requested_signal == SIGUSR2 ||
                   g_requested_signal == SIGUSR1 || g_requested_signal == SIGTERM) {
            return STATE_DEATH;
        }
    }
}

static init_state_t shutdown_cancelled(void) {
    const int signals[] = {SIGINT, SIGTERM, SIGUSR1, SIGUSR2, SIGHUP, SIGTSTP, SIGCHLD};
    g_requested_signal = 0;
    for (size_t i = 0; i < sizeof(signals) / sizeof(signals[0]); ++i) signal(signals[i], sig_handler);
    return STATE_SINGLE_USER;
}

static init_state_t state_death(void) {
    /* Maintenance mode reaches this state without passing through the
     * multi-user signal dispatcher, including a retry after a failed flush. */
    if (g_requested_signal == SIGUSR2) g_reboot_cmd = RB_POWER_OFF;
    else if (g_requested_signal == SIGUSR1) g_reboot_cmd = RB_HALT_SYSTEM;
    else if (g_requested_signal == SIGINT) g_reboot_cmd = RB_AUTOBOOT;
    else if (g_requested_signal == SIGTERM) g_reboot_cmd = 0;
    g_requested_signal = 0;

    printf("\n" COLOR_YELLOW "========================================================" COLOR_RESET "\n");
    printf("  " COLOR_BOLD COLOR_RED "[INIT] SHUTTING DOWN SYSTEM..." COLOR_RESET "\n");
    printf(COLOR_YELLOW "========================================================" COLOR_RESET "\n\n");

    /* Ignore signals during shutdown sequence to prevent re-entrancy or state alteration */
    signal(SIGINT, SIG_IGN);
    signal(SIGTERM, SIG_IGN);
    signal(SIGUSR1, SIG_IGN);
    signal(SIGUSR2, SIG_IGN);
    signal(SIGHUP, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGCHLD, SIG_IGN);

    /* Step 1: Run /etc/rc.shutdown if present */
    struct stat st;
    if (stat(PATH_SHUTDOWN, &st) == 0) {
        pid_t pid = fork();
        if (pid == 0) {
            /* The shell must be able to wait for its own shutdown helpers. */
            signal(SIGCHLD, SIG_DFL);
            setsid();
            char *argv[] = {PATH_BSHELL, PATH_SHUTDOWN, NULL};
            char *envp[] = {"PATH=/bin:/usr/bin:/usr/tbin", "USER=root", "HOME=/root", "TERM=xterm-256color", NULL};
            execve(argv[0], argv, envp);
            _exit(0);
        }
        if (pid > 0) {
            int status = 0;
            waitpid(pid, &status, 0);
        }
    }

    /* Step 2: Revoke managed terminal sessions */
    for (session_t *s = g_sessions; s != NULL; s = s->next) {
        if (s->pid > 0) {
            kill(s->pid, SIGHUP);
        }
    }

    /* Step 3: Broadcast SIGTERM to all processes */
    printf(COLOR_YELLOW "[INIT] Sending SIGTERM to all active processes..." COLOR_RESET "\n");
    kill(-1, SIGTERM);

    /* Grace period: wait up to 1.5 seconds for processes to terminate */
    for (int i = 0; i < 6; i++) {
        int status;
        while (waitpid(-1, &status, WNOHANG) > 0) {}
        usleep(250000);
    }

    /* Step 4: Broadcast SIGKILL to all surviving processes */
    printf(COLOR_RED "[INIT] Sending SIGKILL to remaining processes..." COLOR_RESET "\n");
    kill(-1, SIGKILL);
    for (int i = 0; i < 2; i++) {
        int status;
        while (waitpid(-1, &status, WNOHANG) > 0) {}
        usleep(100000);
    }

    for (session_t *s = g_sessions; s; s = s->next) {
        /* Shutdown reaps children in bulk, including any revocation helper. */
        s->revoker = 0;
        if (s->pid > 0) session_reaped(s);
        if (s->phase == SESSION_REAPED && !revoke_session(s->leader)) s->phase = SESSION_CLEANING;
        while (s->phase == SESSION_CLEANING && s->cleanup_at <= session_time())
            finish_session(s, session_time());
    }

    /* Sessions may hold both open documents and a cwd inside /home. */
    printf(COLOR_CYAN "[INIT] Flushing filesystem buffers..." COLOR_RESET "\n");
    sync();
    /* Unmount removable filesystems from the deepest path upwards. Keep the
     * running root attached, but freeze it and flush before the hardware exit. */
    for (;;) {
        FILE *table = setmntent("/proc/mounts", "r");
        char target[128] = "";
        struct mntent *entry;
        if (!table) {
            perror("[INIT] Cannot read mounts; shutdown cancelled");
            return shutdown_cancelled();
        }
        while ((entry = getmntent(table)))
            if (!strcmp(entry->mnt_type, "ext2") && strcmp(entry->mnt_dir, "/") &&
                strlen(entry->mnt_dir) > strlen(target)) snprintf(target, sizeof(target), "%s", entry->mnt_dir);
        if (ferror(table)) {
            perror("[INIT] Mount table read failed; shutdown cancelled");
            endmntent(table);
            return shutdown_cancelled();
        }
        endmntent(table);
        if (!target[0]) break;
        if (umount(target)) {
            perror("[INIT] Could not cleanly unmount filesystem; shutdown cancelled");
            return shutdown_cancelled();
        }
    }

    /* If SIGTERM requested transition to single user */
    if (g_reboot_cmd == 0) {
        return shutdown_cancelled();
    }

    struct statfs root_stats;
    if (statfs("/", &root_stats)) {
        perror("[INIT] Cannot inspect root filesystem; shutdown cancelled");
        return shutdown_cancelled();
    }
    if (root_stats.f_type == 0xef53 &&
        mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL)) {
        perror("[INIT] Root flush failed; shutdown cancelled (retry with poweroff)");
        return shutdown_cancelled();
    }

    /* Step 6: Hardware reboot / poweroff */
    if (g_reboot_cmd == RB_POWER_OFF) {
        printf(COLOR_BOLD COLOR_GREEN "[INIT] Power down machine." COLOR_RESET "\n");
    } else if (g_reboot_cmd == RB_HALT_SYSTEM) {
        printf(COLOR_BOLD COLOR_GREEN "[INIT] System halted." COLOR_RESET "\n");
    } else {
        printf(COLOR_BOLD COLOR_GREEN "[INIT] Rebooting machine." COLOR_RESET "\n");
    }

    reboot(g_reboot_cmd);

    /* Loop forever if reboot syscall returns */
    while (1) {
        pause();
    }
}

/* ========================================================================= */
/* Client Mode (telinit / init [0|1|6|q|c])                                  */
/* ========================================================================= */

static int run_client(int argc, char *argv[]) {
    if (getuid() != 0) {
        fprintf(stderr, "init: Permission denied (root required)\n");
        return 1;
    }

    if (argc < 2) {
        fprintf(stderr, "Usage: init {0|1|3|5|6|q|c|poweroff|reboot|single|reload|desktop|tty}\n");
        return 1;
    }

    const char *arg = argv[1];
    int sig = 0;

    if (strcmp(arg, "0") == 0 || strcmp(arg, "poweroff") == 0) {
        sig = SIGUSR2;
    } else if (strcmp(arg, "6") == 0 || strcmp(arg, "reboot") == 0) {
        sig = SIGINT;
    } else if (strcmp(arg, "1") == 0 || strcmp(arg, "s") == 0 || strcmp(arg, "single") == 0) {
        sig = SIGTERM;
    } else if (strcmp(arg, "5") == 0 || strcmp(arg, "desktop") == 0 || strcmp(arg, "gui") == 0) {
        sig = SIGWINCH;
    } else if (strcmp(arg, "3") == 0 || strcmp(arg, "tty") == 0 || strcmp(arg, "text") == 0) {
        sig = SIGURG;
    } else if (strcmp(arg, "q") == 0 || strcmp(arg, "reload") == 0) {
        sig = SIGHUP;
    } else if (strcmp(arg, "c") == 0 || strcmp(arg, "pause") == 0) {
        sig = SIGTSTP;
    } else {
        fprintf(stderr, "init: unknown runlevel / directive '%s'\n", arg);
        return 1;
    }

    if (kill(1, sig) != 0) {
        perror("init: failed to signal PID 1");
        return 1;
    }

    return 0;
}

/* ========================================================================= */
/* Entry Point (main)                                                        */
/* ========================================================================= */

int main(int argc, char *argv[]) {
    /* If executed by user or shell (non-PID-1) */
    if (getpid() != 1) {
        return run_client(argc, argv);
    }

    boot_system_root(argv);
    if (policy == POLICY_INSTALLED) require_accounts("");

    printf("\n" COLOR_CYAN "========================================================" COLOR_RESET "\n");
    printf("  " COLOR_GREEN "[INIT]" COLOR_RESET " " COLOR_WHITE "SzpontOS System Init Process (PID 1) Started" COLOR_RESET "\n");
    printf("  " COLOR_GREEN "[INIT]" COLOR_RESET " " COLOR_BOLD "Architecture: FreeBSD FSM & POSIX Session Supervisor" COLOR_RESET "\n");
    printf(COLOR_CYAN "========================================================" COLOR_RESET "\n\n");

    /* Create initial session */
    setsid();

    /* Configure signal handlers for PID 1 */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = sig_handler;
    sigfillset(&sa.sa_mask);
    sa.sa_flags = SA_RESTART;

    sigaction(SIGHUP, &sa, NULL);
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGTSTP, &sa, NULL);
    sigaction(SIGCHLD, &sa, NULL);
    sigaction(SIGWINCH, &sa, NULL);
    sigaction(SIGURG, &sa, NULL);

    /* Ignore job control signals in PID 1 */
    signal(SIGTTIN, SIG_IGN);
    signal(SIGTTOU, SIG_IGN);

    /* Determine initial state & configuration */
    init_state_t state = STATE_RUNCOM;
    /* Probe the active root after the pivot/exec: the ESP contains only the
     * rescue environment, while the installed root owns the session policy. */
    g_boot_desktop = policy != POLICY_RESCUE && is_desktop_configured();

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-s") == 0 || strcmp(argv[i], "single") == 0) {
            state = STATE_SINGLE_USER;
            g_boot_desktop = false;
        } else if (strcmp(argv[i], "-f") == 0) {
            g_fastboot = true;
        } else if (strcmp(argv[i], "-t") == 0 || strcmp(argv[i], "-text") == 0 ||
                   strcmp(argv[i], "text") == 0 || strcmp(argv[i], "tty") == 0 ||
                   strcmp(argv[i], "3") == 0) {
            g_boot_desktop = false;
        } else if (strcmp(argv[i], "-g") == 0 || strcmp(argv[i], "-gui") == 0 ||
                   strcmp(argv[i], "gui") == 0 || strcmp(argv[i], "desktop") == 0 ||
                   strcmp(argv[i], "5") == 0) {
            g_boot_desktop = policy != POLICY_RESCUE;
        }
    }

    /* Start State Machine Loop */
    while (1) {
        switch (state) {
        case STATE_SINGLE_USER:
            state = state_single_user();
            break;
        case STATE_RUNCOM:
            state = state_runcom();
            break;
        case STATE_READ_TTYS:
            state = state_read_ttys();
            break;
        case STATE_MULTI_USER:
            state = state_multi_user();
            break;
        case STATE_CLEAN_TTYS:
            state = state_clean_ttys();
            break;
        case STATE_CATATONIA:
            state = state_catatonia();
            break;
        case STATE_DEATH:
            state = state_death();
            break;
        }
    }

    return 0;
}
