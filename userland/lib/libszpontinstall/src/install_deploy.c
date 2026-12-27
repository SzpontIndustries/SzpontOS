#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <SzpontInstall/install_engine.h>
#include <SzpontInstall/install_record.h>
#include "install_reinstall.h"
#include "install_fresh.h"
#include <SzpontAccounts/account_store.h>
#include <SzpontInstall/install_identity.h>
#include <SzpontInstall/install_library.h>
#include <SzpontInstall/install_runtime.h>
#include <SzpontInstall/install_crc32.h>
#include <crypt.h>
#include <SzpontSession/zone_catalog.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/szpont_block.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statfs.h>
#include <unistd.h>

#ifndef TARGET
#define TARGET "/install"
#endif
#ifndef LIVE_ROOT
#define LIVE_ROOT ""
#endif
#define MANIFEST "etc/szpontinstall.manifest"
#define BOOT_BINDING INSTALL_BINDING_PATH
#define REPAIR_DIR TARGET_FILE("/" INSTALL_RUNTIME_PENDING)
#define REPAIR_TEMP TARGET_FILE("/" INSTALL_RUNTIME_PENDING "/replacement")
#define PENDING_COMMIT INSTALL_COMMIT_PATH ".pending"
#define CLI_MANIFEST LIVE_ROOT "/szpontinstall/cli.manifest"
#define FSTAB INSTALL_FSTAB_PATH
/* A recovery worker can follow a killed installer whose private mounts
 * were drained by the kernel but whose empty /install directory remains.
 * Use a new, exclusively created directory with the same path budget. */
static char target_dir[sizeof(TARGET)] = TARGET;

void install_recovery_worker_target(void) {
    snprintf(target_dir, sizeof(target_dir), "/r%06x", (unsigned)getpid() & 0xffffff);
}

static const char *target_file(char *out, size_t size, const char *suffix) {
    snprintf(out, size, "%s%s", target_dir, suffix);
    return out;
}

#define TARGET_FILE(suffix) target_file((char[sizeof(TARGET suffix)]){0}, sizeof(TARGET suffix), suffix)
#define HOME_TARGET TARGET_FILE("/home")

/* Little-endian USTAR metadata from scripts/make_initramfs.py. */
typedef struct {
    uint32_t size, crc;
    uint16_t mode, uid, gid;
    char kind, path[256], link[104], reserved;
} entry_t;
_Static_assert(sizeof(entry_t) == 376, "deployment record layout");

struct install_manifest {
    unsigned count;
    uint64_t bytes;
    uint32_t boot_crc[7];
    unsigned runtime_count;
    install_profile_t profile;
    desktop_crc_t desktop;
    uint16_t runtime[RUNTIME_MANIFEST_MAX];
    entry_t entries[];
};

bool install_manifest_identity(const install_manifest_t *m, uint8_t digest[32]) {
    return m && !blake2b256(digest, m->entries, m->count * sizeof(entry_t));
}

static int fail(const char *what, const char *path) {
    fprintf(stderr, "szpontinstall: %s: %s\n", path, what);
    return -1;
}

enum { DEPLOY_IO = -2 };

static int io_failure(const char *what, const char *path) {
    fprintf(stderr, "szpontinstall: %s: %s: %s\n", path, what, strerror(errno));
    return DEPLOY_IO;
}

static bool read_exact(int fd, void *data, size_t size) {
    uint8_t *p = data;
    while (size) {
        ssize_t n = read(fd, p, size);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        size -= n;
        p += n;
    }
    return true;
}

static const entry_t *lookup(const install_manifest_t *m, unsigned end, const char *path) {
    unsigned start = 0;
    while (start < end) {
        unsigned mid = start + (end - start) / 2;
        int cmp = strcmp(m->entries[mid].path, path);
        if (!cmp) return &m->entries[mid];
        if (cmp < 0) start = mid + 1;
        else end = mid;
    }
    return NULL;
}

static const char *const runtime[] = {"dev", "proc", "sys", "tmp", "run", "rescue", "mnt", "var/run"};
static const char *const volatile_prefix[] = {"var/lib/xkb/", "var/log/"};
enum { GENERATED_ID = 32768, LOCALTIME_ID = GENERATED_ID + RUNTIME_XORG_COUNT, LOCALTIME_SETTING = FIRST_XORG - 1 };

static bool canonical_field(const char *field, size_t size) {
    bool terminated = false;
    for (size_t i = 0; i < size; i++) {
        if (!field[i]) terminated = true;
        else if (terminated) return false;
    }
    return terminated;
}

/* Strict ordering and an earlier directory record for every parent ensure
 * no destination ever traverses a manifest link. Replay checks parents first. */
static bool valid_entry(const install_manifest_t *m, unsigned i) {
    const entry_t *e = &m->entries[i];
    if (!canonical_field(e->path, sizeof(e->path)) || !canonical_field(e->link, sizeof(e->link)) ||
        e->reserved || e->mode > 07777 || !e->path[0] ||
        e->path[0] == '/' || strlen(e->path) + sizeof(TARGET "/") > 256 ||
        (i && strcmp(e[-1].path, e->path) >= 0)) return false;
    if (e->kind != 'd' && e->kind != 'f' && e->kind != 'l') return false;
    for (unsigned j = 0; j < SETTING_COUNT; ++j) if (!strcmp(e->path, settings[j])) return false;
    if (install_account_path(e->path) || !strcmp(e->path, FSTAB) || !strcmp(e->path, INSTALL_COMMIT_PATH) ||
        !strcmp(e->path, BOOT_BINDING) || !strcmp(e->path, INSTALL_RUNTIME_PENDING) ||
        !strcmp(e->path, PENDING_COMMIT) || !strcmp(e->path, MANIFEST)) return false;
    if ((e->kind == 'l') != !!e->link[0] || (e->kind != 'f' && (e->size || e->crc))) return false;
    for (unsigned j = 0; j < sizeof(runtime) / sizeof(*runtime); j++) {
        size_t n = strlen(runtime[j]);
        if (!strncmp(e->path, runtime[j], n) && (e->path[n] == '/' || (!e->path[n] && e->kind != 'd')))
            return false;
    }
    for (unsigned j = 0; j < sizeof(volatile_prefix) / sizeof(*volatile_prefix); j++)
        if (!strncmp(e->path, volatile_prefix[j], strlen(volatile_prefix[j]))) return false;
    /* /install occupies one of the VFS's 64 path components. */
    unsigned depth = 1;
    for (const char *p = e->path; *p; p++)
        if (*p == '/' && ++depth > 63) return false;
    char parent[256];
    strcpy(parent, e->path);
    char *leaf = strrchr(parent, '/');
    if (leaf) {
        *leaf++ = 0;
        const entry_t *dir = lookup(m, i, parent);
        if (!dir || dir->kind != 'd') return false;
    } else leaf = parent;
    return *leaf && strlen(leaf) < 128 && strcmp(leaf, ".") && strcmp(leaf, "..");
}

static int check_entry(const entry_t *e, const char *path, bool installed) {
    struct stat st;
    if (lstat(path, &st)) {
        bool missing = errno == ENOENT;
        io_failure("cannot inspect entry", path);
        return missing ? -1 : DEPLOY_IO;
    }
    if (e->kind == 'l') {
        /* USTAR hard links are also deployed as Ext2 symlinks (0777). */
        if (installed && ((st.st_mode & 07777) != 0777 || st.st_uid != e->uid || st.st_gid != e->gid))
            return fail("symlink metadata verification failed", path);
        char link[104];
        ssize_t len = readlink(path, link, sizeof(link));
        if (S_ISLNK(st.st_mode) && len < 0) return io_failure("symlink verification failed", path);
        if (!S_ISLNK(st.st_mode) || len != (ssize_t)strlen(e->link) || memcmp(link, e->link, len))
            return fail("symlink verification failed", path);
        return 0;
    }
    if (e->kind == 'd' ? !S_ISDIR(st.st_mode) : !S_ISREG(st.st_mode) || st.st_size != e->size)
        return fail("type or size differs from manifest", path);
    if (installed && ((st.st_mode & 07777) != e->mode || st.st_uid != e->uid || st.st_gid != e->gid))
        return fail("mode or owner verification failed", path);
    return 0;
}

static int stream(const entry_t *e, const char *path, const char *output);
static int read_setting(const char *path, char *data);

static bool runtime_entry(const install_manifest_t *m, unsigned index) {
    for (unsigned i = 0; i < m->runtime_count; ++i) if (m->runtime[i] == index) return true;
    return false;
}

static bool register_runtime(install_manifest_t *m, const entry_t *e) {
    unsigned index = e - m->entries;
    if (runtime_entry(m, index)) return true;
    if (m->runtime_count == RUNTIME_COUNT(m->runtime) || e->uid || e->gid ||
        (e->kind != 'l' && (e->kind != 'f' || !e->size || (e->mode & 06022)))) return false;
    m->runtime[m->runtime_count++] = index;
    return true;
}

static int validate_library(install_manifest_t *m, const char *library, uint32_t *crc) {
    char path[256], seen[RUNTIME_LINK_LIMIT][256];
    unsigned hops = 0;
    const char *target = library, *reason;
    strcpy(path, library);
    for (;;) {
        const entry_t *e;
        char *part = path, *slash;
        /* A directory component may itself be a link. */
        for (;;) {
            slash = strchr(part, '/');
            if (slash) *slash = 0;
            e = lookup(m, m->count, path);
            if (slash) *slash = '/';
            if (!e || e->kind != 'd' || !slash) break;
            if (!valid_boot_permissions(e->uid, e->gid, e->mode)) {
                reason = "unsafe directory metadata";
                goto invalid;
            }
            part = slash + 1;
        }
        if (!e) { reason = *path ? "missing target" : "directory target"; break; }
        if (e->kind == 'd') { reason = "directory target"; break; }
        if ((strncmp(e->path, "lib/", 4) && strncmp(e->path, "usr/lib/", 8)) ||
            !register_runtime(m, e)) { reason = "unsafe library destination"; break; }
        if (e->kind == 'f') {
            if (slash) { reason = "not a directory"; break; }
            if (!e->size) { reason = "empty file"; break; }
            if (!strcmp(library, NATIVE_LOADER) && !(e->mode & 0001)) {
                reason = "interpreter is not executable";
                break;
            }
            if (!valid_boot_permissions(e->uid, e->gid, e->mode)) {
                reason = "unsafe library metadata";
                break;
            }
            if (crc) *crc = e->crc;
            return 0;
        }
        target = e->link;
        for (unsigned i = 0; i < hops; i++) {
            if (!strcmp(seen[i], path)) { reason = "symlink cycle"; goto invalid; }
        }
        if (hops == RUNTIME_LINK_LIMIT) { reason = "too many symlinks"; break; }
        strcpy(seen[hops++], path);
        char expanded[256];
        size_t prefix = target[0] == '/' ? 0 : (size_t)(part - path);
        memcpy(expanded, path, prefix);
        int n = snprintf(expanded + prefix, sizeof(expanded) - prefix, "%s%s", target, slash ? slash : "");
        if (n < 0 || prefix + n >= sizeof(expanded)) { reason = "path too long"; break; }
        if (!normalize_library(expanded)) { reason = "escapes root"; break; }
        strcpy(path, expanded);
    }
invalid:
    fprintf(stderr, "szpontinstall: invalid required manifest entry %s: target %s (/%s): %s\n",
            library, target, path, reason);
    return -1;
}

static int validate(install_manifest_t *m, const char *manifest_path, const char *source,
                    install_profile_t profile) {
    m->profile = profile;
    for (unsigned i = 0; i < m->count; i++) {
        if (!valid_entry(m, i)) {
            fprintf(stderr, "szpontinstall: %s: invalid manifest entry %u%s\n", manifest_path, i + 1,
                    m->entries[i].reserved ? ": reserved byte is nonzero" : "");
            return -1;
        }
    }
    for (unsigned i = 0; i < sizeof(runtime) / sizeof(*runtime); i++) {
        const entry_t *e = lookup(m, m->count, runtime[i]);
        if (!e || e->kind != 'd') return fail("missing or invalid required manifest entry", runtime[i]);
    }
    static const char *const directories[] = {"etc", "etc/X11", "bin", "home"};
    for (unsigned i = 0; i < sizeof(directories) / sizeof(*directories); i++) {
        const entry_t *e = lookup(m, m->count, directories[i]);
        if (!e || e->kind != 'd' || !valid_boot_permissions(e->uid, e->gid, e->mode) ||
            (strcmp(e->path, "bin") && e->mode != 0755))
            return fail("invalid manifest entry: expected root:root directory without group or other write access", directories[i]);
    }
    const entry_t *xkb = lookup(m, m->count, XKB_LINK);
    if (!xkb || xkb->kind != 'l' || strcmp(xkb->link, XKB_TARGET) ||
        (profile == PROFILE_DESKTOP && !register_runtime(m, xkb)))
        return fail("invalid XKB resource link", XKB_LINK);
    static const char *const assets[] = {
        "usr/share/szpontinstall/xorg.conf", "usr/share/szpontinstall/xorg-sw.conf",
    };
    for (unsigned i = 0; i < RUNTIME_COUNT(xkb_assets); ++i) {
        const entry_t *e = lookup(m, m->count, xkb_assets[i]);
        if (!e || e->kind != 'f' || !e->size) return fail("missing or invalid regional asset", xkb_assets[i]);
        if (profile == PROFILE_DESKTOP) {
            if (!register_runtime(m, e)) return fail("unsafe XKB asset", e->path);
            m->desktop.assets[i] = e->crc;
        }
    }
    size_t count;
    zone_record_t *zones = zone_catalog_load(source, &count);
    const char *index = "usr/share/zoneinfo/zones.idx";
    const entry_t *catalog = lookup(m, m->count, index);
    if (!zones || !catalog || catalog->kind != 'f' || catalog->size != 8 + count * sizeof(*zones)) {
        free(zones);
        return fail("missing or invalid zone index", index);
    }
    for (size_t i = 0; i < count; ++i) {
        char path[256];
        snprintf(path, sizeof(path), "usr/share/zoneinfo/%s", zones[i].name);
        const entry_t *e = lookup(m, m->count, path);
        if (!e || e->kind != 'f' || e->size < 44 || e->size > ZONE_FILE_MAX || e->crc != zones[i].crc) {
            free(zones);
            return fail("invalid zone in manifest", path);
        }
    }
    free(zones);
    for (unsigned i = 0; i < RUNTIME_COUNT(assets); ++i) {
        const entry_t *e = lookup(m, m->count, assets[i]);
        if (!e || e->kind != 'f' || !e->size || e->size > INSTALL_EXT2_BLOCK)
            return fail("missing or invalid regional asset", assets[i]);
        char path[256], data[INSTALL_EXT2_BLOCK + 1];
        if (snprintf(path, sizeof(path), "%s/%s", source, e->path) >= 256 || read_setting(path, data) != (int)e->size)
            return fail("cannot read regional asset", e->path);
        char *layout = strstr(data, layout_pattern);
        if (!layout || strstr(layout + 1, layout_pattern)) return fail("invalid XKB template", path);
    }
    static const char *const tools[] = {"usr/bin/sudo", "usr/bin/passwd", "usr/bin/useradd", "usr/bin/userdel", "usr/bin/groupadd"};
    for (unsigned i = 0; i < sizeof(tools)/sizeof(*tools); ++i) {
        const entry_t *tool = lookup(m, m->count, tools[i]);
        if (!tool || tool->kind != 'f' || !tool->size || tool->uid || tool->gid || tool->mode != (i < 2 ? 04755 : 0755))
            return fail("missing or invalid administrative executable", tools[i]);
    }
    for (unsigned i = 0; i < RUNTIME_COUNT(boot_programs); ++i) {
        const entry_t *e = lookup(m, m->count, boot_programs[i]);
        if (!e || e->kind != 'f' || !valid_init_metadata(e->uid, e->gid, e->mode, e->size) ||
            (i == 2 && !(e->mode & 0001)))
            return fail("invalid manifest entry: expected nonempty root:root executable without group or other write access", boot_programs[i]);
        if (!register_runtime(m, e)) return fail("unsafe boot executable", e->path);
        m->boot_crc[i] = e->crc;
    }
    for (unsigned i = 0; i < RUNTIME_COUNT(boot_libraries); ++i)
        if (validate_library(m, boot_libraries[i], &m->boot_crc[RUNTIME_COUNT(boot_programs) + i])) return -1;
    /* Include the interpreter in transactional ISO repair without changing
     * the fixed seven CRC slots in existing SZDEP002 boot records. */
    if (validate_library(m, NATIVE_LOADER, NULL)) return -1;
    static const struct { const char *path; bool executable; } required[] = {
        {"bin/sh", true}, {"etc/rc", false}, {"etc/ttys", false},
    };
    if (profile == PROFILE_DESKTOP) {
        if (!lookup(m, m->count, "usr/bin/startx") && !lookup(m, m->count, "usr/bin/Xorg"))
            fprintf(stderr, "szpontinstall: desktop profile unavailable; use the full ISO\n");
        for (unsigned i = 0; i < RUNTIME_COUNT(desktop_programs); i++) {
            const entry_t *e = lookup(m, m->count, desktop_programs[i]);
            if (!e || e->kind != 'f' || !valid_init_metadata(e->uid, e->gid, e->mode, e->size) ||
                (!strcmp(e->path, "usr/bin/szpontdesktop") && !(e->mode & 0001)))
                return fail("missing or invalid desktop executable", desktop_programs[i]);
            if (!register_runtime(m, e)) return fail("unsafe desktop executable", e->path);
            m->desktop.programs[i] = e->crc;
        }
        const entry_t *greeter = lookup(m, m->count, GREETER_CONFIG);
        if (!greeter || greeter->kind != 'f' || !register_runtime(m, greeter)) return fail("invalid greeter configuration", GREETER_CONFIG);
        m->desktop.greeter = greeter->crc;
        for (unsigned i = 0; i < RUNTIME_COUNT(desktop_libraries); i++)
            if (validate_library(m, desktop_libraries[i], &m->desktop.libraries[i])) return -1;
    } else if (lookup(m, m->count, "usr/bin/startx") || lookup(m, m->count, "usr/bin/Xorg")) {
        return fail("expected CLI manifest", CLI_MANIFEST);
    }
    for (unsigned i = 0; i < sizeof(required) / sizeof(*required); i++) {
        const entry_t *e = lookup(m, m->count, required[i].path);
        if (!e || e->kind == 'd' ||
            (required[i].executable && (e->kind != 'f' || !e->size || !(e->mode & 0111))))
            return fail("missing or invalid required manifest entry", required[i].path);
    }
    for (unsigned i = 0; i < m->count; i++) {
        const entry_t *e = &m->entries[i];
        char path[256];
        if (snprintf(path, sizeof(path), "%s/%s", source, e->path) >= 256) return fail("path too long", e->path);
        if (check_entry(e, path, false) || (e->kind == 'f' && stream(e, path, NULL))) return -1;
        if (__builtin_add_overflow(m->bytes, e->size, &m->bytes)) return fail("size overflow", path);
    }
    return 0;
}

static install_manifest_t *load_snapshot(const char *path) {
    struct { char magic[8]; uint32_t count, crc; } header;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        io_failure("cannot open manifest", path);
        return NULL;
    }
    install_manifest_t *m = NULL;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !read_exact(fd, &header, sizeof(header)) ||
        memcmp(header.magic, "SZDEP001", 8) || !header.count || header.count > GENERATED_ID ||
        st.st_size != (off_t)(sizeof(header) + header.count * sizeof(entry_t))) goto invalid;
    size_t size = header.count * sizeof(entry_t);
    m = calloc(1, sizeof(*m) + size);
    if (!m || !read_exact(fd, m->entries, size) || install_crc32(0, m->entries, size) != header.crc) goto invalid;
    if (close(fd)) { free(m); return NULL; }
    m->count = header.count;
    return m;
invalid:
    close(fd);
    free(m);
    fail("cannot load manifest: invalid header, length or checksum", path);
    return NULL;
}

bool install_desktop_available(void) {
    struct stat st;
    return !lstat(LIVE_ROOT "/usr/bin/Xorg", &st) && S_ISREG(st.st_mode);
}

static const char *manifest_path(install_profile_t profile) {
    /* CLI-only media use the original manifest. Never substitute the full
     * desktop payload if the additional CLI manifest is damaged or absent. */
    struct stat st;
    if (profile == PROFILE_CLI && (!lstat(CLI_MANIFEST, &st) || errno != ENOENT))
        return CLI_MANIFEST;
    return LIVE_ROOT "/" MANIFEST;
}

install_manifest_t *install_manifest_load(install_profile_t profile) {
    const char *path = manifest_path(profile);
    install_manifest_t *m = load_snapshot(path);
    if (m && !validate(m, path, LIVE_ROOT, profile)) return m;
    free(m);
    return NULL;
}

bool install_manifest_current(const install_manifest_t *m, install_profile_t profile) {
    install_manifest_t *now = load_snapshot(manifest_path(profile));
    bool same = now && now->count == m->count && !memcmp(now->entries, m->entries, m->count * sizeof(entry_t));
    free(now);
    return same;
}

install_runtime_path_t *install_runtime_paths(const install_recovery_t *c) {
    const install_runtime_plan_t *plan = &c->runtime;
    if (!plan->count || plan->count > RUNTIME_COUNT(plan->entries)) return NULL;
    install_manifest_t *m = load_snapshot(manifest_path(c->profile));
    uint8_t digest[32];
    install_runtime_path_t *paths = NULL;
    if (!install_manifest_identity(m, digest) || memcmp(digest, c->manifest_digest, 32)) goto done;
    paths = calloc(plan->count, sizeof(*paths));
    if (!paths) goto done;
    for (unsigned i = 0; i < plan->count; ++i) {
        unsigned id = plan->entries[i];
        const char *name;
        if (id < m->count && canonical_field(m->entries[id].path, sizeof(m->entries[id].path)))
            name = m->entries[id].path;
        else if (id == LOCALTIME_ID) name = settings[LOCALTIME_SETTING];
        else if (c->profile == PROFILE_DESKTOP && id >= GENERATED_ID && id < GENERATED_ID + RUNTIME_XORG_COUNT)
            name = settings[FIRST_XORG + id - GENERATED_ID];
        else { free(paths); paths = NULL; break; }
        snprintf(paths[i], sizeof(paths[i]), "/%s", name);
    }
done:
    free(m);
    return paths;
}

bool install_requirements(const install_manifest_t *m, bool commit, install_requirements_t *out) {
    if (!m || !out) return false;
    /* Four account files, eight home directories, fstab, optional binding and marker. */
    uint64_t generated = SETTING_COUNT + (commit ? 15 : 13);
    /* The private account checkpoint needs four data blocks and a name. */
    uint64_t zone_blocks = 1;
    install_requirements_t need = {2 * generated + 5, generated + 1 + m->count};
    for (unsigned i = 0; i < m->count; i++) {
        const entry_t *e = &m->entries[i];
        /* One block per name in its parent is a conservative upper bound.
         * Also allow a new directory's own block or an out-of-line symlink. */
        uint64_t size = e->kind == 'd' || (e->kind == 'l' && strlen(e->link) >= 60)
                        ? INSTALL_EXT2_BLOCK : e->size;
        uint64_t data = (size + INSTALL_EXT2_BLOCK - 1) / INSTALL_EXT2_BLOCK;
        /* Planning precedes selection: reserve the largest possible localtime copy. */
        if (e->kind == 'f' && !strncmp(e->path, "usr/share/zoneinfo/", sizeof("usr/share/zoneinfo/") - 1) &&
            strcmp(e->path, "usr/share/zoneinfo/zones.idx") && data > zone_blocks) zone_blocks = data;
        const uint64_t pointers = INSTALL_EXT2_BLOCK / sizeof(uint32_t);
        uint64_t cost = 1 + data;
        if (data > 12) cost++;
        if (data > 12 + pointers)
            cost += 1 + (data - 12 - pointers + pointers - 1) / pointers;
        if (__builtin_add_overflow(need.blocks, cost, &need.blocks)) return false;
    }
    need.blocks += zone_blocks - 1;
    *out = need;
    return true;
}

bool install_capacity_ok(install_requirements_t need, uint64_t blocks, uint64_t inodes) {
    if (blocks >= need.blocks && inodes >= need.inodes) return true;
    fprintf(stderr, "szpontinstall: insufficient Ext2 capacity: required %lu blocks, %lu inodes; "
                    "available %lu blocks, %lu inodes\n", (unsigned long)need.blocks, (unsigned long)need.inodes,
                    (unsigned long)blocks, (unsigned long)inodes);
    return false;
}

/* Without an output path this is the read-only verification pass. */
static int stream(const entry_t *e, const char *path, const char *output) {
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return io_failure("open for reading", path);
    int out = -1, rc = -1;
    if (output) {
        out = open(output, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (out < 0) { io_failure("create file", output); goto done; }
    }
    uint8_t buffer[16384];
    uint32_t crc = 0, left = e->size;
    while (left) {
        size_t n = left < sizeof(buffer) ? left : sizeof(buffer);
        if (!read_exact(fd, buffer, n)) {
            fail("read failed or unexpected EOF", path);
            rc = DEPLOY_IO;
            goto done;
        }
        crc = install_crc32(crc, buffer, n);
        if (output) {
            ssize_t written;
            do written = write(out, buffer, n); while (written < 0 && errno == EINTR);
            if (written < 0) { io_failure("write failed", output); goto done; }
            if ((size_t)written != n) { fail("short write", output); goto done; }
        }
        left -= n;
    }
    ssize_t extra = crc == e->crc ? read(fd, buffer, 1) : 0;
    if (extra < 0) rc = io_failure("content verification failed", path);
    else if (crc != e->crc || extra) fail("content verification failed", path);
    else rc = 0;
done:
    if (out >= 0 && close(out)) rc = io_failure("close after write", output);
    if (close(fd)) rc = io_failure("close after read", path);
    return rc;
}

#ifdef SZPONTINSTALL_TEST_INTERRUPTION
static void interruption_point(const char *point) {
    const char *selected = getenv("SZPONTINSTALL_STOP");
    if (!selected || strcmp(selected, point)) return;
    printf("SZPONTINSTALL_TEST: %s\n", point);
    fflush(stdout);
    for (;;) pause();
}
#endif

static int populate(const install_manifest_t *m, const char *source, const char *root, bool verify, bool resume,
                    deploy_progress_t progress, void *context) {
    char path[256], src[256];
    for (unsigned i = 0; i < m->count; i++) {
        const entry_t *e = &m->entries[i];
        if (snprintf(path, sizeof(path), "%s/%s", root, e->path) >= 256) return fail("path too long", e->path);
        struct stat st;
        bool exists = resume && !lstat(path, &st);
        if (resume && !exists && errno != ENOENT) return io_failure("inspect partial entry", path);
        if (verify || (exists && e->kind == 'l')) {
            int rc = check_entry(e, path, true);
            if (!rc && e->kind == 'f') rc = stream(e, path, NULL);
            if (rc) return rc;
        } else if (e->kind == 'd') {
            if (exists ? !S_ISDIR(st.st_mode) : mkdir(path, 0700)) return fail("invalid deployment directory", path);
        } else if (e->kind == 'l') {
            if (symlink(e->link, path)) return io_failure("create symlink", path);
        } else {
            if (snprintf(src, sizeof(src), "%s/%s", source, e->path) >= 256) return fail("path too long", e->path);
            if (exists && (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size > e->size))
                return fail("unexpected partial file", path);
            if (!exists || st.st_size != e->size || stream(e, path, NULL)) {
                if (exists && unlink(path)) return io_failure("replace partial file", path);
                if (stream(e, src, path)) return -1;
            }
        }
        if (progress && ((i + 1) % 100 == 0 || i + 1 == m->count))
            progress(context, verify ? VERIFY_SYSTEM : COPY_SYSTEM, 0, i + 1, m->count);
#ifdef SZPONTINSTALL_TEST_INTERRUPTION
        if (!verify && i + 1 == m->count / 2) interruption_point("COPY_HALF_DONE");
#endif
    }
    /* Keep directories private until all descendants have been created. */
    if (!verify) for (unsigned i = m->count; i; i--) {
        const entry_t *e = &m->entries[i - 1];
        if (e->kind == 'l') continue;
        if (snprintf(path, sizeof(path), "%s/%s", root, e->path) >= 256) return fail("path too long", e->path);
        if (chown(path, e->uid, e->gid) || chmod(path, e->mode)) return io_failure("set owner/mode", path);
    }
    return 0;
}

typedef struct {
    entry_t entry;
    char partuuid[37];
    char text[160];
} fstab_t;

static bool make_fstab(fstab_t *table, const install_root_t *root) {
    if (!root || !memcmp(root->ext2_uuid, (uint8_t[16]){0}, 16) || !canonical_partuuid(root->partuuid)) return false;
    memcpy(table->partuuid, root->partuuid, sizeof(table->partuuid));
    int n = snprintf(table->text, sizeof(table->text), INSTALL_FSTAB_FORMAT, table->partuuid);
    if (n <= 0 || (size_t)n >= sizeof(table->text)) return false;
    if (*root->home_partuuid) {
        if (!*root->home_path || !canonical_partuuid(root->home_partuuid) ||
            !strcmp(root->home_partuuid, root->partuuid) || !memcmp(root->home_uuid, (uint8_t[16]){0}, 16) ||
            !memcmp(root->home_uuid, root->ext2_uuid, 16)) return false;
        int extra = snprintf(table->text + n, sizeof(table->text) - n, INSTALL_HOME_FORMAT, root->home_partuuid);
        if (extra <= 0 || (size_t)extra >= sizeof(table->text) - n) return false;
        n += extra;
    } else if (*root->home_path) return false;
    table->entry = (entry_t){.path = FSTAB, .kind = 'f', .mode = 0644, .size = n,
                             .crc = install_crc32(0, table->text, n)};
    return true;
}

static int write_generated(const entry_t *e, const char *path, const char *text) {
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) return io_failure("create file", path);
    size_t used = 0;
    while (used < e->size) {
        ssize_t n = write(fd, text + used, e->size - used);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) break;
        used += n;
    }
    if (close(fd) || used != e->size) {
        unlink(path);
        return fail("write failed", path);
    }
    if (chown(path, e->uid, e->gid) || chmod(path, e->mode)) {
        int rc = io_failure("set owner/mode", path);
        unlink(path);
        return rc;
    }
    return 0;
}

static int read_bounded(const char *path, char *data, int limit) {
    struct stat st;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return -1;
    bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size > 0 && st.st_size <= limit &&
              read_exact(fd, data, st.st_size);
    if (close(fd) || !ok) return -1;
    data[st.st_size] = 0;
    return st.st_size;
}

static int read_setting(const char *path, char *data) {
    return read_bounded(path, data, INSTALL_EXT2_BLOCK);
}

static int render_localtime(const install_manifest_t *m, const install_config_t *c, entry_t *entry, char *data) {
    char path[256];
    snprintf(path, sizeof(path), "usr/share/zoneinfo/%s", c->timezone);
    const entry_t *source = m ? lookup(m, m->count, path) : NULL;
    int n = zone_catalog_file(LIVE_ROOT, c->timezone, data);
    if (n < 0 || (m && (!source || source->kind != 'f' || source->size != (unsigned)n ||
                        install_crc32(0, data, n) != source->crc))) return fail("invalid zone data", path);
    *entry = (entry_t){.kind = 'f', .mode = 0644, .size = n, .crc = install_crc32(0, data, n)};
    strcpy(entry->path, settings[LOCALTIME_SETTING]);
    return 0;
}

static int render_xorg(const install_manifest_t *m, const install_config_t *c, unsigned i,
                       entry_t *entry, char *data) {
    if (i < FIRST_XORG || i >= SETTING_COUNT) return -1;
    char path[256];
    snprintf(path, sizeof(path), LIVE_ROOT "/usr/share/szpontinstall/%s", strrchr(settings[i], '/') + 1);
    const entry_t *source = m ? lookup(m, m->count, path + sizeof(LIVE_ROOT "/") - 1) : NULL;
    int n = read_setting(path, data);
    if (n <= 0 || memchr(data, 0, n) || (m && (!source || source->kind != 'f' || source->size != (unsigned)n ||
        install_crc32(0, data, n) != source->crc))) return fail("invalid Xorg source", path);
    if (!apply_xorg_layout(data, c->keyboard)) return fail("invalid XKB template", path);
    *entry = (entry_t){.kind = 'f', .mode = 0644, .size = n, .crc = install_crc32(0, data, n)};
    strcpy(entry->path, settings[i]);
    return 0;
}

static int deploy_settings(const install_manifest_t *m, const install_config_t *c, bool verify, bool inputs_only,
                           runtime_settings_t *generated) {
    if (install_config_error(c)) return fail("invalid regional settings", target_dir);
    /* Resolve and hash the complete set before creating the first file. */
    char text[SETTING_COUNT][INSTALL_EXT2_BLOCK + 1], local[ZONE_FILE_MAX], path[256];
    entry_t entries[SETTING_COUNT];
    for (unsigned i = 0; i < SETTING_COUNT; ++i) {
        entry_t *e = &entries[i];
        if (i == LOCALTIME_SETTING) {
            if (render_localtime(m, c, e, local)) return -1;
        } else if (i >= FIRST_XORG) {
            if (render_xorg(m, c, i, e, text[i])) return -1;
        } else {
            int n = i == 1 ? snprintf(text[i], sizeof(text[i]), "LANG=%s\nTZ=%s\nXKB_DEFAULT_LAYOUT=%s\n",
                                      c->language, c->timezone, c->keyboard) :
                             snprintf(text[i], sizeof(text[i]), "%s\n", i ? c->timezone : c->hostname);
            if (n <= 0 || (size_t)n >= sizeof(text[i])) return fail("invalid generated size", settings[i]);
            *e = (entry_t){.kind = 'f', .mode = 0644, .size = n};
        }
        if (generated && blake2b256(generated->digest[i], i == LOCALTIME_SETTING ? local : text[i], e->size))
            return fail("cannot hash configuration", settings[i]);
    }
    for (unsigned i = 0; i < SETTING_COUNT; ++i) {
        /* Recovery checks derived repair candidates separately. */
        if (inputs_only && (i == LOCALTIME_SETTING || (i >= FIRST_XORG && m && m->profile == PROFILE_DESKTOP))) continue;
        snprintf(path, sizeof(path), "%s/%s", target_dir, settings[i]);
        const char *data = i == LOCALTIME_SETTING ? local : text[i];
        const entry_t *e = &entries[i];
        if (verify) {
            char actual[ZONE_FILE_MAX + 1];
            struct stat st;
            if (lstat(path, &st) || st.st_nlink != 1 || check_entry(e, path, true) ||
                read_bounded(path, actual, ZONE_FILE_MAX) != (int)e->size || memcmp(data, actual, e->size))
                return fail("configuration verification failed", path);
        } else if (write_generated(e, path, data)) {
            while (i) {
                snprintf(path, sizeof(path), "%s/%s", target_dir, settings[--i]);
                if (unlink(path)) io_failure("undo configuration write", path);
            }
            return -1;
        }
    }
    return 0;
}

static int verify_installed_settings(const install_manifest_t *m, install_config_t *out, bool inputs_only,
                                     runtime_settings_t *generated) {
    install_config_t c = {0};
    char data[INSTALL_EXT2_BLOCK + 1];
    int n = read_setting(TARGET_FILE("/etc/hostname"), data);
    if (n < 2 || n > (int)sizeof(c.hostname)) return -1;
    memcpy(c.hostname, data, n - 1);
    if (read_setting(TARGET_FILE("/etc/environment"), data) < 0) return -1;
    char *fields[] = {c.language, c.timezone, c.keyboard};
    size_t lengths[] = {sizeof(c.language), sizeof(c.timezone), sizeof(c.keyboard)};
    char *line = data;
    for (unsigned i = 0; i < 3; ++i) {
        char *value = strchr(line, '=');
        if (!value) return -1;
        char *end = strchr(++value, '\n');
        if (!end || (size_t)(end - value) >= lengths[i]) return -1;
        memcpy(fields[i], value, end - value);
        line = end + 1;
    }
    /* Exact regeneration rejects extra fields, ambiguous keys and embedded NULs. */
    if (deploy_settings(m, &c, true, inputs_only, generated)) return -1;
    if (out) *out = c;
    return 0;
}

static int deploy_fstab(const fstab_t *table, const char *path, bool verify) {
    if (!verify) return write_generated(&table->entry, path, table->text);
    char actual[sizeof(table->text)];
    size_t used;
    if (check_entry(&table->entry, path, true) ||
        read_identity(path, actual, sizeof(actual), valid_fstab_metadata, &used) != IDENTITY_VALID ||
        used != table->entry.size || memcmp(actual, table->text, used))
        return fail("fstab differs from prepared layout", path);
    return 0;
}

static int identity_failure(identity_status_t status, const char *path) {
    return fail(status == IDENTITY_IO ? "I/O error reading installation metadata" :
                "missing or invalid installation metadata", path);
}

static bool source_identity(const install_manifest_t *m, const install_binding_t *boot,
                            install_runtime_source_t *record, size_t length, const install_volumes_t *volumes,
                            const runtime_settings_t *generated) {
    memset(record, 0, sizeof(*record));
    install_desktop_source_t *desktop = &record->runtime;
    install_source_t *s = &desktop->source;
    s->boot = *boot;
    memcpy(s->version, length == sizeof(*s) ? "SZDEP002" : "SZDEP003", 8);
    memcpy(s->crc, m->boot_crc, sizeof(s->crc));
    if (m->profile != boot->profile || !install_manifest_identity(m, s->manifest) ||
        blake2b256(s->checksum, s, offsetof(install_source_t, checksum))) return false;
    if (length == sizeof(*s)) return true;
    desktop->desktop = m->desktop;
    if (blake2b256(desktop->checksum, desktop, offsetof(install_desktop_source_t, checksum))) return false;
    if (length == sizeof(*desktop)) return true;
    memcpy(record->version, length == 692 ? "SZDEP004" : "SZDEP005", 8);
    memcpy(record->root, volumes->root, 16);
    memcpy(record->home, volumes->home, 16);
    if (generated) record->generated = *generated;
    if (length == 692) {
        return !blake2b256(record->checksum, record, offsetof(install_runtime_source_v004_t, checksum));
    }
    char path[256];
    snprintf(path, sizeof(path), LIVE_ROOT "/%s", NATIVE_LOADER);
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size <= 0 || (uint64_t)st.st_size > SIZE_MAX) {
        if (fd >= 0) close(fd);
        return false;
    }
    size_t size = (size_t)st.st_size;
    uint8_t *bytes = malloc(size);
    bool loaded = bytes && read_exact(fd, bytes, size) && !blake2b256(record->loader_digest, bytes, size);
    free(bytes);
    if (close(fd) || !loaded) return false;
    return !blake2b256(record->checksum, record, offsetof(install_runtime_source_t, checksum));
}

static bool read_binding(install_binding_t *binding, const install_manifest_t *m, install_runtime_plan_t *plan,
                         const install_volumes_t *volumes, const runtime_settings_t *prepared) {
    install_runtime_source_t actual, expected;
    size_t used;
    if (!read_runtime_record(TARGET_FILE("/" BOOT_BINDING), volumes, &actual, &used,
                             plan ? plan->source_digest : NULL)) return false;
    *binding = actual.runtime.source.boot;
    if (m && m->profile != binding->profile) return false;
    if (plan) plan->legacy = used == sizeof(*binding);
    if (used == sizeof(*binding)) return plan != NULL;
    runtime_settings_t derived;
    if (m && (used == sizeof(actual) || used == 692)) {
        if (!prepared) {
            if (verify_installed_settings(m, NULL, true, &derived)) return false;
            prepared = &derived;
        }
        if (memcmp(prepared, &actual.generated, sizeof(*prepared))) return false;
    }
    return !m || (source_identity(m, binding, &expected, used, volumes, prepared) &&
                  !memcmp(&expected, &actual, sizeof(actual)));
}

static int sync_volume(const char *path);

static int commit_pass(const install_root_t *root, bool verify) {
    const char *path = TARGET_FILE("/" INSTALL_COMMIT_PATH);
    install_volumes_t volumes = {0}, staged;
    memcpy(volumes.root, root->ext2_uuid, 16);
    if (*root->home_partuuid) memcpy(volumes.home, root->home_uuid, 16);
    if (verify) {
        install_identity_t id = check_identity_paths(TARGET_FILE("/etc"), path, TARGET_FILE("/" FSTAB),
                                                     root->partuuid, IDENTITY_BOOT);
        if (id.etc != IDENTITY_VALID) return identity_failure(id.etc, TARGET_FILE("/etc"));
        if (id.commit != IDENTITY_VALID) return identity_failure(id.commit, path);
        if (id.fstab != IDENTITY_VALID) return identity_failure(id.fstab, TARGET_FILE("/" FSTAB));
        if (strcmp(id.home, root->home_partuuid) || memcmp(&id.volumes, &volumes, sizeof(volumes)))
            return fail("unexpected installation volumes", path);
        return 0;
    }
    entry_t marker = {.kind = 'f', .uid = INSTALL_COMMIT_UID, .gid = INSTALL_COMMIT_GID,
                            .mode = INSTALL_COMMIT_MODE, .size = INSTALL_COMMIT_SIZE};
    char text[INSTALL_HOME_COMMIT_SIZE + VOLUME_SIZE + 1];
    if (snprintf(text, sizeof(text), INSTALL_V2_PREFIX "%s\n", root->partuuid) != INSTALL_COMMIT_SIZE)
        return fail("invalid commit length", path);
    if (*root->home_partuuid) {
        int n = snprintf(text + INSTALL_COMMIT_SIZE, sizeof(text) - INSTALL_COMMIT_SIZE,
                         INSTALL_HOME_PREFIX "%s\n", root->home_partuuid);
        if (n != INSTALL_HOME_COMMIT_SIZE - INSTALL_COMMIT_SIZE) return fail("invalid home commit", path);
        marker.size = INSTALL_HOME_COMMIT_SIZE;
    }
    encode_volumes(text + marker.size, &volumes);
    marker.size += VOLUME_SIZE;
    struct stat existing;
    if (!lstat(path, &existing) || errno != ENOENT) return fail("cannot establish absence of commit", path);
    const char *pending = TARGET_FILE("/" PENDING_COMMIT);
    char home[37];
    if (write_generated(&marker, pending, text) || sync_volume(target_dir) ||
        read_volume_commit(pending, root->partuuid, home, &staged) != IDENTITY_VALID ||
        memcmp(&staged, &volumes, sizeof(volumes)) ||
        strcmp(home, root->home_partuuid)) return fail("invalid staged installation commit", pending);
    if (rename(pending, path)) {
        /* Ext2 can report a late I/O error after inserting the new name. */
        int rc = io_failure("publish installation commit", path);
        struct stat st;
        if (!lstat(path, &st) || errno != ENOENT) root->published(root->commit_context);
        return rc;
    }
    root->published(root->commit_context);
    return 0;
}

static int verify_files(const install_manifest_t *m, deploy_progress_t progress, void *context) {
    return populate(m, LIVE_ROOT, target_dir, true, false, progress, context);
}

static int runtime_scratch(install_runtime_plan_t *plan, struct stat *temp) {
    struct stat st;
    if (lstat(REPAIR_DIR, &st)) return errno == ENOENT ? 0 : DEPLOY_IO;
    if (!S_ISDIR(st.st_mode) || st.st_uid || st.st_gid || (st.st_mode & 07777) != 0700) return -1;
    plan->pending = true;
    DIR *dir = opendir(REPAIR_DIR);
    if (!dir) return DEPLOY_IO;
    int rc = 0;
    errno = 0;
    struct dirent *item;
    while ((item = readdir(dir))) {
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, "..")) continue;
        if (strcmp(item->d_name, "replacement") || temp->st_ino) { rc = -1; break; }
        if (lstat(REPAIR_TEMP, temp)) { rc = DEPLOY_IO; break; }
        if (!temp->st_ino || temp->st_nlink != 1 || temp->st_uid || temp->st_gid ||
            (!S_ISREG(temp->st_mode) && !S_ISLNK(temp->st_mode))) { rc = -1; break; }
        errno = 0;
    }
    if (!rc && errno) rc = DEPLOY_IO;
    return closedir(dir) ? DEPLOY_IO : rc;
}

/* Only catalog members and derived regional outputs can reach publication. */
static const entry_t *runtime_output(const install_manifest_t *m, const install_runtime_plan_t *plan,
                                     unsigned id, entry_t *generated, char *data) {
    if (id < m->count && runtime_entry(m, id)) return &m->entries[id];
    if (id == LOCALTIME_ID)
        return render_localtime(m, &plan->regional, generated, data) ? NULL : generated;
    if (m->profile != PROFILE_DESKTOP || id < GENERATED_ID || id >= GENERATED_ID + RUNTIME_XORG_COUNT ||
        install_config_error(&plan->regional) ||
        render_xorg(m, &plan->regional, FIRST_XORG + id - GENERATED_ID, generated, data)) return NULL;
    return generated;
}

static int verify_runtime_file(const entry_t *e, const char *path, const char *generated) {
    if (!generated) return stream(e, path, NULL);
    char actual[ZONE_FILE_MAX + 1];
    if (read_bounded(path, actual, ZONE_FILE_MAX) != (int)e->size) return DEPLOY_IO;
    return memcmp(actual, generated, e->size) ? -1 : 0;
}

/* Inspect in parent-first manifest order. Never resolve an installed link
 * to decide what to write: only the ISO's validated closure supplies names. */
static int runtime_scan(const install_manifest_t *m, install_runtime_plan_t *plan,
                        deploy_progress_t progress, void *context) {
    struct stat st, temp = {0};
    if (!lstat(TARGET_FILE("/" PENDING_COMMIT), &st)) return -1;
    if (errno != ENOENT) return DEPLOY_IO;
    int scratch = runtime_scratch(plan, &temp);
    if (scratch) return scratch;
    entry_t generated;
    char data[ZONE_FILE_MAX + 1];
    unsigned outputs = 1 + (m->profile == PROFILE_DESKTOP ? RUNTIME_XORG_COUNT : 0);
    for (unsigned i = 0; i < m->count + outputs; ++i) {
        unsigned id = i < m->count ? i : i == m->count ? LOCALTIME_ID : GENERATED_ID + i - m->count - 1;
        /* The manifest pass has checked every parent, including etc/X11. */
        if (i == m->count && verify_installed_settings(m, &plan->regional, true, NULL)) return -1;
        bool candidate = i >= m->count || runtime_entry(m, i);
        const entry_t *e = i < m->count ? &m->entries[i] : runtime_output(m, plan, id, &generated, data);
        if (!e) return -1;
        char path[256];
        if (snprintf(path, sizeof(path), "%s/%s", target_dir, e->path) >= 256) return -1;
        int rc;
        if (candidate) {
            if (lstat(path, &st)) {
                if (errno != ENOENT) return DEPLOY_IO;
                rc = -1;
            } else {
                if (st.st_ino == temp.st_ino || st.st_nlink != 1 || st.st_uid || st.st_gid) return -1;
                if (e->kind == 'l') {
                    /* Only absent links can be reconstructed. */
                    rc = check_entry(e, path, true);
                    if (rc) return rc;
                } else {
                    if (!S_ISREG(st.st_mode) || (st.st_mode & 07777) != e->mode) return -1;
                    rc = st.st_size == e->size ? verify_runtime_file(e, path, e == &generated ? data : NULL) : -1;
                }
            }
        } else {
            rc = check_entry(e, path, true);
            if (!rc && e->kind == 'f') rc = stream(e, path, NULL);
        }
        if (rc) {
            if (!candidate || rc == DEPLOY_IO || plan->count >= sizeof(plan->entries)/sizeof(*plan->entries)) return rc;
            plan->entries[plan->count++] = id;
        }
        if (progress && ((i + 1) % 100 == 0 || i + 1 == m->count))
            progress(context, VERIFY_SYSTEM, 0, i + 1, m->count);
    }
    if (temp.st_ino) {
        if (!plan->count) return -1;
        const entry_t *next = runtime_output(m, plan, plan->entries[0], &generated, data);
        if (!next) return -1;
        if (next->kind == 'l') return check_entry(next, REPAIR_TEMP, true);
        if (!S_ISREG(temp.st_mode) || temp.st_size > next->size || (temp.st_mode & 0022)) return -1;
    }
    return 0;
}

/* Legacy bindings authenticate the rescue USTAR but not the deployment
 * manifest. Require independent evidence for every replacement byte. */
bool install_runtime_legacy(const install_manifest_t *m, const install_runtime_plan_t *plan,
                            const esp_file_t *archive) {
    if (strcmp(archive->path, "boot/initramfs.tar")) return false;
    for (unsigned i = 0; i < plan->count; ++i) {
        if (plan->entries[i] >= m->count || !runtime_entry(m, plan->entries[i])) return false;
        const entry_t *e = &m->entries[plan->entries[i]];
        bool found = false;
        for (uint64_t at = 0; at + 512 <= archive->size;) {
            uint8_t h[512];
            if (archive->read_at(archive->source, at, h, sizeof(h))) return false;
            if (!h[0]) break;
            at += 512;
            uint64_t size = 0;
            for (unsigned j = 124; j < 136 && h[j]; ++j) {
                if (h[j] < '0' || h[j] > '7') return false;
                size = size * 8 + h[j] - '0';
            }
            if (size > archive->size - at) return false;
            if (!h[345] && !strncmp((char *)h, e->path, 100)) {
                if (found || h[156] != '0' || e->kind != 'f' || size != e->size) return false;
                char src[256];
                if (snprintf(src, sizeof(src), LIVE_ROOT "/%s", e->path) >= 256) return false;
                int fd = open(src, O_RDONLY | O_NOFOLLOW);
                if (fd < 0) return false;
                uint8_t bytes[sizeof(h)];
                bool match = true;
                for (size_t off = 0; off < size; off += sizeof(h)) {
                    size_t n = size - off < sizeof(h) ? size - off : sizeof(h);
                    if (archive->read_at(archive->source, at + off, h, n) || !read_exact(fd, bytes, n) ||
                        memcmp(bytes, h, n)) { match = false; break; }
                }
                if (close(fd) || !match) return false;
                found = true;
            }
            at += (size + 511) & ~511ULL;
        }
        if (!found) return false;
    }
    return true;
}

static bool discard_generated(const char *name) {
    char path[256];
    snprintf(path, sizeof(path), "%s/%s", target_dir, name);
    struct stat st;
    if (lstat(path, &st)) return errno == ENOENT;
    return S_ISREG(st.st_mode) && !st.st_uid && st.st_nlink == 1 && !unlink(path);
}

static int partition_uuid(const char *device, uint8_t uuid[16]) {
    /* statfs exposes only the first eight UUID bytes. Check the complete
     * superblock identity before even a writable mount can modify metadata. */
    uint8_t sb[120];
    struct stat st;
    int fd = open(device, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return io_failure("open prepared partition", device);
    bool matches = !fstat(fd, &st) && S_ISBLK(st.st_mode) &&
                   pread(fd, sb, sizeof(sb), 1024) == (ssize_t)sizeof(sb) &&
                   sb[56] == 0x53 && sb[57] == 0xef && memcmp(sb + 104, (uint8_t[16]){0}, 16);
    if (close(fd) || !matches) return fail("cannot verify prepared Ext2 UUID", device);
    memcpy(uuid, sb + 104, 16);
    return 0;
}

static int check_partition(const char *device, const uint8_t uuid[16]) {
    uint8_t actual[16];
    return partition_uuid(device, actual) || memcmp(actual, uuid, 16);
}

static int mount_volume(const char *device, const char *path, bool readonly, int reservation) {
    unsigned long flags = readonly ? MS_RDONLY : 0;
    if (reservation < 0) return mount(device, path, "ext2", flags, NULL);
    return mount(device, path, "ext2", flags | SZPONT_MS_OWNER_ONLY, &reservation);
}

static int mount_home(const char *device, bool readonly, int reservation) {
    struct stat st;
    if (lstat(HOME_TARGET, &st) || !valid_boot_directory_metadata(&st)) return fail("invalid mountpoint", HOME_TARGET);
    if (mount_volume(device, HOME_TARGET, readonly, reservation)) return io_failure("mount home", device);
    return 0;
}

static int sync_volume(const char *path) {
    int fd = open(path, O_RDONLY | O_DIRECTORY);
    if (fd < 0) return io_failure("open for sync", path);
    int rc = fsync(fd) ? io_failure("filesystem sync", path) : 0;
    return close(fd) ? io_failure("close after sync", path) : rc;
}

static bool runtime_replace(const install_manifest_t *m, const install_runtime_plan_t *plan) {
    if (plan->count > RUNTIME_COUNT(plan->entries)) return false;
    {
        install_config_t actual;
        if (verify_installed_settings(m, &actual, true, NULL) || memcmp(&actual, &plan->regional, sizeof(actual))) return false;
    }
    if (!plan->pending && (mkdir(REPAIR_DIR, 0700) || sync_volume(target_dir))) return false;
    struct stat st;
    if (!lstat(REPAIR_TEMP, &st)) {
        if (!plan->pending || st.st_nlink != 1 || st.st_uid || st.st_gid ||
            (!S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) || unlink(REPAIR_TEMP)) return false;
    } else if (errno != ENOENT) return false;
    for (unsigned i = 0; i < plan->count; ++i) {
        entry_t generated;
        char data[ZONE_FILE_MAX + 1];
        const entry_t *e = runtime_output(m, plan, plan->entries[i], &generated, data);
        if (!e) return false;
        char dst[256], src[256];
        if (snprintf(dst, sizeof(dst), "%s/%s", target_dir, e->path) >= 256 ||
            snprintf(src, sizeof(src), LIVE_ROOT "/%s", e->path) >= 256) return false;
        if (e == &generated) {
            if (write_generated(e, REPAIR_TEMP, data)) return false;
        } else if (e->kind == 'l') {
            if (symlink(e->link, REPAIR_TEMP)) return false;
        } else if (stream(e, src, REPAIR_TEMP) || chown(REPAIR_TEMP, e->uid, e->gid) ||
                   chmod(REPAIR_TEMP, e->mode)) return false;
        if (sync_volume(target_dir) || check_entry(e, REPAIR_TEMP, true) ||
            (e->kind == 'f' && verify_runtime_file(e, REPAIR_TEMP, e == &generated ? data : NULL)) ||
            rename(REPAIR_TEMP, dst) || sync_volume(target_dir)) return false;
#ifdef SZPONTINSTALL_TEST_INTERRUPTION
        interruption_point("RUNTIME_REPLACED");
#endif
    }
    return true;
}

bool install_runtime_publish(install_result_t *r, const install_manifest_t *m, install_target_t *target,
                             int fd, bool finish) {
    if (*target != TARGET_PRIVATE || fd < 0 || check_partition(r->root_path, r->recovery.root_uuid) ||
        (*r->home_path && check_partition(r->home_path, r->recovery.home_uuid)) ||
        mount_volume(r->root_path, target_dir, false, fd)) return false;
    *target = TARGET_MOUNTED;
    struct statfs fs;
    bool ok = !statfs(target_dir, &fs) && fs.f_type == 0xef53 && fs.f_bsize == INSTALL_EXT2_BLOCK &&
              (fs.f_flags & SZPONT_MS_OWNER_ONLY) && !(fs.f_flags & MS_RDONLY) &&
              !memcmp(&fs.f_fsid, r->recovery.root_uuid, sizeof(fs.f_fsid));
    install_binding_t binding;
    install_volumes_t volumes;
    memcpy(volumes.root, r->recovery.root_uuid, 16);
    memcpy(volumes.home, r->recovery.home_uuid, 16);
    install_runtime_plan_t current;
    if (ok) ok = read_binding(&binding, m, &current, &volumes, NULL) &&
                 !memcmp(current.source_digest, r->recovery.runtime.source_digest, 32) &&
                 !memcmp(&binding, &r->binding, sizeof(binding));
    if (ok) ok = finish ? !rmdir(REPAIR_DIR) && !sync_volume(target_dir) : runtime_replace(m, &r->recovery.runtime);
    if (umount(target_dir)) return false;
    *target = TARGET_PRIVATE;
    return ok;
}

static int mounted_pass(const install_manifest_t *m, const install_root_t *root, const fstab_t *table,
                        enum deploy_phase phase, bool commit, deploy_progress_t progress, void *context,
                        bool *home_mounted) {
    bool verify = phase == VERIFY_SYSTEM || phase == VERIFY_COMMIT;
    struct statfs fs;
    if (statfs(target_dir, &fs)) return io_failure("statfs", target_dir);
    if (fs.f_type != 0xef53 || fs.f_bsize != INSTALL_EXT2_BLOCK || memcmp(&fs.f_fsid, root->ext2_uuid, sizeof(fs.f_fsid)) ||
        !!(fs.f_flags & MS_RDONLY) != verify) return fail("unexpected Ext2 identity or mount mode", target_dir);
    {
        const entry_t dir = {.kind = 'd', .mode = 0755};
        if (!(fs.f_flags & SZPONT_MS_OWNER_ONLY) || check_entry(&dir, target_dir, true))
            return fail("unexpected root metadata or mount isolation", target_dir);
    }
    if (phase == COPY_SYSTEM) {
        install_requirements_t need;
        if (!install_requirements(m, commit, &need)) return fail("invalid Ext2 requirements", target_dir);
        if (!root->resume_copy && !install_capacity_ok(need, fs.f_bavail, fs.f_ffree)) return -1;
        if (populate(m, LIVE_ROOT, target_dir, false, root->resume_copy, progress, context)) return -1;
        if (root->resume_copy) {
            for (unsigned i = 0; i < SETTING_COUNT; ++i) if (!discard_generated(settings[i])) return -1;
            if (!discard_generated(FSTAB) || !discard_generated(BOOT_BINDING)) return -1;
        }
    } else {
        /* Check the actual /home mountpoint before covering it. On the
         * publication mount run without callbacks through the rename. */
        if (verify_files(m, phase == VERIFY_SYSTEM ? progress : NULL, context) ||
            deploy_fstab(table, TARGET_FILE("/" FSTAB), true)) return -1;
    }
    /* The manifest owns the mountpoint, but all descendants belong to the
     * account pass. Commit never needs write access to the home volume. */
    if (*root->home_path) {
        bool readonly = root->preserved || phase != COPY_SYSTEM;
        if (mount_home(root->home_path, readonly, root->reservation)) return -1;
        *home_mounted = true;
        struct statfs home;
        if (statfs(HOME_TARGET, &home) || home.f_type != 0xef53 || home.f_bsize != INSTALL_EXT2_BLOCK ||
            !(home.f_flags & SZPONT_MS_OWNER_ONLY) || check_partition(root->home_path, root->home_uuid) ||
            !!(home.f_flags & MS_RDONLY) != readonly || memcmp(&home.f_fsid, root->home_uuid, sizeof(home.f_fsid)))
            return fail("unexpected home filesystem or mount mode", HOME_TARGET);
    }
    runtime_settings_t generated;
    if (deploy_settings(m, root->config, phase != COPY_SYSTEM, false, &generated)) return -1;
    if (root->preserved) {
        if (!install_accounts_restore(target_dir, root->preserved, phase != COPY_SYSTEM))
            return fail("preserved account validation failed", target_dir);
    } else if (phase == COPY_SYSTEM) {
        if (!(root->resume_copy ? install_accounts_resume(target_dir, root->account) : install_accounts_write(target_dir, root->account)))
            return fail("account creation failed", target_dir);
    } else if (!install_accounts_verify(target_dir, root->account)) return fail("account verification failed", target_dir);
    if (!account_checkpoint(target_dir, phase != COPY_SYSTEM))
        return fail("account backup creation or verification failed", target_dir);
    if (commit && (!root->preserved || phase >= WRITE_COMMIT)) {
        install_binding_t actual;
        install_volumes_t volumes = {0};
        memcpy(volumes.root, root->ext2_uuid, 16);
        if (*root->home_path) memcpy(volumes.home, root->home_uuid, 16);
        if (phase == COPY_SYSTEM || (root->preserved && phase == WRITE_COMMIT)) {
            install_runtime_source_t source;
            entry_t entry = {.kind = 'f', .mode = 0444, .size = sizeof(source)};
            const char *wire = (const char *)&source;
            if (!source_identity(m, &root->binding, &source, entry.size, &volumes, &generated) ||
                write_generated(&entry, TARGET_FILE("/" BOOT_BINDING), wire)) return -1;
        }
        if (phase != COPY_SYSTEM && (!read_binding(&actual, m, NULL, &volumes, &generated) || memcmp(&actual, &root->binding, sizeof(actual))))
            return fail("boot binding verification failed", BOOT_BINDING);
    }
    if (phase == WRITE_COMMIT || phase == VERIFY_COMMIT) {
        if (phase == WRITE_COMMIT && !root->preserved && !discard_generated(PENDING_COMMIT)) return -1;
        if (commit_pass(root, verify)) return -1;
    } else if (phase == COPY_SYSTEM && deploy_fstab(table, TARGET_FILE("/" FSTAB), false)) return -1;
    if (verify) return 0;
    if (progress) progress(context, phase == WRITE_COMMIT ? SYNC_COMMIT : SYNC_SYSTEM, 0, 0, 0);
    if (phase == COPY_SYSTEM && *home_mounted && !root->preserved && sync_volume(HOME_TARGET)) return -1;
    return sync_volume(target_dir);
}

int install_target_check(void) {
    struct stat st;
    if (!lstat(target_dir, &st)) return fail("private mountpoint already exists", target_dir);
    return errno == ENOENT ? 0 : io_failure("cannot inspect private mountpoint", target_dir);
}

int install_target_create(install_target_t *target) {
    if (mkdir(target_dir, 0700)) return io_failure("create private mountpoint", target_dir);
    *target = TARGET_PRIVATE;
    return 0;
}

int install_target_release(install_target_t *target) {
    if (*target == TARGET_HOME_MOUNTED) {
        if (umount(HOME_TARGET)) return -1;
        *target = TARGET_MOUNTED;
    }
    if (*target == TARGET_MOUNTED) {
        if (umount(target_dir)) return -1;
        *target = TARGET_PRIVATE;
    }
    if (*target != TARGET_PRIVATE) return 0;
    if (rmdir(target_dir)) return io_failure("remove private mountpoint", target_dir);
    *target = TARGET_UNOWNED;
    return 0;
}

static install_inspection_t inspect_metadata(install_identity_t id) {
    if (id.etc == IDENTITY_IO || id.commit == IDENTITY_IO || id.fstab == IDENTITY_IO) return INSPECT_UNKNOWN;
    if (id.etc != IDENTITY_VALID) return INSPECT_INVALID_ETC;
    if (id.commit == IDENTITY_INVALID) return INSPECT_INVALID_COMMIT;
    if (id.fstab != IDENTITY_VALID) return INSPECT_INVALID_FSTAB;
    return id.commit == IDENTITY_MISSING ? INSPECT_NO_COMMIT : INSPECT_COMMITTED;
}

/* The ordinary boot parser accepts additional mounts. For automatic repair
 * require the exact managed layout, including rw options and fsck order. */
static bool managed_fstab(const install_result_t *r) {
    char data[161], expected[161];
    size_t used;
    int n = *r->home_partuuid
        ? snprintf(expected, sizeof(expected), INSTALL_FSTAB_FORMAT INSTALL_HOME_FORMAT, r->partuuid, r->home_partuuid)
        : snprintf(expected, sizeof(expected), INSTALL_FSTAB_FORMAT, r->partuuid);
    return n > 0 && (size_t)n < sizeof(expected) &&
           read_identity(TARGET_FILE("/" FSTAB), data, sizeof(data), valid_fstab_metadata, &used) == IDENTITY_VALID &&
           used == (size_t)n && !memcmp(data, expected, used);
}

bool install_retry_home(install_result_t *r, install_target_t *target, reinstall_snapshot_t *s, int reservation) {
    if (reservation < 0 || *target != TARGET_PRIVATE || check_partition(r->home_path, s->home_uuid) ||
        mount_volume(r->home_path, target_dir, true, reservation)) return false;
    *target = TARGET_MOUNTED;
    struct statfs fs;
    bool ok = !statfs(target_dir, &fs) && fs.f_type == 0xef53 && fs.f_bsize == INSTALL_EXT2_BLOCK &&
        (fs.f_flags & MS_RDONLY) && (fs.f_flags & SZPONT_MS_OWNER_ONLY) &&
        !memcmp(&fs.f_fsid, s->home_uuid, sizeof(fs.f_fsid)) &&
        install_accounts_validate(&s->accounts, target_dir);
    if (umount(target_dir)) return false;
    *target = TARGET_PRIVATE;
    return ok;
}

void install_inspect_root(install_result_t *r, install_target_t *target, reinstall_snapshot_t *snapshot,
                          int reservation, const install_manifest_t *m, deploy_progress_t progress, void *context) {
    if (*target != TARGET_PRIVATE) return;
    if ((snapshot && reservation < 0) || mount_volume(r->root_path, target_dir, true, reservation)) {
        io_failure("mount Ext2 read-only", r->root_path);
        return;
    }
    *target = TARGET_MOUNTED;
    struct statfs fs;
    if (!statfs(target_dir, &fs) && fs.f_type == 0xef53 && fs.f_bsize == INSTALL_EXT2_BLOCK &&
        (fs.f_flags & MS_RDONLY)) {
        install_identity_t id = check_identity_paths(TARGET_FILE("/etc"), TARGET_FILE("/" INSTALL_COMMIT_PATH),
                                                     TARGET_FILE("/" FSTAB), r->partuuid, IDENTITY_INSPECT);
        if (*r->recovery.disk && id.commit == IDENTITY_VALID && !memcmp(id.volumes.root, (uint8_t[16]){0}, 16))
            id.commit = IDENTITY_INVALID;
        if (id.commit == IDENTITY_VALID && memcmp(id.volumes.root, (uint8_t[16]){0}, 16) &&
            (check_partition(r->root_path, id.volumes.root) || (*id.home &&
             (!*r->home_path || check_partition(r->home_path, id.volumes.home))))) id.commit = IDENTITY_INVALID;
        if (id.fstab == IDENTITY_VALID && strcmp(id.home, r->home_partuuid)) id.fstab = IDENTITY_INVALID;
        if ((r->repairing || snapshot) && id.fstab == IDENTITY_VALID && !managed_fstab(r)) id.fstab = IDENTITY_INVALID;
        r->root.commit = id.commit;
        if ((snapshot || r->repairing) && id.etc == IDENTITY_MISSING) r->root.commit = IDENTITY_MISSING;
        if (snapshot && id.etc == IDENTITY_INVALID) {
            /* A failed metadata pass may leave an unsafe directory. Never
             * follow a replacement symlink or infer absence from bad mode. */
            struct stat st;
            if (!lstat(TARGET_FILE("/etc"), &st) && S_ISDIR(st.st_mode) &&
                lstat(TARGET_FILE("/" INSTALL_COMMIT_PATH), &st) && errno == ENOENT)
                r->root.commit = IDENTITY_MISSING;
        }
        r->inspection = inspect_metadata(id);
        if ((r->repairing || snapshot) && r->inspection == INSPECT_COMMITTED) {
            struct stat pending;
            if (!*r->recovery.disk && (!lstat(REPAIR_DIR, &pending) || errno != ENOENT))
                r->detail = "Unfinished runtime repair; use --recover-check";
            else if (!read_binding(&r->binding, m, &r->recovery.runtime, &id.volumes, NULL))
                r->detail = "Missing or incompatible installation source identity";
            else if (*r->home_path) {
                if (mount_home(r->home_path, true, reservation)) r->detail = "Cannot inspect separate /home";
                else {
                    struct statfs home;
                    if (statfs(HOME_TARGET, &home) || home.f_type != 0xef53 || !(home.f_flags & MS_RDONLY) ||
                        home.f_bsize != INSTALL_EXT2_BLOCK || !memcmp(&home.f_fsid, &fs.f_fsid, sizeof(fs.f_fsid)))
                        r->detail = "Invalid separate /home filesystem";
                    else if (snapshot && (partition_uuid(r->root_path, snapshot->previous_uuid) ||
                             memcmp(&fs.f_fsid, snapshot->previous_uuid, sizeof(fs.f_fsid)) ||
                             partition_uuid(r->home_path, snapshot->home_uuid) ||
                             memcmp(&home.f_fsid, snapshot->home_uuid, sizeof(home.f_fsid)) ||
                             verify_installed_settings(m, &snapshot->config, false, NULL)))
                        r->detail = "Invalid volume identity or regional settings";
                    else if (snapshot) {
                        account_state_t state = account_inspect(target_dir, &snapshot->accounts,
                                                                snapshot->account_journal);
                        if (state != ACCOUNT_READY && state != ACCOUNT_REDO) r->detail = account_diagnostic(state);
                    }
                    if (umount(HOME_TARGET)) {
                        *target = TARGET_HOME_MOUNTED;
                        return;
                    }
                }
            }
        }
        switch (id.fstab) {
        case IDENTITY_VALID: r->fstab = FSTAB_VALID; break;
        case IDENTITY_MISSING: r->fstab = FSTAB_MISSING; break;
        case IDENTITY_INVALID: r->fstab = FSTAB_INVALID; break;
        default: r->fstab = FSTAB_UNCHECKED; break;
        }
        if (m && r->fstab == FSTAB_VALID && r->inspection != INSPECT_UNKNOWN) {
            if (progress) progress(context, VERIFY_SYSTEM, m->bytes, 0, m->count);
            bool separate = *r->home_path != 0;
            int rc = separate ? mount_home(r->home_path, true, reservation) : 0;
            bool mounted = separate && !rc;
            bool recovery = *r->recovery.disk && !snapshot && r->repairing;
            if (!rc && !r->repairing && !snapshot && id.commit == IDENTITY_VALID &&
                memcmp(id.volumes.root, (uint8_t[16]){0}, 16) &&
                !read_binding(&r->binding, m, &r->recovery.runtime, &id.volumes, NULL)) {
                r->detail = "Invalid installation source identity";
                rc = -1;
            }
            if (!rc && recovery) {
                install_runtime_plan_t *plan = &r->recovery.runtime;
                plan->pending = plan->interrupted_mount = false;
                plan->count = 0;
                plan->regional = (install_config_t){0};
                struct stat dir;
                if (r->detail || r->inspection != INSPECT_COMMITTED || lstat(target_dir, &dir) ||
                    !valid_boot_directory_metadata(&dir)) rc = -1;
                if (!rc) rc = runtime_scan(m, plan, progress, context);
                if (rc && !r->detail) r->detail = rc == DEPLOY_IO ? "Runtime I/O error" : "Unsafe or unrelated manifest mismatch";
            } else if (!rc) rc = verify_files(m, progress, context);
            if (!rc && !recovery &&
                (rc = verify_installed_settings(m, NULL, false, NULL)))
                r->detail = "Invalid installed configuration";
            if (!rc && recovery) {
                install_accounts_t accounts;
                account_state_t state = account_inspect(target_dir, &accounts, NULL);
                if (state != ACCOUNT_READY) { r->detail = account_diagnostic(state); rc = -1; }
            } else if (!rc && !install_accounts_verify(target_dir, NULL)) rc = fail("account verification failed", target_dir);
            if (mounted && umount(HOME_TARGET)) {
                *target = TARGET_HOME_MOUNTED;
                io_failure("unmount failed", HOME_TARGET);
                return;
            }
            r->files = rc == DEPLOY_IO ? FILES_IO : rc ? FILES_FAILED : FILES_MATCH;
        }
    }
    if (umount(target_dir)) {
        io_failure("unmount failed; mountpoint retained, check before retry", target_dir);
        return;
    }
    *target = TARGET_PRIVATE;
}

/* Check existing parents in manifest order before offering a writable pass.
 * The last file can be short or have unwritten cache pages after power loss. */
static bool partial_tree(const install_manifest_t *m) {
    for (unsigned i = 0; i < m->count; ++i) {
        const entry_t *e = &m->entries[i];
        char path[256];
        struct stat st;
        if (snprintf(path, sizeof(path), "%s/%s", target_dir, e->path) >= 256) return false;
        if (lstat(path, &st)) {
            if (errno != ENOENT) return false;
            continue;
        }
        if (e->kind == 'l') {
            if (check_entry(e, path, true)) return false;
        } else if (e->kind == 'd' ? !S_ISDIR(st.st_mode) :
                   !S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_size > e->size) return false;
    }
    return true;
}

identity_status_t install_fresh_marker(const char *device, const install_root_t *root, install_target_t *target,
                                       const install_manifest_t *manifest) {
    if (*root->home_path) {
        if (*target != TARGET_PRIVATE || mount_volume(root->home_path, target_dir, true, root->reservation)) return IDENTITY_IO;
        *target = TARGET_MOUNTED;
        if (umount(target_dir)) return IDENTITY_IO;
        *target = TARGET_PRIVATE;
    }
    if (*target != TARGET_PRIVATE || mount_volume(device, target_dir, true, root->reservation)) return IDENTITY_IO;
    *target = TARGET_MOUNTED;
    struct stat st;
    identity_status_t status = IDENTITY_INVALID;
    if (lstat(TARGET_FILE("/etc"), &st)) status = errno == ENOENT ? IDENTITY_MISSING : IDENTITY_IO;
    else if (S_ISDIR(st.st_mode) && !st.st_uid && !st.st_gid) {
        if (lstat(TARGET_FILE("/" INSTALL_COMMIT_PATH), &st)) status = errno == ENOENT ? IDENTITY_MISSING : IDENTITY_IO;
        else if (!commit_pass(root, true)) status = IDENTITY_VALID;
    }
    if (root->resume_copy && status == IDENTITY_MISSING && !partial_tree(manifest)) status = IDENTITY_INVALID;
    if (umount(target_dir)) return IDENTITY_IO;
    *target = TARGET_PRIVATE;
    return status;
}

static int deploy_passes(const install_manifest_t *m, const char *device, const install_root_t *root,
                         bool commit, install_target_t *target, deploy_progress_t progress, void *context,
                         enum deploy_phase first, enum deploy_phase last) {
    if (*target != TARGET_PRIVATE) return fail("private mountpoint not prepared", target_dir);
    if (!root || root->reservation < 0 || (commit && !root->published) ||
        (root->preserved ? (!commit || root->account || !*root->home_path || !root->before_commit)
                         : !install_account_valid(root->account)))
        return fail("invalid installation account", target_dir);
    if (install_config_error(root->config)) return fail("invalid installation configuration", target_dir);
    fstab_t table;
    if (!make_fstab(&table, root)) return fail("invalid root identity", FSTAB);
    int rc = -1;
    /* Reinstall takes a disk write-generation checkpoint after unmount,
     * then runs the complete VERIFY_COMMIT pass from finalize(). */
    if (root->preserved && first == COPY_SYSTEM) last = WRITE_COMMIT;
    for (enum deploy_phase phase = first; phase <= last; phase++) {
        if (phase == WRITE_COMMIT && root->before_commit && !root->before_commit(root->commit_context))
            return fail("target changed before commit", device);
        if (progress) progress(context, phase, m->bytes + table.entry.size, 0, m->count);
        /* A damaged ESP needs a read-only inspection under RECLAIM. FINAL
         * would allow cleanup instead of the terminal ESP-only transition. */
        if (!root->preserved && (phase == WRITE_COMMIT || (phase == VERIFY_COMMIT && !root->inspect_for_esp) ||
                                 (!commit && phase == last))) {
            unsigned long next = phase == WRITE_COMMIT ? SZPONT_BLK_FRESH_COMMIT : SZPONT_BLK_FRESH_FINAL;
            if (ioctl(root->reservation, next, NULL)) return io_failure("validate reserved deployment", device);
        }
        rc = check_partition(device, root->ext2_uuid);
        if (!rc && *root->home_path) rc = check_partition(root->home_path, root->home_uuid);
        if (rc) break;
        bool verify = phase == VERIFY_SYSTEM || phase == VERIFY_COMMIT;
        if (mount_volume(device, target_dir, verify, root->reservation)) {
            rc = io_failure("mount Ext2", device);
            break;
        }
        *target = TARGET_MOUNTED;
        bool home_mounted = false;
        /* The block claim now excludes overlapping raw writes and mounts. */
        rc = check_partition(device, root->ext2_uuid);
        if (!rc) rc = mounted_pass(m, root, &table, phase, commit, progress, context, &home_mounted);
        /* A published marker is authoritative even if the subsequent sync
         * fails. Never roll it back into a destructive retry. */
        if (home_mounted && umount(HOME_TARGET)) {
            *target = TARGET_HOME_MOUNTED;
            return io_failure("unmount failed", HOME_TARGET);
        }
        if (umount(target_dir)) return io_failure("unmount failed; mountpoint retained, check before retry", target_dir);
        *target = TARGET_PRIVATE;
        if (rc) break;
#ifdef SZPONTINSTALL_TEST_INTERRUPTION
        if (commit && first == COPY_SYSTEM && phase == VERIFY_SYSTEM) interruption_point("VERIFIED_UNMOUNTED_BEFORE_COMMIT");
        if (commit && !root->preserved && phase == WRITE_COMMIT) interruption_point("COMMITTED_UNMOUNTED");
#endif
    }
    return rc;
}

bool install_verify_reinstall(const install_manifest_t *m, const char *device, const install_root_t *root,
                              install_target_t *target, deploy_progress_t progress, void *context) {
    return root && root->preserved && !deploy_passes(m, device, root, true, target, progress, context, VERIFY_COMMIT, VERIFY_COMMIT);
}

int install_fresh_passes(const install_manifest_t *m, const char *device, const install_root_t *root,
                         install_target_t *target, deploy_progress_t progress, void *context,
                         enum deploy_phase first, enum deploy_phase last) {
    return deploy_passes(m, device, root, true, target, progress, context, first, last);
}

int install_deploy(const install_manifest_t *m, const char *device, const install_root_t *root,
                   bool commit, install_target_t *target, deploy_progress_t progress, void *context) {
    return deploy_passes(m, device, root, commit, target, progress, context, COPY_SYSTEM, commit ? VERIFY_COMMIT : VERIFY_SYSTEM);
}
