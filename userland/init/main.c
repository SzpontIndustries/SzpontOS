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
#include <elf.h>
#include <crypt.h>
#include <SzpontInstall/install_boot.h>
#include <SzpontInstall/install_gpt_disk.h>
#include <SzpontInstall/install_crc32.h>
#include <linux/szpont_block.h>
#include <SzpontSession/login_session.h>
#include <SzpontSession/install_session.h>
#include <SzpontAccounts/account_store.h>
#include <SzpontInstall/install_identity.h>
#include <SzpontInstall/install_library.h>
#include <SzpontInstall/install_runtime.h>
#include <SzpontInstall/install_record.h>
#include "boot_options.h"
#include "root_device.h"

static const char *boot_mounts[] = {"dev", "proc", "sys", "tmp", "run"};
static enum { POLICY_RESCUE, POLICY_LIVE, POLICY_INSTALLED } policy = POLICY_RESCUE;

/* Refuse truncation and non-executable entry points before dirtying Ext2. */
enum component_kind { LIBRARY, INTERPRETER, PROGRAM, USER_PROGRAM, RESOURCE };
static identity_status_t inspect_elf(int fd, uint64_t size, enum component_kind kind) {
    bool program = kind == PROGRAM || kind == USER_PROGRAM;
    Elf64_Ehdr h;
    if (size < sizeof(h)) return IDENTITY_INVALID;
    if (pread(fd, &h, sizeof(h), 0) != sizeof(h)) return IDENTITY_IO;
    if (memcmp(h.e_ident, ELFMAG "\2\1\1", 7) || h.e_machine != EM_X86_64 ||
        (h.e_type != ET_DYN && (!program || h.e_type != ET_EXEC)) || h.e_version != EV_CURRENT ||
        h.e_ehsize != sizeof(h) || h.e_phentsize != sizeof(Elf64_Phdr) ||
        h.e_phoff > size || h.e_phnum > (size - h.e_phoff) / sizeof(Elf64_Phdr)) return IDENTITY_INVALID;
    bool executable = false, dynamic = false, interpreted = false, needed = false;
    for (unsigned i = 0; i < h.e_phnum; ++i) {
        Elf64_Phdr ph;
        if (pread(fd, &ph, sizeof(ph), h.e_phoff + i * sizeof(ph)) != sizeof(ph)) return IDENTITY_IO;
        if (ph.p_offset > size || ph.p_filesz > size - ph.p_offset) return IDENTITY_INVALID;
        if (ph.p_type == PT_DYNAMIC && ph.p_filesz) dynamic = true;
        if (kind == INTERPRETER && ph.p_type == PT_DYNAMIC) {
            if (ph.p_filesz % sizeof(Elf64_Dyn)) return IDENTITY_INVALID;
            bool terminated = false;
            for (uint64_t at = 0; at < ph.p_filesz; at += sizeof(Elf64_Dyn)) {
                Elf64_Dyn item;
                if (pread(fd, &item, sizeof(item), ph.p_offset + at) != sizeof(item)) return IDENTITY_IO;
                if (item.d_tag == DT_NEEDED) needed = true;
                if (item.d_tag == DT_NULL) { terminated = true; break; }
            }
            if (!terminated) return IDENTITY_INVALID;
        }
        if (ph.p_type == PT_INTERP) {
            char path[sizeof("/" NATIVE_LOADER)];
            if (!program || interpreted || ph.p_filesz != sizeof(path)) return IDENTITY_INVALID;
            if (pread(fd, path, sizeof(path), ph.p_offset) != sizeof(path)) return IDENTITY_IO;
            if (memcmp(path, "/" NATIVE_LOADER, sizeof(path))) return IDENTITY_INVALID;
            interpreted = true;
        }
        if (ph.p_type != PT_LOAD) continue;
        if (ph.p_filesz > ph.p_memsz || ph.p_vaddr > UINT64_MAX - ph.p_memsz) return IDENTITY_INVALID;
        if ((ph.p_flags & PF_X) && h.e_entry >= ph.p_vaddr && h.e_entry - ph.p_vaddr < ph.p_filesz)
            executable = true;
    }
    if (!dynamic || (program && !interpreted) || (kind == INTERPRETER && (interpreted || needed)) ||
        (kind != LIBRARY && !executable)) return IDENTITY_INVALID;
    return IDENTITY_VALID;
}

static identity_status_t check_content(const char *path, off_t size, enum component_kind kind, const uint32_t *expected) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return IDENTITY_IO;
    identity_status_t status = kind == RESOURCE ? IDENTITY_VALID : inspect_elf(fd, size, kind);
    if (status == IDENTITY_VALID && expected) {
        uint8_t buffer[8192];
        uint32_t crc = 0;
        while (size > 0) {
            ssize_t n = read(fd, buffer, (size_t)size < sizeof(buffer) ? (size_t)size : sizeof(buffer));
            if (n <= 0) { status = IDENTITY_IO; break; }
            crc = install_crc32(crc, buffer, n);
            size -= n;
        }
        if (status == IDENTITY_VALID && crc != *expected) status = IDENTITY_INVALID;
    }
    return close(fd) ? IDENTITY_IO : status;
}

/* Only pass verified directory prefixes to lstat/readlink: following even
 * an intermediate absolute link in the live namespace could reach ramfs. */
static bool valid_component(const char *root, const char *library, enum component_kind kind,
                            identity_status_t *failure, const uint32_t *crc) {
    char path[256];
    snprintf(path, sizeof(path), "%s/", root);
    *failure = IDENTITY_INVALID;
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
                if (!S_ISREG(st.st_mode) || st.st_size <= 0 || st.st_uid || st.st_gid) return false;
                if (kind == RESOURCE && !crc) return !access(path, R_OK);
                if (!valid_boot_permissions(st.st_uid, st.st_gid, st.st_mode)) return false;
                if (kind != LIBRARY && kind != RESOURCE && (!(st.st_mode & 0111) || access(path, X_OK))) return false;
                if ((kind == USER_PROGRAM || kind == INTERPRETER) && !(st.st_mode & 0001)) return false;
                *failure = check_content(path, st.st_size, kind, crc);
                return *failure == IDENTITY_VALID;
            }
            if (!valid_boot_directory_metadata(&st)) { *failure = IDENTITY_INVALID; return false; }
            *slash = '/';
            part = slash + 1;
        }

        /* The hop budget also bounds cycles, including growing suffixes. */
        if ((crc && kind != LIBRARY) || ++hops > RUNTIME_LINK_LIMIT) { *failure = IDENTITY_INVALID; return false; }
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

static bool loader_content_matches(const char *path, const uint8_t expected[32]) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    if (fd < 0) return false;
    bool matched = false;
    if (!fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && (uint64_t)st.st_size <= SIZE_MAX) {
        size_t size = (size_t)st.st_size;
        uint8_t *bytes = malloc(size);
        size_t offset = 0;
        while (bytes && offset < size) {
            ssize_t n = read(fd, bytes + offset, size - offset);
            if (n <= 0) break;
            offset += (size_t)n;
        }
        uint8_t digest[32];
        if (bytes && offset == size && !blake2b256(digest, bytes, size)) matched = !memcmp(digest, expected, 32);
        free(bytes);
    }
    return close(fd) ? false : matched;
}

static const char *identity_status_name(identity_status_t status) {
    switch (status) {
    case IDENTITY_MISSING: return "missing";
    case IDENTITY_INVALID: return "invalid";
    case IDENTITY_IO: return "I/O error reading";
    default: return "invalid";
    }
}

static int move_boot_mount(const char *prefix, size_t i, bool reverse) {
    char original[64], nested[128];
    snprintf(original, sizeof(original), "/%s", boot_mounts[i]);
    snprintf(nested, sizeof(nested), "%s/%s", prefix, boot_mounts[i]);
    return mount(reverse ? nested : original, reverse ? original : nested, NULL, MS_MOVE, NULL);
}

enum transition { SWITCHED, RESTORED, BROKEN };

static enum transition switch_boot_root(const char *prefix, const char *old_root) {
    size_t moved = 0;
    const size_t count = sizeof(boot_mounts) / sizeof(boot_mounts[0]);
    while (moved < count && !move_boot_mount(prefix, moved, false)) ++moved;
    if (moved == count && !pivot_root(prefix, old_root)) return SWITCHED;
    fprintf(stderr, "[BOOT] %s %s: %s\n", moved == count ? "pivot_root" : "MS_MOVE",
            moved == count ? prefix : boot_mounts[moved], strerror(errno));
    enum transition result = RESTORED;
    while (moved) {
        if (move_boot_mount(prefix, --moved, true)) {
            perror("[BOOT] Cannot restore system mount");
            result = BROKEN;
        }
    }
    return result;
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

enum login_readiness { LOGIN_UNAVAILABLE, LOGIN_TEXT, LOGIN_DESKTOP };
struct boot_plan {
    enum login_readiness login;
    enum boot_mode source;
    struct boot_options options;
    struct root_entry *snapshot;
    struct root_device devices;
    install_identity_t identity;
    install_volumes_t volumes;
    struct stat init;
    char runtime_pin[65];
    uint8_t gpt[32];
    bool gpt_pinned;
    account_state_t accounts;
    unsigned char journal[32];
    unsigned char backup[32];
    bool backup_valid, inspected;
    bool root_mounted, home_mounted;
};

static bool reject_boot(const char *what, const char *reason) {
    fprintf(stderr, "[BOOT] %s: %s; using rescue\n", what, reason);
    return false;
}

static bool valid_devices(struct root_device d) {
    switch (d.status) {
    case ROOT_FOUND: return true;
    case ROOT_MISSING: return reject_boot("PARTUUID", "device not found");
    case ROOT_AMBIGUOUS: return reject_boot("PARTUUID", "ambiguous device");
    case ROOT_INCOMPLETE: return reject_boot(d.path, d.reason);
    default: return reject_boot("block inventory I/O", strerror(d.error));
    }
}

/* The installer owns the alignment slot immediately before its 1 MiB ESP.
 * A published marker alone cannot supersede an unfinished disk operation. */
static bool check_transaction(struct boot_plan *p) {
    const struct root_entry *root = p->snapshot;
    while (root && strcmp(root->name, p->devices.path + 5)) root = root->next;
    if (!root) return reject_boot("GPT", "lost root partition");
    const struct root_entry *disk = NULL, *parts[3] = {0};
    for (const struct root_entry *e = p->snapshot; e; e = e->next) {
        if (e->table && !strcmp(e->name, root->parent)) disk = e;
        if (strcmp(e->parent, root->parent)) continue;
        if (!e->number || e->number > 3 || parts[e->number - 1])
            return reject_boot("installer journal", "ambiguous partition layout");
        parts[e->number - 1] = e;
    }
    if (!disk || !parts[0] || parts[0] == root || parts[0]->start != 2048)
        return reject_boot("installer journal", "cannot locate installer transaction slot");
    if (parts[1] != root || (p->root_mounted &&
        strcasecmp(parts[2] ? parts[2]->uuid : "", p->identity.home)))
        return reject_boot("GPT", "root or home partition mismatch");

    /* sysfs sizes are in 512-byte units, GPT uses logical sectors. */
    inventory_read_t scan = {0};
    uint64_t sector = decimal(attribute(disk->name, "queue/logical_block_size", &scan).text, 4096);
    if (scan.failed || !sector) return reject_boot("GPT", "cannot read logical sector size");
    layout_options_t options = {.root_mib = root->size / 2048, .separate_home = parts[2] != NULL};
    layout_t plan;
    if (install_plan_layout(sector, disk->size * 512 / sector, options, &plan) ||
        plan.total * sector != disk->size * 512)
        return reject_boot("GPT", "disk geometry mismatch");
    const uint64_t bounds[] = {plan.esp_start, plan.root_start, plan.root_end, plan.home_end};
    unsigned count = plan.home_end ? 3 : 2;
    for (unsigned i = 0; i < count; ++i) {
        if (parts[i]->start * 512 != bounds[i] * sector ||
            parts[i]->size * 512 != (bounds[i+1] - bounds[i]) * sector)
            return reject_boot("GPT", "partition geometry mismatch");
    }

    char path[sizeof(p->devices.path)];
    snprintf(path, sizeof(path), "/dev/%s", disk->name);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return reject_boot("GPT and installer journal I/O", strerror(errno));
    uint8_t metadata[INSTALL_GPT_MAX], record[SZPONT_REINSTALL_JOURNAL_BYTES], digest[32];
    const char *error = install_read_gpt(fd, plan, metadata);
    bool read_slot = !error && install_read_region(fd, plan.esp_start * sector - sizeof(record), record, sizeof(record));
    int closed = close(fd);
    if (error) return reject_boot("GPT", error);
    if (!read_slot || closed) return reject_boot(path, "installer journal I/O error");
    for (unsigned i = 0; i < count; ++i) {
        char uuid[37];
        if (!partition_guid(uuid, plan, metadata, i) || strcasecmp(uuid, parts[i]->uuid))
            return reject_boot("GPT", "published PARTUUID mismatch");
    }
    if (!install_gpt_digest(plan, metadata, digest)) return reject_boot("GPT", "cannot compute identity");
    if (p->gpt_pinned && memcmp(digest, p->gpt, sizeof(digest)))
        return reject_boot("GPT", "disk identity changed during inspection");
    if (!memcmp(record + 32, SZPONT_FRESH_MAGIC, 8) || !memcmp(record + 32, "SZKEEP02", 8) ||
        !memcmp(record + 32, "SZDONE02", 8)) return reject_boot(path, "interrupted installation transaction");
    for (size_t i = 0; i < sizeof(record); ++i)
        if (record[i]) return reject_boot(path, "invalid installation journal");
    memcpy(p->gpt, digest, sizeof(digest));
    p->gpt_pinned = true;
    return true;
}

static bool check_identity(struct boot_plan *p, bool initial) {
    if (!p->options.require_commit) {
        /* Older system images use the skeleton account format. Never fall
         * back to it for a damaged or partially published installation. */
        struct stat st;
        if (lstat("/newroot/etc", &st) || !valid_boot_directory_metadata(&st))
            return reject_boot("/etc", "unavailable or invalid directory");
        const char *managed[] = {"/newroot/" INSTALL_COMMIT_PATH, "/newroot/" INSTALL_COMMIT_PATH ".pending",
                                 "/newroot/" INSTALL_BINDING_PATH, "/newroot/" INSTALL_RUNTIME_PENDING, "/newroot" ACCOUNT_JOURNAL};
        for (size_t i = 0; i < sizeof(managed) / sizeof(managed[0]); ++i) {
            if (!lstat(managed[i], &st)) {
                if (!initial || !p->devices.healthy_gpt) return reject_boot(managed[i], "unexpected managed root");
                p->options.require_commit = true;
                break;
            }
            if (errno != ENOENT) return reject_boot(managed[i], strerror(errno));
        }
        if (!p->options.require_commit) return true;
    }
    install_identity_t id = check_install_identity("/newroot", p->options.partuuid, IDENTITY_INSPECT);
    if (id.etc != IDENTITY_VALID) return reject_boot("/etc", identity_status_name(id.etc));
    struct stat st;
    if (!lstat("/newroot/" INSTALL_COMMIT_PATH ".pending", &st))
        return reject_boot(INSTALL_COMMIT_PATH, "interrupted commit publication");
    if (errno != ENOENT) return reject_boot("pending commit I/O", strerror(errno));
    if (!lstat("/newroot/" INSTALL_RUNTIME_PENDING, &st))
        return reject_boot("runtime repair", "interrupted; boot matching ISO and use --recover-runtime");
    if (errno != ENOENT) return reject_boot("runtime repair I/O", strerror(errno));
    if (id.commit != IDENTITY_VALID) return reject_boot(INSTALL_COMMIT_PATH, identity_status_name(id.commit));
    if (p->options.rescue && !memcmp(id.volumes.root, (uint8_t[16]){0}, 16))
        return reject_boot(INSTALL_COMMIT_PATH, "rescue requires a UUID-bound installation");
    if (id.fstab != IDENTITY_VALID) return reject_boot(INSTALL_FSTAB_PATH, identity_status_name(id.fstab));
    if (!initial && (strcmp(id.home, p->identity.home) || memcmp(&id.volumes, &p->identity.volumes, sizeof(id.volumes))))
        return reject_boot("installation identity", "commit or fstab changed");
    p->identity = id;
    return true;
}

static bool inspect_terminals(void);

static bool desktop_missing(const char *path) {
    fprintf(stderr, "[BOOT] Desktop unavailable: /%s missing or invalid; using /bin/login (retry with init 5)\n", path);
    return false;
}

struct runtime_view {
    install_runtime_source_t record;
    size_t length;
};

/* The pin crosses execve, unlike the staged mount and the boot plan. Never
 * accept a different well-formed record (including a legacy downgrade). */
static bool load_runtime(const char *path, const install_volumes_t *volumes, struct runtime_view *view,
                         char pin[65]) {
    static const char hex[] = "0123456789abcdef";
    uint8_t digest[32];
    if (!memcmp(volumes->root, (uint8_t[16]){0}, 16)) {
        struct stat st;
        if (!lstat(path, &st) || errno != ENOENT) return false;
        strcpy(pin, "legacy");
        return true;
    }
    if (!read_runtime_record(path, volumes, &view->record, &view->length, digest)) return false;
    for (unsigned i = 0; i < sizeof(digest); ++i) {
        pin[2*i] = hex[digest[i] >> 4];
        pin[2*i+1] = hex[digest[i] & 15];
    }
    pin[64] = 0;
    return true;
}

static bool generated_metadata(const struct stat *st) {
    return valid_fstab_metadata(st) && st->st_nlink == 1 && (st->st_mode & 07777) == 0644;
}

static bool desktop_settings(const char *root, const struct runtime_view *view) {
    char path[256], data[4097], expected[4097];
    struct stat st;
    snprintf(path, sizeof(path), "%s/etc/X11", root);
    if (lstat(path, &st) || !valid_boot_directory_metadata(&st)) return desktop_missing("etc/X11");
    bool bound = view->length == sizeof(view->record) && !memcmp(view->record.version, "SZDEP005", 8);
    const char *layout = "us";
    for (unsigned i = 0; i < SETTING_COUNT; ++i) {
        size_t n;
        if (!bound && i < FIRST_XORG && i != 1) continue;
        snprintf(path, sizeof(path), "%s/%s", root, settings[i]);
        identity_status_t status = read_identity(path, data, sizeof(data), generated_metadata, &n);
        if (!view->length && i == 1 && status == IDENTITY_MISSING) continue;
        if (status != IDENTITY_VALID) return desktop_missing(settings[i]);
        if (bound) {
            if (!record_checksum(data, n, view->record.generated.digest[i])) return desktop_missing(settings[i]);
            continue;
        }
        /* Older records lack output hashes. Reproduce both complete files
         * from the installed templates and the session's keyboard setting. */
        if (memchr(data, 0, n)) return desktop_missing(settings[i]);
        data[n] = 0;
        if (i == 1) {
            char *state = NULL;
            bool found = false;
            for (char *line = strtok_r(data, "\n", &state); line; line = strtok_r(NULL, "\n", &state)) {
                if (strncmp(line, "XKB_DEFAULT_LAYOUT=", 19)) continue;
                if (found || (strcmp(line + 19, "pl") && strcmp(line + 19, "us"))) return desktop_missing(settings[i]);
                layout = !strcmp(line + 19, "pl") ? "pl" : "us";
                found = true;
            }
            if (view->length && !found) return desktop_missing(settings[i]);
            continue;
        }
        size_t size;
        snprintf(path, sizeof(path), "%s/usr/share/szpontinstall/%s", root, strrchr(settings[i], '/') + 1);
        if (read_identity(path, expected, sizeof(expected), valid_fstab_metadata, &size) != IDENTITY_VALID ||
            size != n || memchr(expected, 0, size)) return desktop_missing(settings[i]);
        expected[size] = 0;
        if (!apply_xorg_layout(expected, layout) || memcmp(data, expected, n)) return desktop_missing(settings[i]);
    }
    return true;
}

static bool desktop_ready(const char *root, const struct runtime_view *view) {
    if (view->length && view->record.runtime.source.boot.profile != PROFILE_DESKTOP) return false;
    const desktop_crc_t *crc = view->length >= sizeof(install_desktop_source_t) ? &view->record.runtime.desktop : NULL;
    if (!desktop_settings(root, view)) return false;
    identity_status_t status;
    for (size_t i = 0; i < RUNTIME_COUNT(desktop_programs); ++i) {
        enum component_kind kind = !strcmp(desktop_programs[i], "usr/bin/szpontdesktop") ? USER_PROGRAM : PROGRAM;
        if (!valid_component(root, desktop_programs[i], kind, &status, crc ? &crc->programs[i] : NULL))
            return desktop_missing(desktop_programs[i]);
    }
    for (size_t i = 0; i < RUNTIME_COUNT(desktop_libraries); ++i)
        if (!valid_component(root, desktop_libraries[i], LIBRARY, &status, crc ? &crc->libraries[i] : NULL))
            return desktop_missing(desktop_libraries[i]);
    for (size_t i = 0; i < RUNTIME_COUNT(xkb_assets); ++i)
        if (!valid_component(root, xkb_assets[i], RESOURCE, &status, crc ? &crc->assets[i] : NULL))
            return desktop_missing(xkb_assets[i]);
    char path[128], link[64];
    struct stat st;
    snprintf(path, sizeof(path), "%s/usr/share/X11", root);
    if (lstat(path, &st) || !valid_boot_directory_metadata(&st)) return desktop_missing(XKB_LINK);
    snprintf(path, sizeof(path), "%s/" XKB_LINK, root);
    const char target[] = XKB_TARGET;
    if (readlink(path, link, sizeof(link)) != sizeof(target) - 1 || memcmp(link, target, sizeof(target) - 1))
        return desktop_missing(XKB_LINK);
    if (!valid_component(root, GREETER_CONFIG, RESOURCE, &status, crc ? &crc->greeter : NULL)) return desktop_missing(GREETER_CONFIG);
    if (access("/tmp", W_OK | X_OK)) return desktop_missing("tmp");
    return true;
}

static bool core_ready(const char *root, const struct runtime_view *view, bool staged) {
    const uint32_t *crc = view->length >= sizeof(install_source_t) ? view->record.runtime.source.crc : NULL;
    identity_status_t status;
    if (!valid_component(root, NATIVE_LOADER, INTERPRETER, &status, NULL))
        return staged ? reject_boot(NATIVE_LOADER, identity_status_name(status)) : desktop_missing(NATIVE_LOADER);
    if (view->length == sizeof(view->record) && !memcmp(view->record.version, "SZDEP005", 8)) {
        char path[256];
        snprintf(path, sizeof(path), "%s/%s", root, NATIVE_LOADER);
        if (!loader_content_matches(path, view->record.loader_digest))
            return staged ? reject_boot(NATIVE_LOADER, "content digest mismatch") : desktop_missing(NATIVE_LOADER);
    }
    for (size_t i = 0; i < RUNTIME_COUNT(boot_programs); ++i) {
        if (!valid_component(root, boot_programs[i], i == 2 ? USER_PROGRAM : PROGRAM, &status, crc ? &crc[i] : NULL))
            return staged ? reject_boot(boot_programs[i], identity_status_name(status)) : desktop_missing(boot_programs[i]);
    }
    /* The installer library was not part of the legacy login runtime. */
    for (size_t i = 0; i < RUNTIME_COUNT(boot_libraries) - !crc; ++i) {
        if (!valid_component(root, boot_libraries[i], LIBRARY, &status,
                             crc ? &crc[RUNTIME_COUNT(boot_programs) + i] : NULL))
            return staged ? reject_boot(boot_libraries[i], identity_status_name(status)) : desktop_missing(boot_libraries[i]);
    }
    return true;
}

/* Even offline repair requires the binding. Only the executable and session
 * checks below may fail without invalidating a diagnostic inspection. */
static bool check_binding(struct boot_plan *p, bool initial, struct runtime_view *view) {
    char pin[65];
    if (!load_runtime("/newroot/" INSTALL_BINDING_PATH, &p->identity.volumes, view, pin) ||
        (!initial && strcmp(pin, p->runtime_pin))) return reject_boot(INSTALL_BINDING_PATH, "invalid or changed runtime identity");
    if (view->length && (!p->gpt_pinned || memcmp(view->record.runtime.source.boot.gpt, p->gpt, sizeof(p->gpt))))
        return reject_boot("GPT", "disk identity mismatch with installed boot binding");
    strcpy(p->runtime_pin, pin);
    return true;
}

static bool inspect_runtime(struct boot_plan *p, bool initial, const struct runtime_view *view) {
    bool probe_desktop = initial || p->login == LOGIN_DESKTOP;
    p->login = LOGIN_UNAVAILABLE;
    struct stat st;
    if (lstat("/newroot/bin", &st)) return reject_boot("/bin", strerror(errno));
    if (!valid_boot_directory_metadata(&st)) return reject_boot("/bin", "invalid metadata");
    if (lstat("/newroot/bin/init", &st)) return reject_boot("/bin/init", strerror(errno));
    if (!S_ISREG(st.st_mode) || !valid_init_metadata(st.st_uid, st.st_gid, st.st_mode, st.st_size))
        return reject_boot("/bin/init", "invalid metadata");
    if (access("/newroot/bin/init", X_OK)) return reject_boot("/bin/init", strerror(errno));
    if (!core_ready("/newroot", view, true)) return false;
    if (!initial && (p->init.st_ino != st.st_ino || p->init.st_size != st.st_size || p->init.st_mode != st.st_mode))
        return reject_boot("/bin/init", "changed during inspection");
    p->init = st;
    size_t count = sizeof(boot_mounts) / sizeof(boot_mounts[0]);
    for (size_t i = 0; i <= count; ++i) {
        char path[128];
        snprintf(path, sizeof(path), "/newroot/%s", i == count ? "rescue" : boot_mounts[i]);
        if (lstat(path, &st)) return reject_boot(path, strerror(errno));
        if (!S_ISDIR(st.st_mode)) return reject_boot(path, "invalid mount directory");
    }
    /* These live mounts move with PID 1; the staged mountpoints are empty. */
    if (check_run() || access("/run", W_OK | X_OK)) return reject_boot("/run", "unsafe or unwritable session directory");
    if (initial && !inspect_terminals()) return false;
    p->login = LOGIN_TEXT;
    bool desktop = view->length ? view->record.runtime.source.boot.profile == PROFILE_DESKTOP :
                   !lstat("/newroot/usr/bin/startx", &st);
    if (probe_desktop && !p->options.text && desktop && desktop_ready("/newroot", view)) p->login = LOGIN_DESKTOP;
    return true;
}

static bool check_volumes(struct boot_plan *p, bool initial) {
    struct root_device d = recheck_boot_devices(p->snapshot, p->options.partuuid, p->identity.home);
    if (!valid_devices(d)) return false;
    install_volumes_t actual = {0};
    identity_status_t status = boot_volume_uuid(d.path, actual.root);
    if (status != IDENTITY_VALID) return reject_boot("root Ext2 UUID", identity_status_name(status));
    if (*d.home_path) {
        status = boot_volume_uuid(d.home_path, actual.home);
        if (status != IDENTITY_VALID) return reject_boot("home Ext2 UUID", identity_status_name(status));
    }
    /* V1 and unmanaged roots still pin the UUID observed in this attempt. */
    if ((!initial && memcmp(&actual, &p->volumes, sizeof(actual))) ||
        (memcmp(p->identity.volumes.root, (uint8_t[16]){0}, 16) &&
         memcmp(&actual, &p->identity.volumes, sizeof(actual))))
        return reject_boot("Ext2 UUID", "root or home identity mismatch");
    p->devices = d;
    p->volumes = actual;
    return !p->options.require_commit || check_transaction(p);
}

/* Use the validated post-replay image rather than a possibly half-published
 * passwd file. UID < 1000 cannot authenticate through /bin/login. */
static bool inspect_shells(const char *root, char *records) {
    bool found = false;
    char *row;
    while ((row = strsep(&records, "\n"))) {
        if (!*row) continue;
        char *name = strsep(&row, ":");
        strsep(&row, ":");
        char *uid = strsep(&row, ":");
        unsigned id;
        if (!uid || !strcmp(uid, "0")) continue;
        if (!account_number(uid, &id)) return reject_boot("/etc/passwd", "invalid UID");
        if (id < 1000) continue;
        for (int i = 0; i < 3 && row; ++i) strsep(&row, ":");
        if (!row || *row != '/' || !row[1] || strchr(row, ':') || strstr(row, "/../") || strstr(row, "//"))
            return reject_boot(name, "invalid login shell");
        identity_status_t status;
        if (!valid_component(root, row + 1, USER_PROGRAM, &status, NULL)) return reject_boot(row, "unusable account shell");
        found = true;
    }
    return found || reject_boot("/etc/passwd", "no interactive accounts");
}

/* Unmanaged images preserve the skeleton's host group-write bit (root:root). */
static bool legacy_metadata(const struct stat *st) {
    return S_ISREG(st->st_mode) && !st->st_uid && !st->st_gid && !(st->st_mode & 0002);
}

static bool inspect_accounts(struct boot_plan *p, bool initial, bool diagnostic) {
    install_accounts_t db;
    if (!p->options.require_commit) {
        size_t n;
        if (read_identity("/newroot/etc/passwd", db.records[0], sizeof(db.records[0]), legacy_metadata, &n) != IDENTITY_VALID ||
            memchr(db.records[0], 0, n)) return reject_boot("/etc/passwd", "unusable legacy account records");
        const char *files[] = {"etc/shadow", "etc/group", "etc/sudoers"};
        identity_status_t status;
        for (size_t i = 0; i < RUNTIME_COUNT(files); ++i)
            if (!valid_component("/newroot", files[i], RESOURCE, &status, NULL)) return reject_boot(files[i], "login data unavailable");
        db.records[0][n] = 0;
        return inspect_shells("/newroot", db.records[0]);
    }
    unsigned char journal[32];
    account_state_t state = account_inspect("/newroot", &db, journal);
    if (state == ACCOUNT_IO || (!diagnostic && state != ACCOUNT_READY && state != ACCOUNT_REDO && state != ACCOUNT_HOME_PENDING))
        return reject_boot("accounts", account_diagnostic(state));
    if ((state == ACCOUNT_READY || state == ACCOUNT_REDO || state == ACCOUNT_HOME_PENDING) &&
        !inspect_shells("/newroot", db.records[0])) {
        p->login = LOGIN_UNAVAILABLE;
        if (!diagnostic) return false;
    }
    if (diagnostic) {
        unsigned char digest[32];
        bool valid = account_backup_inspect("/newroot", digest);
        if (!initial && (valid != p->backup_valid || (valid && memcmp(digest, p->backup, sizeof(digest)))))
            return reject_boot("accounts", "backup changed since inspection");
        p->backup_valid = valid;
        if (valid) memcpy(p->backup, digest, sizeof(digest));
    }
    if (!initial && (p->accounts != state || memcmp(journal, p->journal, sizeof(journal))))
        return reject_boot("accounts", "journal changed");
    p->accounts = state;
    memcpy(p->journal, journal, sizeof(journal));
    return true;
}

static bool inspect_boot(struct boot_plan *p, bool diagnostic) {
    fprintf(stderr, "[BOOT] Inspecting root PARTUUID=%s\n", p->options.partuuid);
    p->devices = find_root_device(p->options.partuuid, &p->snapshot);
    if (!valid_devices(p->devices)) return false;
    if (p->options.require_commit) {
        if (!p->devices.healthy_gpt) return reject_boot("GPT", "installed root requires a healthy GPT");
        if (!check_transaction(p)) return false;
    }
    unsigned flags = MS_RDONLY | (p->options.readonly ? 0 : SZPONT_MS_BOOT_STAGE);
    if (mount(p->devices.path, "/newroot", "ext2", flags, NULL)) return reject_boot("mount root", strerror(errno));
    p->root_mounted = true;
    struct runtime_view view = {0};
    if (!check_identity(p, true) || !check_volumes(p, true) || !check_binding(p, true, &view)) return false;
    /* Offline account repair runs entirely from initramfs. Runtime damage
     * blocks handoff, but must not prevent diagnosis or recovery. */
    if (!inspect_runtime(p, true, &view) && !diagnostic) return false;
    if (*p->identity.home) {
        struct stat st;
        if (lstat("/newroot/home", &st)) return reject_boot("/home", strerror(errno));
        if (!valid_boot_directory_metadata(&st)) return reject_boot("/home", "invalid mount directory");
        if (mount(p->devices.home_path, "/newroot/home", "ext2", flags, NULL)) return reject_boot("mount home", strerror(errno));
        p->home_mounted = true;
    }
    if (!inspect_accounts(p, true, diagnostic)) return false;
    if (p->accounts == ACCOUNT_INVALID || p->accounts == ACCOUNT_BAD_JOURNAL) p->login = LOGIN_UNAVAILABLE;
    fprintf(stderr, "[BOOT] Login: %s\n", p->login == LOGIN_DESKTOP ? "desktop and terminal ready" :
            p->login == LOGIN_TEXT ? "authenticated text console" : "unavailable");
    fprintf(stderr, "[BOOT] %s root=%s home=%s; %s\n", p->options.require_commit ? "committed" : "unmanaged",
            p->devices.path, p->home_mounted ? p->devices.home_path : "on root",
            p->options.require_commit ? account_diagnostic(p->accounts) : "legacy account policy");
    if (diagnostic && p->options.require_commit)
        fprintf(stderr, "[BOOT] Account backup: %s\n", p->backup_valid ? "verified" : "missing, invalid or incompatible with /home");
    p->inspected = true;
    return true;
}

static bool current_plan(struct boot_plan *p) {
    struct runtime_view view = {0};
    return check_identity(p, false) && check_binding(p, false, &view) && inspect_runtime(p, false, &view) &&
           inspect_accounts(p, false, false) && check_volumes(p, false);
}

static bool enable_writes(struct boot_plan *p, bool home) {
    if (mount(NULL, "/newroot", NULL, MS_REMOUNT, NULL)) return reject_boot("enable root writes", strerror(errno));
    if (home && p->home_mounted) {
        struct runtime_view view = {0};
        if (!check_identity(p, false) || !check_binding(p, false, &view) || !check_volumes(p, false)) return false;
        if (mount(NULL, "/newroot/home", NULL, MS_REMOUNT, NULL)) return reject_boot("enable home writes", strerror(errno));
    }
    return true;
}

static bool prepare_boot(struct boot_plan *p) {
    if (!current_plan(p)) return false;
    if (p->options.readonly)
        return p->accounts == ACCOUNT_READY || reject_boot("accounts", "replay requires writable root");
    if (!enable_writes(p, true)) return false;
    if (p->accounts != ACCOUNT_READY) {
        if (!current_plan(p)) return false;
        account_state_t state = account_replay("/newroot");
        if (state != ACCOUNT_READY) return reject_boot("account replay", account_diagnostic(state));
        p->accounts = ACCOUNT_READY;
        memset(p->journal, 0, sizeof(p->journal));
    }
    return current_plan(p);
}

static bool current_repair(struct boot_plan *p) {
    struct runtime_view view = {0};
    return check_identity(p, false) && check_binding(p, false, &view) &&
           inspect_accounts(p, false, true) && check_volumes(p, false);
}

static bool repair_accounts(struct boot_plan *p, bool restore) {
    if (!p->options.require_commit || p->options.readonly || !p->devices.healthy_gpt ||
        !memcmp(p->identity.volumes.root, (uint8_t[16]){0}, 16))
        return reject_boot("repair", "requires a writable, UUID-bound committed installation");
    if (p->accounts == ACCOUNT_READY) return true;
    if (restore) {
        if (p->accounts != ACCOUNT_BAD_JOURNAL && p->accounts != ACCOUNT_INVALID)
            return reject_boot("restore", "use replay for a pending transaction");
        if (!p->backup_valid) return reject_boot("restore", "no trusted account backup");
    } else if (p->accounts != ACCOUNT_REDO && p->accounts != ACCOUNT_HOME_PENDING)
        return reject_boot("replay", "no verified journal; check backup before restore");
    bool home = p->accounts == ACCOUNT_HOME_PENDING || (restore && !account_policy_valid("/newroot"));
    if (!current_repair(p) || !enable_writes(p, home) || !current_repair(p)) return false;
    account_state_t state = restore ? account_restore_offline("/newroot", p->backup) : account_replay("/newroot");
    if (state != ACCOUNT_READY) return reject_boot("account recovery", account_diagnostic(state));
    fputs("[BOOT] Accounts recovered; rechecking installation before retry.\n", stderr);
    return true;
}

static enum transition commit_boot(struct boot_plan *p, char *argv[]) {
    if (p->login == LOGIN_UNAVAILABLE) return RESTORED;
    enum transition result = switch_boot_root("/newroot", "/newroot/rescue");
    if (result != SWITCHED) return result;
    printf("[BOOT] Starting /bin/init from %s as PID 1\n", p->devices.path);
    char runtime[96], partition[64];
    snprintf(runtime, sizeof(runtime), "SZPONT_RUNTIME=%s", p->runtime_pin);
    snprintf(partition, sizeof(partition), "SZPONT_PARTUUID=%s", p->options.partuuid);
    char *env[] = {"PATH=/bin:/usr/bin:/usr/tbin:/usr/sbin", "HOME=/root", "USER=root", "TERM=xterm-256color",
                   runtime, partition, p->options.text ? "SZPONT_FORCE_TEXT=1" : "SZPONT_FORCE_TEXT=0",
                   p->options.require_commit ? "SZPONT_DISK_ROOT=1" : "SZPONT_DISK_ROOT=legacy",
                   p->login == LOGIN_DESKTOP ? "SZPONT_BOOT_LOGIN=desktop" : "SZPONT_BOOT_LOGIN=text", NULL};
    /* Older installed init understands the text argument but not the environment key. */
    char *text_args[] = {"/bin/init", "text", NULL};
    execve("/bin/init", p->login == LOGIN_TEXT ? text_args : argv, env);
    perror("[BOOT] execve /bin/init; restoring rescue");
    /* /rescue/newroot is the original mount directory in the initramfs. */
    if (p->home_mounted) {
        if (umount("/home")) { perror("[BOOT] Cannot unmount /home"); return BROKEN; }
        p->home_mounted = false;
    }
    return switch_boot_root("/rescue", "/rescue/newroot") == SWITCHED ? RESTORED : BROKEN;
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

/* Before runcom the shell and its descendants are the only user processes.
 * Reap adopted daemons too, including children which changed session. */
static bool drain_rescue(void) {
    for (unsigned attempt = 0; attempt < 60; ++attempt) {
        int status;
        pid_t pid;
        do pid = waitpid(-1, &status, WNOHANG); while (pid > 0 || (pid < 0 && errno == EINTR));
        if (pid < 0) return errno == ECHILD;
        kill(-1, attempt < 10 ? SIGTERM : SIGKILL);
        usleep(50000);
    }
    return false;
}

/* Rescue may have mounted a repair target outside /newroot. Nothing may
 * survive into the next inspection, even under a moving mount like /tmp. */
static bool unmount_secondary_filesystems(void) {
    for (;;) {
        FILE *table = setmntent("/proc/mounts", "r");
        if (!table) return false;
        char target[128] = "";
        struct mntent *entry;
        while ((entry = getmntent(table))) {
            if (strcmp(entry->mnt_type, "ext2") || !strcmp(entry->mnt_dir, "/")) continue;
            if (strlen(entry->mnt_dir) >= sizeof(target)) { endmntent(table); return false; }
            if (strlen(entry->mnt_dir) > strlen(target)) strcpy(target, entry->mnt_dir);
        }
        bool error = ferror(table);
        endmntent(table);
        if (error) return false;
        if (!*target) return true;
        if (umount(target)) { perror(target); return false; }
    }
}

static void rescue_shell(void) {
    struct termios saved;
    bool restore = !tcgetattr(0, &saved);
    pid_t pid = fork();
    if (!pid) {
        if (setsid() < 0 || ioctl(0, TIOCSCTTY, NULL) || tcsetpgrp(0, getpgrp())) _exit(126);
        char *args[] = {PATH_BSHELL, NULL};
        char *env[] = {"PATH=/bin:/usr/bin:/usr/tbin:/sbin:/usr/sbin", "HOME=/root", "USER=root",
                       "SHELL=/bin/sh", "TERM=xterm-256color", NULL};
        execve(args[0], args, env);
        perror("[BOOT] rescue shell");
        _exit(127);
    }
    if (pid < 0) { perror("[BOOT] fork rescue shell"); return; }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    if (!drain_rescue()) fputs("[BOOT] Rescue children still active\n", stderr);
    tcsetpgrp(0, getpgrp());
    if (restore) tcsetattr(0, TCSAFLUSH, &saved);
    ioctl(0, KDSETMODE, (void *)KD_TEXT);
    ioctl(0, KDSKBMODE, (void *)K_XLATE);
}

enum boot_phase { INSPECT, PREPARE, COMMIT, ROLLBACK, RESCUE, EMERGENCY };
enum boot_action { AUTO_BOOT, CHECK, REPLAY, RESTORE, RETRY };

static void attach_boot_console(void) {
    /* Keep the console descriptors across moves, including failed rollback. */
    int fd = open(PATH_CONSOLE, O_RDWR | O_NOCTTY);
    if (fd >= 0) {
        for (int i = 0; i < 3; ++i) if (i != fd) dup2(fd, i);
        if (fd > 2) close(fd);
    }
}

static enum boot_phase rescue_prompt(bool emergency, enum boot_action *action) {
    if (!emergency) fputs("[BOOT] check: inspect disk and accounts (read only); replay: finish verified journal;\n"
                          "[BOOT] restore: recover damaged accounts from backup; retry: boot installed system.\n", stderr);
    for (;;) {
        fputs(emergency ? "emergency [reboot/poweroff]> " : "rescue [check/replay/restore/retry/shell/reboot/poweroff]> ", stderr);
        fflush(stderr);
        char command[32];
        if (!fgets(command, sizeof(command), stdin)) { clearerr(stdin); sleep(1); continue; }
        command[strcspn(command, "\r\n")] = 0;
        if (!strcmp(command, "reboot") || !strcmp(command, "poweroff")) {
            if (drain_rescue()) unmount_secondary_filesystems();
            struct statfs fs;
            if (!statfs("/", &fs) && fs.f_type == 0xef53 && mount(NULL, "/", NULL, MS_REMOUNT | MS_RDONLY, NULL))
                perror("[BOOT] Cannot freeze root");
            sync();
            reboot(!strcmp(command, "reboot") ? RB_AUTOBOOT : RB_POWER_OFF);
            perror("[BOOT] reboot");
        } else if (!emergency && !strcmp(command, "shell")) {
            rescue_shell();
        } else if (!emergency) {
            if (!strcmp(command, "check") || !strcmp(command, "accounts") || !strcmp(command, "inspect")) *action = CHECK;
            else if (!strcmp(command, "replay")) *action = REPLAY;
            else if (!strcmp(command, "restore")) *action = RESTORE;
            else if (!strcmp(command, "retry")) *action = RETRY;
            else continue;
            if (!drain_rescue() || !unmount_secondary_filesystems()) {
                fputs("[BOOT] Cannot release rescue processes or mounts\n", stderr);
                return EMERGENCY;
            }
            return INSPECT;
        }
    }
}

static void boot_system_root(char *argv[]) {
    struct statfs fs;
    struct boot_plan plan = {0};
    enum boot_phase phase = INSPECT;
    enum boot_action action = AUTO_BOOT;
    bool recheck = false;
    /* The exec'd PID 1 must never reinterpret a failed installed account
     * check as permission to start an initramfs shell from the disk. */
    const char *handoff = getenv("SZPONT_DISK_ROOT");
    if (handoff || (!statfs("/", &fs) && fs.f_type == 0xef53)) {
        if (handoff && !strcmp(handoff, "legacy")) { policy = POLICY_INSTALLED; return; }
        install_accounts_t db;
        account_state_t state = account_inspect("", &db, NULL);
        if (state == ACCOUNT_READY) { policy = POLICY_INSTALLED; return; }
        reject_boot("active root accounts", account_diagnostic(state));
        phase = EMERGENCY;
    }
    attach_boot_console();
    for (;;) {
        switch (phase) {
        case INSPECT: {
            char line[BOOT_CMDLINE_LIMIT + 2];
            struct boot_plan previous = plan;
            plan = (struct boot_plan){0};
            phase = RESCUE;
            /* Keep the inventory across the prompt, never the mounts. Reject
             * a replacement disk even if it presents the same PARTUUID. */
            bool pinned = previous.inspected && action != CHECK;
            bool unchanged = !pinned || check_volumes(&previous, false);
            free_inventory(previous.snapshot);
            if (!unchanged) break;
            if (!read_boot_cmdline(line)) { reject_boot("/proc/cmdline", "incomplete read"); break; }
            plan.source = parse_boot_options(line, &plan.options);
            if (plan.source == BOOT_LIVE) { policy = POLICY_LIVE; return; }
            if (plan.source == BOOT_RESCUE) {
                fputs("[BOOT] Rescue without a unique committed root target; disk operations disabled\n", stderr);
                break;
            }
            if (plan.source == BOOT_INVALID) { reject_boot("cmdline", "invalid root boot options"); break; }
            if (plan.options.rescue && action == AUTO_BOOT) action = CHECK;
            bool repair = action == REPLAY || action == RESTORE;
            phase = ROLLBACK;
            if (!inspect_boot(&plan, repair || action == CHECK)) break;
            if (pinned && (strcmp(previous.options.partuuid, plan.options.partuuid) ||
                           memcmp(previous.gpt, plan.gpt, sizeof(plan.gpt)) ||
                           strcmp(previous.identity.home, plan.identity.home) ||
                           memcmp(&previous.volumes, &plan.volumes, sizeof(plan.volumes)) ||
                           strcmp(previous.runtime_pin, plan.runtime_pin) || previous.accounts != plan.accounts || memcmp(previous.journal, plan.journal, 32) ||
                           (repair && previous.backup_valid && (!plan.backup_valid || memcmp(previous.backup, plan.backup, 32))))) {
                reject_boot("rescue", "target or accounts changed; run check again");
                plan.inspected = false;
                break;
            }
            if (repair) recheck = repair_accounts(&plan, action == RESTORE);
            else if (action != CHECK) phase = PREPARE;
            break;
        }
        case PREPARE:
            phase = prepare_boot(&plan) ? COMMIT : ROLLBACK;
            break;
        case COMMIT:
            phase = commit_boot(&plan, argv) == BROKEN ? EMERGENCY : ROLLBACK;
            break;
        case ROLLBACK:
            if ((plan.home_mounted && umount("/newroot/home")) || (plan.root_mounted && umount("/newroot"))) {
                perror("[BOOT] Cannot unwind boot mounts");
                phase = EMERGENCY;
            } else if (recheck) {
                recheck = false;
                action = CHECK;
                phase = INSPECT;
            } else phase = RESCUE;
            break;
        case RESCUE:
        case EMERGENCY:
            if (phase == EMERGENCY) fputs("[BOOT] Unsafe namespace; services and shell disabled\n", stderr);
            phase = rescue_prompt(phase == EMERGENCY, &action);
            break;
        }
    }
}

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
    unsigned desktop_failures;
    bool is_desktop, running_desktop, shadow_recovery;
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
    if (sig != SIGCHLD) g_requested_signal = sig;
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

static bool retry_desktop_ready(void);

static pid_t start_session(session_t *sp) {
    if (sp->phase != SESSION_READY || !(sp->flags & SE_ON) || sp->retry_at > session_time()) return 0;
    if (sp->is_desktop && policy == POLICY_INSTALLED && !retry_desktop_ready()) {
        sp->is_desktop = false;
        sp->resume = 0;
    }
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
            NULL, NULL, NULL, NULL, NULL, NULL
        };
        size_t next = sizeof(envp) / sizeof(envp[0]) - 6;
        if (sp->runtime.inode) {
            envp[next++] = runtime_env;
            envp[next++] = inode_env;
        }
        if (policy == POLICY_LIVE) envp[next++] = "SZPONT_LIVE=1";
        if (sp->is_desktop && sp->shadow_recovery) envp[next++] = "XORG_SW=1";
        if (sp->is_desktop && sp->resume) {
            if (sp->resume == INSTALL_SESSION_START && policy == POLICY_LIVE)
                envp[next++] = SESSION_RESUME "=install";
            else if (sp->resume == SESSION_CONFIRM_RESTART) envp[next++] = SESSION_RESUME "=restart";
            else if (sp->resume == SESSION_CONFIRM_POWER_OFF) envp[next++] = SESSION_RESUME "=poweroff";
            else envp[next++] = SESSION_RESUME "=login";
        }

        const char *cmd_to_run = session_command(sp);
        if (policy == POLICY_INSTALLED || sp->is_desktop) {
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

static bool load_ttys(const char *path, session_t **list, bool installed, bool separate) {
    struct stat st;
    FILE *f = NULL;
    if (!installed || (!lstat(path, &st) && S_ISREG(st.st_mode) && !st.st_uid &&
                       !(st.st_mode & 0002) && st.st_size > 0 && st.st_size <= 65536))
        f = fopen(path, "r");
    if (!f && *list && !installed) return true;
    for (session_t *s = *list; s; s = s->next) {
        if (s->is_desktop || !strcmp(s->device, "serial")) separate = true;
        s->flags = SE_OFF;
    }
    char line[256];
    while (f && fgets(line, sizeof(line), f)) {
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

        /* Only these devices have independent line disciplines. Never open
         * an arbitrary path from the installed configuration as PID 1. */
        if (installed && strcmp(dev, "console") && strcmp(dev, "serial")) continue;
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

        session_t *s = *list;
        while (s && strcmp(s->device, dev)) s = s->next;
        if (!s) {
            s = calloc(1, sizeof(*s));
            if (!s) break;
            strcpy(s->device, dev);
            s->next = *list;
            *list = s;
        }
        strncpy(s->command, cmd, sizeof(s->command) - 1);
        strncpy(s->type, type[0] ? type : "xterm-256color", sizeof(s->type) - 1);
        s->flags = flags;
    }
    if (f) fclose(f);
    if (!installed && *list) return true;
    const char *devices[] = {"console", "serial"};
    for (unsigned i = 0; i < (separate ? 2U : 1U); ++i) {
        session_t *s = *list;
        while (s && strcmp(s->device, devices[i])) s = s->next;
        if (s && (s->flags & SE_ON)) continue;
        if (!s) {
            s = calloc(1, sizeof(*s));
            if (!s) return false;
            strcpy(s->device, devices[i]);
            s->next = *list;
            *list = s;
        }
        fprintf(stderr, "[INIT] %s: no usable %s entry; using %s\n", path, devices[i],
                installed ? "/bin/login" : PATH_BSHELL);
        strcpy(s->command, PATH_BSHELL);
        strcpy(s->type, i ? "vt100" : "xterm-256color");
        s->flags = SE_ON | SE_SECURE | (i ? SE_IFEXISTS : 0);
    }
    return true;
}

static bool inspect_terminals(void) {
    session_t *list = NULL;
    bool ok = load_ttys("/newroot/etc/ttys", &list, true, true);
    while (list) {
        session_t *next = list->next;
        free(list);
        list = next;
    }
    if (!ok) return reject_boot(PATH_TTYS, "cannot prepare login terminals");
    int fd = open(PATH_CONSOLE, O_RDWR | O_NOCTTY);
    struct termios tty;
    if (fd < 0) return reject_boot(PATH_CONSOLE, strerror(errno));
    ok = !tcgetattr(fd, &tty);
    if (close(fd) || !ok) return reject_boot(PATH_CONSOLE, "terminal controls unavailable");
    session_parent_t probe = {0};
    int rc = create_session_parent(&probe);
    if ((probe.inode && cleanup_batch(&probe, true, false)) || rc)
        return reject_boot("/run", "cannot create and remove private login directory");
    return true;
}

static void parse_ttys(void) {
    bool installed = policy == POLICY_INSTALLED;
    bool separate = installed || (g_boot_desktop && access(PATH_STARTX, X_OK) == 0);
    if (!load_ttys(PATH_TTYS, &g_sessions, installed, separate)) perror("[INIT] terminal configuration");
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

static bool retry_desktop_ready(void) {
    if (policy != POLICY_INSTALLED) return policy == POLICY_LIVE && access(PATH_STARTX, X_OK) == 0;
    const char *forced = getenv("SZPONT_FORCE_TEXT"), *approved = getenv("SZPONT_RUNTIME");
    const char *handoff = getenv("SZPONT_DISK_ROOT"), *uuid = getenv("SZPONT_PARTUUID");
    if (!forced || strcmp(forced, "0") || !approved || !handoff || !uuid) return false;
    install_identity_t id = {0};
    if (strcmp(handoff, "legacy")) {
        id = check_install_identity("", uuid, IDENTITY_BOOT);
        if (id.etc != IDENTITY_VALID || id.commit != IDENTITY_VALID || id.fstab != IDENTITY_VALID)
            return desktop_missing(INSTALL_COMMIT_PATH);
        install_accounts_t db;
        if (account_inspect("", &db, NULL) != ACCOUNT_READY || !inspect_shells("", db.records[0]))
            return desktop_missing("etc/passwd");
    }
    struct stat st;
    if (!lstat("/" INSTALL_RUNTIME_PENDING, &st) || errno != ENOENT ||
        !lstat("/" INSTALL_COMMIT_PATH ".pending", &st) || errno != ENOENT) return desktop_missing(INSTALL_BINDING_PATH);
    struct runtime_view view = {0};
    char pin[65];
    if (!load_runtime("/" INSTALL_BINDING_PATH, &id.volumes, &view, pin) || strcmp(pin, approved))
        return desktop_missing(INSTALL_BINDING_PATH);
    if (check_run() || access("/run", W_OK | X_OK)) return desktop_missing("run");
    return core_ready("", &view, false) && desktop_ready("", &view);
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
                if (con && !con->is_desktop && retry_desktop_ready()) {
                    printf(COLOR_CYAN "[INIT] Switching session on console to graphical desktop (Runlevel 5)..." COLOR_RESET "\n");
                    con->is_desktop = true;
                    con->shadow_recovery = false;
                    con->desktop_failures = con->respawn_count = con->resume = 0;
                    con->retry_at = 0;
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
                    con->shadow_recovery = false;
                    con->resume = con->respawn_count = 0;
                    con->retry_at = 0;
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
        /* A requested runlevel change is not a failed start. The new command
         * cannot run until the old scope and private Xauthority are gone. */
        if (sp->running_desktop != sp->is_desktop) continue;
        if (sp->running_desktop) {
            int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
            if (code == SESSION_ROTATE || code == INSTALL_SESSION_START || session_power_request(code) || !code) {
                sp->shadow_recovery = false;
                sp->desktop_failures = sp->respawn_count = 0;
                sp->resume = code;
                if (!code) {
                    sp->is_desktop = false;
                    printf("[INIT] Graphical session ended. Returning to %s on %s.\n", session_command(sp), sp->device);
                }
                continue;
            }
            if (policy == POLICY_INSTALLED || policy == POLICY_LIVE) {
                if (code == SESSION_ACCEL_LOST && !sp->shadow_recovery) {
                    /* Queue only: finish_session must revoke the old scope and
                     * remove its runtime before start_session can run again. */
                    sp->shadow_recovery = true;
                    sp->resume = SESSION_ROTATE;
                    fprintf(stderr, "[INIT] Accelerated Xorg lost; restarting sign-in once with ShadowFB after cleanup.\n");
                    continue;
                }
                fprintf(stderr, "[INIT] startx failed (status %d, attempt %u/3)\n", status, ++sp->desktop_failures);
                if (code == SESSION_DISPLAY_UNSAFE || code == SESSION_SHADOW_LOST ||
                    sp->shadow_recovery || sp->desktop_failures >= 3) {
                    sp->is_desktop = false;
                    sp->shadow_recovery = false;
                    sp->resume = 0;
                    fprintf(stderr, "[INIT] Draining graphical session before %s on console; retry with init 5\n",
                            session_command(sp));
                } else sp->retry_at = now + 1;
                continue;
            }
        }
        if (now - sp->started < GETTY_SPACING) ++sp->respawn_count;
        else sp->respawn_count = 0;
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
    if (!unmount_secondary_filesystems()) {
        fputs("[INIT] Could not cleanly unmount filesystem; shutdown cancelled\n", stderr);
        return shutdown_cancelled();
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

    const char *decision = getenv("SZPONT_BOOT_LOGIN");
    if (policy == POLICY_INSTALLED && decision && strcmp(decision, "desktop")) g_boot_desktop = false;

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
