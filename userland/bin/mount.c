#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <mntent.h>
#include <sys/mount.h>
#include <unistd.h>

enum selector { LABEL, UUID, PARTUUID };

static int match_device(enum selector key, const char *value, const char *name, const char *path) {
    char uuid[40];
    if (key == PARTUUID) {
        char attr[192];
        snprintf(attr, sizeof(attr), "/sys/class/block/%s/partuuid", name);
        int fd = open(attr, O_RDONLY);
        if (fd < 0) return errno == ENOENT ? 0 : -errno;
        ssize_t n = read(fd, uuid, sizeof(uuid) - 1);
        close(fd);
        if (n <= 0 || uuid[n - 1] != '\n') return -EIO;
        uuid[n - 1] = 0;
    } else {
        int fd = open(path, O_RDONLY);
        if (fd < 0) return -errno;
        unsigned char sb[136];
        ssize_t n = pread(fd, sb, sizeof(sb), 1024);
        close(fd);
        if (n < 0) return -EIO;
        if (n != sizeof(sb) || sb[56] != 0x53 || sb[57] != 0xef) return 0;
        if (key == LABEL) {
            /* The 16-byte Ext2 label need not be NUL terminated. */
            size_t len = strlen(value);
            return !memcmp(sb + 120, value, len) && (len == 16 || !sb[120 + len]);
        }
        const unsigned char *u = sb + 104;
        if (!memcmp(u, (unsigned char[16]){0}, 16)) return 0;
        snprintf(uuid, sizeof(uuid), "%02x%02x%02x%02x-%02x%02x-%02x%02x-%02x%02x-%02x%02x%02x%02x%02x%02x",
                 u[0], u[1], u[2], u[3], u[4], u[5], u[6], u[7], u[8], u[9], u[10], u[11], u[12], u[13], u[14], u[15]);
    }
    return !strcasecmp(uuid, value);
}

static int find_device(enum selector key, const char *value, char *path) {
    size_t len = strlen(value);
    if (!len || (key == LABEL ? len > 16 : len != 36 && !(key == PARTUUID && len == 11))) return EINVAL;
    DIR *devices = opendir("/dev");
    if (!devices) return errno;
    int result = ENOENT;
    struct dirent *entry;
    while ((entry = readdir(devices))) {
        if (entry->d_type != DT_BLK) continue;
        char candidate[144];
        snprintf(candidate, sizeof(candidate), "/dev/%s", entry->d_name);
        int match = match_device(key, value, entry->d_name, candidate);
        if (match < 0) { result = -match; break; }
        if (!match) continue;
        if (!result) { result = EEXIST; break; }
        strcpy(path, candidate);
        result = 0;
    }
    closedir(devices);
    return result;
}

static int do_mount(struct mntent *entry, int automatic) {
    const char *source = entry->mnt_fsname;
    char device[144];
    int error = 0;
    if (!strcmp(entry->mnt_type, "ext2")) {
        if (!strncmp(source, "LABEL=", 6)) error = find_device(LABEL, source + 6, device);
        else if (!strncmp(source, "UUID=", 5)) error = find_device(UUID, source + 5, device);
        else if (!strncmp(source, "PARTUUID=", 9)) error = find_device(PARTUUID, source + 9, device);
        else device[0] = 0;
        if (!error && device[0]) source = device;
    }
    unsigned long flags = hasmntopt(entry, "ro") ? MS_RDONLY : 0;
    if (!error && mount(source, entry->mnt_dir, entry->mnt_type, flags, NULL) != 0) error = errno;
    if (!error) return 0;
    int optional = automatic && hasmntopt(entry, "nofail");
    if (automatic && error == EBUSY) {
        /* getmntent uses a single static buffer, also used by the fstab loop. */
        FILE *mounted = fopen("/proc/mounts", "r");
        if (mounted) {
            char line[512], prefix[320];
            snprintf(prefix, sizeof(prefix), "%s %s %s %s ", source, entry->mnt_dir,
                     entry->mnt_type, flags ? "ro" : "rw");
            while (fgets(line, sizeof(line), mounted)) {
                if (!strncmp(line, prefix, strlen(prefix))) { fclose(mounted); return 0; }
            }
            fclose(mounted);
        }
    }
    fprintf(stderr, "mount: %s on %s: %s\n", source, entry->mnt_dir,
            error == EEXIST ? "ambiguous device identifier" : strerror(error));
    if (automatic && !strcmp(entry->mnt_dir, "/home"))
        fprintf(stderr, "mount: using volatile /home (live mode)\n");
    return !optional;
}

int main(int argc, char *argv[]) {
    if (argc == 1) {
        FILE *table = setmntent("/proc/mounts", "r");
        if (!table) {
            perror("mount: /proc/mounts");
            return 1;
        }
        struct mntent *entry;
        while ((entry = getmntent(table)) != NULL)
            printf("%s on %s type %s (%s)\n", entry->mnt_fsname, entry->mnt_dir,
                   entry->mnt_type, entry->mnt_opts);
        endmntent(table);
        return 0;
    }

    if (argc == 2 && strcmp(argv[1], "-a") == 0) {
        FILE *table = setmntent("/etc/fstab", "r");
        if (!table) {
            perror("mount -a: /etc/fstab");
            return 1;
        }
        int status = 0;
        struct mntent *entry;
        while ((entry = getmntent(table)) != NULL) {
            if (!strcmp(entry->mnt_fsname, "none") || !strcmp(entry->mnt_type, "swap") ||
                hasmntopt(entry, "noauto")) continue;
            if (do_mount(entry, 1)) status = 1;
        }
        endmntent(table);
        return status;
    }

    char *source = NULL, *target = NULL, *type = "ext2", *options = "ro";
    for (int i = 1; i < argc; ++i) {
        if (!strcmp(argv[i], "-t") && i + 1 < argc) type = argv[++i];
        else if (!strcmp(argv[i], "-o") && i + 1 < argc) options = argv[++i];
        else if (!source) source = argv[i];
        else if (!target) target = argv[i];
        else {
            fprintf(stderr, "usage: %s [-t type] [-o options] source target\n", argv[0]);
            return 1;
        }
    }
    if (!source || !target) {
        fprintf(stderr, "usage: %s [-t type] [-o options] source target\n", argv[0]);
        return 1;
    }
    struct mntent entry = {source, target, type, options, 0, 0};
    return do_mount(&entry, 0);
}
