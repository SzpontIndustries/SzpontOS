/* Live installer command-line interface. */
#include <SzpontSession/zone_catalog.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <SzpontInstall/szpontinstall.h>
#include "install_interactive.h"

/* Both size and start count 512-byte units, even on 4Kn disks. */
static const char *iec(uint64_t blocks, char out[32]) {
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    if (!blocks) return "unknown";
    unsigned long bytes = blocks * 512, scale = 1;
    int unit = 0;
    while (bytes / scale >= 1024) {
        scale *= 1024;
        unit++;
    }
    unsigned long tenths = (bytes % scale * 10 + scale / 2) / scale;
    unsigned long whole = bytes / scale + tenths / 10;
    if (tenths % 10) snprintf(out, 32, "%lu.%lu %s", whole, tenths, units[unit]);
    else snprintf(out, 32, "%lu %s", whole, units[unit]);
    return out;
}

static void print_device(const device_t *d) {
    char size[32], start[32];
    printf("%s/dev/%s  %s  %s  sector=", d->is_partition ? "  |- " : "", d->name,
           iec(d->size, size), d->mode);
    if (d->sector) printf("%lu B", (unsigned long)d->sector);
    else printf("unknown");
    printf("  mounted=%s", d->mounted);
    if (d->is_partition) {
        if (d->partition) printf("  partition=%lu", (unsigned long)d->partition);
        else printf("  partition=unknown");
        printf("  start=%s\n     PARTUUID=%s\n", iec(d->start, start), d->partuuid[0] ? d->partuuid : "unknown");
    } else {
        printf("  partition_table=%s  model=%s\n", d->table, d->model[0] ? d->model : "unknown");
    }
}

static int show_list(const device_t *list, int count, const char *disk) {
    bool found = false;
    for (int i = 0; i < count; i++) {
        if (list[i].is_partition || (disk && strcmp(disk + 5, list[i].name))) continue;
        found = true;
        print_device(&list[i]);
        if (!strcmp(list[i].table, "stale")) {
            puts("  Partition information is stale; reboot to rescan.");
            continue;
        }
        bool children = false;
        for (int j = 0; j < count; j++) {
            if (list[j].disk != &list[i]) continue;
            print_device(&list[j]);
            children = true;
        }
        if (!children) puts("  No partitions detected; disk contents unknown.");
    }
    if (disk && !found) {
        fprintf(stderr, "szpontinstall: disk not found: %s (use --list for whole disks)\n", disk);
        return 1;
    }
    if (!found) puts("No disks detected.");
    if (!disk) {
        for (int i = 0; i < count; i++) {
            if (list[i].is_partition && !list[i].disk) {
                puts("Parent disk unavailable:");
                print_device(&list[i]);
            }
        }
    }
    return 0;
}

static const char *io_error(gpt_io_result_t result) {
    switch (result) {
    case GPT_IO_OK: return NULL;
    case GPT_IO_INVALID_PLAN: return "invalid GPT plan or metadata";
    case GPT_IO_INVALID_IMAGE: return "invalid GPT image";
    case GPT_IO_INVALID_ACCESS: return "invalid disk access mode";
    case GPT_IO_INVALID_DEVICE: return "invalid block device";
    case GPT_IO_RESERVATION_FAILED: return "cannot verify disk reservation";
    case GPT_IO_GEOMETRY_MISMATCH: return "reserved disk geometry differs from plan";
    case GPT_IO_BACKUP_TABLE: return "backup GPT table write failed";
    case GPT_IO_BACKUP_HEADER: return "backup GPT header write failed";
    case GPT_IO_BACKUP_SYNC: return "backup GPT sync failed";
    case GPT_IO_PRIMARY_TABLE: return "primary GPT table write failed";
    case GPT_IO_PRIMARY_HEADER: return "primary GPT header write failed";
    case GPT_IO_MBR: return "protective MBR write failed";
    case GPT_IO_PRIMARY_SYNC: return "primary GPT sync failed";
    case GPT_IO_PRIMARY_READ: return "primary GPT/MBR verification read failed";
    case GPT_IO_PRIMARY_MISMATCH: return "primary GPT/MBR verification mismatch";
    case GPT_IO_BACKUP_READ: return "backup GPT verification read failed";
    case GPT_IO_BACKUP_MISMATCH: return "backup GPT verification mismatch";
    }
    return "unknown GPT I/O error";
}

static const char *fat32_error(fat32_result_t result) {
    switch (result) {
    case FAT32_OK: return NULL;
    case FAT32_INVALID_PLAN: return "FAT32: invalid ESP layout";
    case FAT32_CLUSTER_COUNT: return "FAT32: cluster count out of range";
    case FAT32_INVALID_TARGET: return "FAT32: invalid disk access or geometry";
    case FAT32_RESERVATION_FAILED: return "FAT32: cannot verify disk reservation";
    case FAT32_NO_MEMORY: return "FAT32: out of memory";
    case FAT32_WRITE: return "FAT32: metadata write failed";
    case FAT32_SYNC: return "FAT32: metadata sync failed";
    case FAT32_EARLY_READ: return "FAT32: metadata verification read failed before boot sector write";
    case FAT32_EARLY_MISMATCH: return "FAT32: metadata mismatch before boot sector write";
    case FAT32_BOOT_WRITE: return "FAT32: boot sector write failed";
    case FAT32_BOOT_SYNC: return "FAT32: boot sector sync failed";
    case FAT32_READ: return "FAT32: final verification read failed";
    case FAT32_MISMATCH: return "FAT32: final verification mismatch";
    }
    return "FAT32: unknown error";
}

static const char *ext2_error(ext2_result_t result) {
    switch (result) {
    case EXT2_OK: return NULL;
    case EXT2_INVALID_PLAN: return "Ext2: invalid root partition layout";
    case EXT2_INVALID_GEOMETRY: return "Ext2: invalid filesystem geometry";
    case EXT2_OVERFLOW: return "Ext2: geometry overflow";
    case EXT2_SHORT_BUFFER: return "Ext2: metadata buffer too small";
    case EXT2_INVALID_TARGET: return "Ext2: invalid disk target";
    case EXT2_INVALID_ACCESS: return "Ext2: invalid disk access mode";
    case EXT2_RESERVATION_FAILED: return "Ext2: cannot verify disk reservation";
    case EXT2_GEOMETRY_MISMATCH: return "Ext2: reserved disk geometry differs from plan";
    case EXT2_NO_MEMORY: return "Ext2: out of memory";
    case EXT2_ENTROPY: return "Ext2: cannot generate filesystem UUID";
    case EXT2_WRITE: return "Ext2: metadata write failed";
    case EXT2_SYNC: return "Ext2: metadata sync failed";
    case EXT2_READ: return "Ext2: verification read failed";
    case EXT2_MISMATCH: return "Ext2: verification mismatch";
    }
    return "Ext2: unknown error";
}

static const char *esp_error(esp_result_t result) {
    switch (result) {
    case ESP_OK: return NULL;
    case ESP_INVALID_FILES: return "ESP: invalid boot file set";
    case ESP_NO_SPACE: return "ESP: boot files exceed available space";
    case ESP_NO_MEMORY: return "ESP: out of memory";
    case ESP_INVALID_TARGET: return "ESP: invalid disk access or geometry";
    case ESP_RESERVATION_FAILED: return "ESP: cannot verify disk reservation";
    case ESP_NOT_EMPTY: return "ESP: fresh FAT32 metadata mismatch";
    case ESP_SOURCE_READ: return "ESP: boot source read failed";
    case ESP_WRITE: return "ESP: boot file or metadata write failed";
    case ESP_SYNC: return "ESP: sync failed";
    case ESP_READ: return "ESP: verification read failed";
    case ESP_MISMATCH: return "ESP: verification mismatch";
    }
    return "ESP: unknown error";
}

static void print_capacity(const install_result_t *full) {
    printf("Ext2 geometry: block_size=%u blocks=%u groups=%u inodes_per_group=%u\n",
           INSTALL_EXT2_BLOCK, full->geometry.blocks, full->geometry.groups, full->geometry.inodes_per_group);
    printf("Ext2 blocks: required=%lu available=%lu (excluding 5%% root reserve)\n",
           (unsigned long)full->requirements.blocks, (unsigned long)full->available_blocks);
    printf("Ext2 inodes: required=%lu available=%u\n",
           (unsigned long)full->requirements.inodes, full->geometry.free_inodes);
}

static void print_preflight_ready(const char *disk, layout_t plan,
                                  const install_result_t *full) {
    printf("Preflight: %s\n", disk);
    printf("Disk geometry: logical_sector=%lu B capacity=%lu bytes (%lu logical sectors)\n",
           (unsigned long)plan.sector, (unsigned long)(plan.total * plan.sector), (unsigned long)plan.total);
    if (plan.home_end) printf("GPT plan: ESP=[%lu,%lu) root=[%lu,%lu) home=[%lu,%lu) LBA\n",
        plan.esp_start, plan.root_start, plan.root_start, plan.root_end, plan.root_end, plan.home_end);
    else printf("GPT plan: ESP=[%lu,%lu) root=[%lu,%lu) LBA\n",
           (unsigned long)plan.esp_start, (unsigned long)plan.root_start,
           (unsigned long)plan.root_start, (unsigned long)plan.root_end);
    print_capacity(full);
    puts("UEFI resources: valid; ESP capacity sufficient.");
    puts("Installation ready. No disk changes made.");
}

static void progress(void *context, const install_result_t *r, uint64_t bytes, unsigned done, unsigned total) {
    const install_request_t *request = context;
    if (r->repairing || r->reinstalling) {
        if (!done) puts(install_stage_name(r->stage));
        return;
    }
    bool verify = r->stage == STAGE_VERIFY || r->stage == STAGE_VERIFY_COMMIT;
    switch (r->stage) {
    case STAGE_SOURCE:
        if (request->mode == INSTALL_VERIFY || request->mode == INSTALL_VERIFY_ALL)
            puts("Checking the current ISO manifest and live files...");
        else if (request->disk) puts("Verifying live system files before disk preparation...");
        break;
    case STAGE_GPT:
        if (request->mode != INSTALL_WRITE_GPT) puts("GPT: writing and verifying partition table...");
        break;
    case STAGE_FAT32: puts("FAT32: formatting and verifying ESP..."); break;
    case STAGE_EXT2: puts(r->plan.home_end ? "Ext2: formatting and verifying root and home partitions..." :
                          "Ext2: formatting and verifying root partition..."); break;
    case STAGE_ESP: puts("ESP: installing and verifying UEFI boot files..."); break;
    case STAGE_COPY:
    case STAGE_VERIFY:
        if (done) printf("%s: %u/%u entries\n", verify ? "Verified" : "Copied", done, total);
        else {
            if (!verify) printf("Root: %s PARTUUID=%s\n", r->root_path, r->partuuid);
            if (!verify && *r->home_path) printf("Home: %s PARTUUID=%s\n", r->home_path, r->home_partuuid);
            printf("%s %lu bytes on %s...\n", verify ? "Verifying" : "Deploying", (unsigned long)bytes, r->root_path);
        }
        break;
    case STAGE_COMMIT:
    case STAGE_VERIFY_COMMIT:
        printf("%s installation commit on %s...\n", verify ? "Verifying" : "Writing", r->root_path);
        break;
    default: break;
    }
}

static const char *publication_error(install_publication_t publication) {
    switch (publication) {
    case PUBLICATION_EXISTING: return "Existing partition nodes cannot be replaced live.";
    case PUBLICATION_FAILED: return "Live partition rescan failed.";
    case PUBLICATION_UNREADABLE: return "Cannot rediscover partitions in SysFS.";
    case PUBLICATION_MISMATCH: return "Published partitions do not match the verified GPT plan.";
    default: return NULL;
    }
}

static const char *esp_diagnostic(const install_esp_result_t *esp) {
    switch (esp->check.error) {
    case INSTALL_OPEN: return "ESP: cannot open disk for reading";
    case INSTALL_CLOSE: return "ESP: close failed after reading disk";
    case INSTALL_ESP_ERROR:
        if (esp->cause == ESP_MISMATCH)
            return esp->mismatch ? "ESP: file content mismatch" : "ESP: FAT32 metadata mismatch";
        if (esp->cause != ESP_SOURCE_READ) return esp_error(esp->cause);
        /* fall through */
    case INSTALL_BOOT_SOURCE: return "ESP: cannot verify boot resources from the current ISO";
    default: return esp->check.detail;
    }
}

static const char *diagnostic(const install_result_t *r, install_mode_t mode) {
    if (mode == INSTALL_VERIFY_ESP && r->esp.check.status != CHECK_NOT_RUN)
        return esp_diagnostic(&r->esp);
    switch (r->error) {
    case INSTALL_OK: return NULL;
    case INSTALL_PERMISSION: return "installation requires root (EUID 0)";
    case INSTALL_ENUMERATION: return r->stage == STAGE_PLAN ? "cannot enumerate " BLOCK_ROOT
                                      : "cannot revalidate existing partition nodes under reservation";
    case INSTALL_NOT_FOUND: return "disk not found";
    case INSTALL_EXISTING_NODES: return "existing partition nodes; installation requires a fresh disk";
    case INSTALL_TARGET: return r->stage == STAGE_TARGET ? "private mountpoint unavailable" : "cannot prepare private mountpoint";
    case INSTALL_SOURCE: return "live system source verification failed";
    case INSTALL_BOOT_SOURCE: return "UEFI boot source verification failed";
    case INSTALL_OPEN: return "cannot open disk for reading and writing";
    case INSTALL_RESERVATION: return "cannot reserve whole disk for exclusive writing";
    case INSTALL_CHANGED: return r->stage == STAGE_PREFLIGHT ? "disk metadata changed during preparation"
                                                            : "disk metadata changed while acquiring reservation";
    case INSTALL_METADATA: return "cannot establish installation metadata";
    case INSTALL_VERIFICATION: return "installed system verification failed";
    case INSTALL_UNSAFE: return "disk contents or identity are inconclusive";
    case INSTALL_CAPACITY: return "system does not fit on Ext2; disk was not modified";
    case INSTALL_GPT_IO: return io_error(r->cause.gpt);
    case INSTALL_FAT32_ERROR: return fat32_error(r->cause.fat32);
    case INSTALL_EXT2_ERROR: return ext2_error(r->cause.ext2);
    case INSTALL_ESP_ERROR: return esp_error(r->cause.esp);
    case INSTALL_PUBLICATION: return publication_error(r->publication);
    case INSTALL_CLOSE: return mode == INSTALL_WRITE_GPT ? "close failed after verified GPT write; reboot to rescan"
                                                       : "close failed after formatting; disk modified, reboot to rescan";
    case INSTALL_DEPLOYMENT: return "deployment incomplete; disk modified";
    case INSTALL_CLEANUP: return "private mountpoint cleanup failed";
    default: return r->detail ? r->detail : "invalid installation request";
    }
}

static void inventory_warning(const char *path) {
    if (path) fprintf(stderr, "szpontinstall: cannot read %s\n", path);
    else fprintf(stderr, "szpontinstall: skipping invalid device name\n");
}

static const char *inspection_message(install_inspection_t result) {
    switch (result) {
    case INSPECT_UNRECOGNIZED: return "No recognized partition table; disk contents unknown.";
    case INSPECT_OTHER_LAYOUT: return "No matching SzpontOS GPT layout.";
    case INSPECT_COMMITTED: return "Root fstab and installation commit match PARTUUID. Bootability not verified.";
    case INSPECT_NO_COMMIT: return "Root fstab matches; no commit marker. An interrupted installation is possible but not proven.";
    case INSPECT_INVALID_COMMIT: return "Inconsistent metadata: invalid installation commit marker.";
    case INSPECT_INVALID_FSTAB: return "Inconsistent metadata: missing or invalid fstab root entry.";
    case INSPECT_INVALID_ETC: return "Inconsistent metadata: /etc must be a real directory owned by root:root with no group or other write access.";
    default: return "Inspection inconclusive.";
    }
}

static void print_inspection(const install_request_t *request, const install_result_t *r) {
    bool verify = request->mode == INSTALL_VERIFY || request->mode == INSTALL_VERIFY_ALL;
    bool bad_fstab = r->fstab == FSTAB_MISSING || r->fstab == FSTAB_INVALID;
    printf("%s: %s\n", request->disk, verify && r->inspection == INSPECT_NO_COMMIT
           ? "Root fstab matches; no commit marker. Installation is uncommitted."
           : inspection_message(r->inspection));
    if (r->inspection == INSPECT_INVALID_COMMIT && bad_fstab)
        puts(inspection_message(INSPECT_INVALID_FSTAB));
    if (verify && bad_fstab)
        puts("File comparison requires a matching root entry in /etc/fstab.");
}

static void print_inspection_next_step(const char *disk, const install_result_t *r) {
    switch (r->inspection) {
    case INSPECT_UNRECOGNIZED:
    case INSPECT_OTHER_LAYOUT:
        puts("Next step: Identify the disk contents and back up your data.");
        break;
    case INSPECT_COMMITTED:
    case INSPECT_NO_COMMIT:
    case INSPECT_INVALID_COMMIT:
        if (r->fstab == FSTAB_VALID) {
            printf("Next step: For a CLI installation: szpontinstall --verify-all --disk %s\n", disk);
            printf("For a desktop installation, use the full ISO: szpontinstall --verify-all --disk %s --profile desktop\n", disk);
            break;
        }
        /* A bad commit marker can also hide a missing or invalid fstab. */
        /* fall through */
    case INSPECT_INVALID_ETC:
    case INSPECT_INVALID_FSTAB:
        puts("Next step: Back up your data and check /etc, the commit marker and /etc/fstab.");
        break;
    case INSPECT_UNKNOWN:
        break;
    }
}

static void print_files(install_files_t files) {
    if (files == FILES_MATCH) puts("Required files match the current ISO manifest.");
    else if (files == FILES_FAILED)
        puts("File verification against the current ISO failed. This alone does not prove disk damage.");
    else if (files == FILES_IO) puts("I/O error verifying required files against the current ISO.");
    else puts("Files not checked against the current ISO.");
}

static const char *check_status(install_check_t status) {
    switch (status) {
    case CHECK_MATCH: return "match";
    case CHECK_MISMATCH: return "mismatch";
    case CHECK_ERROR: return "error";
    default: return "not run";
    }
}

static void print_recovery(const install_result_t *r) {
    install_check_t esp = r->esp.check.status, root = r->root.check.status;
    if ((esp != CHECK_MATCH && esp != CHECK_MISMATCH) ||
        (root != CHECK_MATCH && root != CHECK_MISMATCH)) return;

    const char *area;
    if (r->root.inspection == INSPECT_NO_COMMIT || r->root.inspection == INSPECT_INVALID_COMMIT) {
        area = esp == CHECK_MISMATCH ? "ESP and uncommitted Ext2 installation" : "uncommitted Ext2 installation";
    } else if (root == CHECK_MISMATCH) {
        area = esp == CHECK_MISMATCH ? "metadata and files on both ESP and Ext2" : "Ext2 metadata and files";
    } else if (esp == CHECK_MISMATCH) {
        area = "ESP metadata and boot files";
    } else {
        if (r->root.inspection == INSPECT_COMMITTED && r->root.files == FILES_MATCH)
            puts("Recovery: Try a UEFI boot without the ISO. Bootability is not guaranteed.");
        return;
    }
    printf("Recovery: Back up your data. Use the original installation ISO to check the %s.\n", area);
}

static void print_checks(const install_request_t *request, const install_result_t *r) {
    const install_esp_result_t *esp = &r->esp;
    const install_root_result_t *root = &r->root;
    printf("%s: ESP: %s\n", request->disk, check_status(esp->check.status));
    if (esp->check.error)
        fprintf(stderr, "szpontinstall: %s%s%s\n", esp_diagnostic(esp), esp->mismatch ? ": " : "",
                esp->mismatch ? esp->mismatch : "");
    printf("%s: Ext2: %s\n", request->disk, check_status(root->check.status));
    if (root->inspection != INSPECT_UNKNOWN) {
        print_inspection(request, r);
        print_files(root->files);
    } else if (root->check.error) {
        const char *reason = root->check.detail;
        if (root->check.error == INSTALL_SOURCE) reason = "source verification failed";
        if (root->check.error == INSTALL_TARGET) reason = "cannot prepare private mountpoint";
        if (root->check.error == INSTALL_CLEANUP) reason = "private mountpoint cleanup failed";
        fprintf(stderr, "szpontinstall: Ext2: %s\n", reason ? reason : "inspection failed");
    }
}

static void print_verification_summary(const install_request_t *request) {
    bool desktop = request->profile == PROFILE_DESKTOP;
    printf("Verification passed: %s, profile %s, %s.%s\n", request->disk, desktop ? "desktop" : "cli",
           request->mode == INSTALL_VERIFY_ALL ? "ESP and Ext2 match" : "Ext2 only",
           desktop ? "" : " Desktop-only files were not checked.");
}

static int run(install_request_t request, const char *option) {
    install_mode_t mode = request.mode;
    install_account_t account;
    if ((mode == INSTALL_DEPLOY || mode == INSTALL_UEFI) && !geteuid()) {
        if (!install_prompt_account(&account)) return 1;
        request.account = &account;
    }
    if (mode == INSTALL_VERIFY || mode == INSTALL_VERIFY_ALL)
        printf("File comparison profile: %s\n", request.profile == PROFILE_DESKTOP ? "desktop" : "cli");
    install_result_t r = install_run(&request, progress, &request);
    const char *disk = request.disk;
    layout_t p = r.plan;
    bool preflight = mode == INSTALL_PREFLIGHT;
    if (mode == INSTALL_VERIFY_SOURCE) {
        if (r.error) return 1;
        puts("Live system files and UEFI boot assets verified.");
        return 0;
    }
    if (r.error == INSTALL_PERMISSION) {
        fprintf(stderr, "szpontinstall: %s requires root (EUID 0)\n", option);
        return 1;
    }
    if (mode == INSTALL_VERIFY_ALL) {
        print_checks(&request, &r);
        print_recovery(&r);
        if (!r.error) print_verification_summary(&request);
        if (r.esp.check.status != CHECK_NOT_RUN) return r.error ? 1 : 0;
    }
    if (r.error == INSTALL_SOURCE) {
        fprintf(stderr, "szpontinstall: source verification failed; target %s was not modified\n", disk);
        return 1;
    }
    if (mode == INSTALL_VERIFY && (!r.error || r.error == INSTALL_VERIFICATION)) {
        print_inspection(&request, &r);
        print_files(r.files);
        if (!r.error) print_verification_summary(&request);
        return r.error ? 1 : 0;
    }
    if (r.error) {
        const char *error = diagnostic(&r, mode);
        const char *path = r.inventory_path[0] ? r.inventory_path : r.esp_mismatch;
        if (r.state == DISK_INCOMPLETE && r.stage == STAGE_GPT)
            fprintf(stderr, "szpontinstall: %s: possible partial GPT write; no rollback. Reboot to rescan.\n", disk);
        if (r.stage == STAGE_FAT32 || r.stage == STAGE_EXT2 || r.stage == STAGE_ESP)
            fprintf(stderr, "szpontinstall: %s: GPT written; filesystems may be partially modified. "
                            "No rollback. Reboot to rescan.\n", disk);
        if (preflight) {
            fprintf(stderr, "szpontinstall: Preflight refused for %s: %s%s%s; no disk changes made\n",
                    disk, error, path ? ": " : "", path ? path : "");
            install_existing_nodes_hint(disk, &r);
            return 1;
        }
        fprintf(stderr, "szpontinstall: %s: %s%s%s\n", disk, error, path ? ": " : "", path ? path : "");
        if (r.error == INSTALL_ROOT && r.root_conflict_path[0] &&
            (mode == INSTALL_INSPECT || mode == INSTALL_VERIFY || mode == INSTALL_VERIFY_ESP ||
             mode == INSTALL_VERIFY_ALL)) {
            fprintf(stderr, "PARTUUID=%s: expected %s, also found on %s", r.partuuid, r.root_path, r.root_conflict_path);
            if (r.root_extra_matches) fprintf(stderr, " (additional matches: %u)", r.root_extra_matches);
            fprintf(stderr, ". Cannot uniquely select root.\n"
                            "Check devices with szpontinstall --list. With the system powered off, disconnect the "
                            "unneeded copy, then boot and retry.\n");
        }
        if (r.state == DISK_COMMITTED_PENDING)
            fprintf(stderr, "Commit published or pending verification. Do not erase. Run szpontinstall --recover-check --disk %s\n", disk);
        else if (mode == INSTALL_UEFI && r.state == DISK_INCOMPLETE)
            fprintf(stderr, "Installation incomplete. Reboot live media and run szpontinstall --recover-check --disk %s\n", disk);
        else if (mode == INSTALL_UEFI || (mode == INSTALL_DEPLOY && r.state == DISK_UNCHANGED))
            fprintf(stderr, "szpontinstall: %s\n", r.state != DISK_UNCHANGED
                    ? "installation incomplete; disk may have been modified"
                    : "installation aborted; disk was not modified");
        install_existing_nodes_hint(disk, &r);
        return 1;
    }
    if (mode == INSTALL_VERIFY_ESP) {
        printf("%s: ESP: all four boot files match the current ISO and root PARTUUID=%s. "
               "Bootability not verified.\n", disk, r.partuuid);
        return 0;
    }
    if (mode == INSTALL_INSPECT) {
        print_inspection(&request, &r);
        if (r.root_path[0]) printf("Root: %s PARTUUID=%s\n", r.root_path, r.partuuid);
        if (r.home_path[0]) printf("Home: %s PARTUUID=%s\n", r.home_path, r.home_partuuid);
        print_inspection_next_step(disk, &r);
        return 0;
    }
    if (preflight) {
        print_preflight_ready(disk, p, &r);
        return 0;
    }
    if (mode == INSTALL_UEFI) {
        puts("Installation complete. UEFI boot files and Ext2 system verified.");
        return 0;
    }
    if (mode == INSTALL_DEPLOY) {
        puts("System deployed and verified. Boot files still need to be installed; disk is not bootable yet.");
        return 0;
    }
    if (mode == INSTALL_PREPARE) {
        const char *reboot = publication_error(r.publication);
        printf("%s: disk prepared (GPT, FAT32 and Ext2 verified).\n", disk);
        if (reboot) printf("%s Reboot required before using the new partitions.\n", reboot);
        else puts(p.home_end ? "All three partitions are ready for immediate use." : "Both partitions are ready for immediate use.");
        puts("System and boot files still need to be copied. The disk is not bootable yet.");
        return 0;
    }
    if (mode == INSTALL_WRITE_GPT) {
        printf("%s: protective MBR and both GPT copies written and verified.\n", disk);
        puts("No filesystems created. Reboot to rescan partitions before using them.");
        return 0;
    }
    printf("GPT dry-run: %s  sector=%lu B  LBA ranges [start,end)\n", disk, p.sector);
    if (!strcmp(r.table, "unrecognized"))
        puts("Unrecognized contents; disk may contain data.");
    else
        printf("Existing valid partition table: %s. This layout would replace it.\n", r.table);
    puts("No writes. Overwrite safety has not been verified.");
    printf("PMBR + primary GPT  [0,%lu)\n", p.usable_start);
    printf("Alignment gap       [%lu,%lu)  %lu sectors\n", p.usable_start, p.esp_start,
           p.esp_start - p.usable_start);
    printf("1 ESP FAT32 (EF00)  [%lu,%lu)  512 MiB\n", p.esp_start, p.root_start);
    printf("2 Linux Ext2 (8300) [%lu,%lu)  %lu MiB  /%s\n", p.root_start, p.root_end,
           (p.root_end - p.root_start) * p.sector / 1048576, p.home_end ? "" : " (includes /home)");
    if (p.home_end) printf("3 Linux Ext2 (8300) [%lu,%lu)  %lu MiB  /home\n", p.root_end, p.home_end,
                           (p.home_end - p.root_end) * p.sector / 1048576);
    uint64_t end = p.home_end ? p.home_end : p.root_end;
    uint64_t free_lbas = p.usable_end - end;
    printf("Free after Ext2     [%lu,%lu)  %lu sectors (%lu B)\n", end, p.usable_end,
           free_lbas, free_lbas * p.sector);
    printf("Backup GPT          [%lu,%lu)\n", p.usable_end, p.total);
    return 0;
}

static bool confirm_disk(const char *disk) {
    printf("Type %s to confirm: ", disk);
    fflush(stdout);
    char line[64];
    char *end = fgets(line, sizeof(line), stdin) ? strchr(line, '\n') : NULL;
    if (!end) return false;
    if (end > line && end[-1] == '\r') --end;
    *end = 0;
    return !strcmp(line, disk);
}

static int recover_disk(const char *disk, install_operation_t operation) {
    install_recovery_worker_target();
    static const char *const states[] = {"unknown or conflicting", "unchanged (no installation metadata)",
        "incomplete installation", "committed and verified", "committed, cleanup pending",
        "ESP repair available", "reinstallation resumable", "fresh installation resumable",
        "fresh installation verified, commit pending", "runtime repair available",
        "reinstallation committed, ESP repair required before cleanup",
        "ESP and runtime damaged, repair ESP first",
        "fresh installation interrupted, ESP repair required",
        "empty Ext2 volumes verified, safe to finish preparation and resume copying"};
    static const char *const records[] = {"unchecked", "empty", "invalid or inconsistent", "SZKEEP02", "SZDONE02", "SZFRES01"};
    static const char *const commits[] = {"valid", "missing", "invalid", "I/O error", "unchecked"};
    device_t *devices = NULL;
    int count = install_enumerate(&devices, inventory_warning);
    if (count < 0) {
        fputs("Cannot enumerate disks. No recovery action allowed.\n", stderr);
        return 1;
    }
    install_request_t request = {.mode = INSTALL_RECOVER_CHECK, .disk = disk, .inventory_warning = inventory_warning};
    install_result_t result = install_run_checked(&request, progress, &request, devices, count);
    install_recovery_t c = result.recovery;
    printf("%s: %s (generation %lu, write generation %lu)\n", disk, states[c.state], c.generation, c.write_generation);
    if (*c.root_id) printf("ESP PARTUUID=%s\nRoot PARTUUID=%s\n", c.esp_id, c.root_id);
    if (*c.home_id) printf("Home PARTUUID=%s\n", c.home_id);
    printf("Profile: %s; commit: %s; ESP: %s; recovery record: %s\n",
           !c.profile_known ? "unknown" : c.profile == PROFILE_DESKTOP ? "desktop" : "cli",
           commits[c.commit], check_status(c.esp), records[c.record]);
    print_files(c.manifest);
    bool staged = c.state == RECOVERY_ESP_THEN_RUNTIME;
    if (c.state == RECOVERY_FRESH_ESP)
        puts("Repair only ESP with its original volume ID. Keep GPT, root, /home and deployment progress.");
    if (c.allowed == RECOVER_RUNTIME || staged) {
        if (staged) puts("Stage 1 changes only ESP. Runtime repair requires a new inspection and separate confirmation.");
        if (c.runtime.pending || c.runtime.interrupted_mount) puts("Interrupted runtime repair. Resume verification and publication.");
        install_runtime_path_t *paths = install_runtime_paths(&c);
        if (c.runtime.count && !paths) {
            fputs("Cannot resolve the complete repair plan. Disk unchanged.\n", stderr);
            free(devices);
            return 1;
        }
        printf("%sReplace on root (%u):", staged ? "Later: " : "", c.runtime.count);
        if (!c.runtime.count) printf(" verification and cleanup only");
        for (unsigned i = 0; i < c.runtime.count; ++i) printf(" %s", paths[i]);
        putchar('\n');
        free(paths);
    }
    if (c.allowed) printf("Allowed: szpontinstall %s --disk %s\n", c.allowed == RECOVER_ESP ? "--recover-esp" :
                          c.allowed == RECOVER_RUNTIME ? "--recover-runtime" :
                          c.allowed == RECOVER_RESUME ? "--recover-resume" : "--recover-cleanup", disk);
    else puts("Allowed recovery writes: none.");
    if (c.state == RECOVERY_UNCHANGED) printf("Check installation readiness: szpontinstall --preflight --disk %s\n", disk);
    if (c.state == RECOVERY_INCOMPLETE) {
        if (c.record == RECORD_FRESH) puts("Ext2 formatting incomplete or volume changed. Recovery cannot reformat it.");
        puts("Back up data before explicitly starting a new installation.");
    }
    if (c.state == RECOVERY_VERIFIED) puts("Remove the ISO and reboot.");
    if (!result.error && operation) {
        if (c.allowed != (unsigned)operation) {
            fputs("Requested recovery action is not allowed.\n", stderr);
            free(devices);
            return 1;
        }
        puts(c.state == RECOVERY_FRESH_PREPARING ? "Finish ESP if needed and resume copying with the saved account and profile. No Ext2 reformat." :
             c.state == RECOVERY_FRESH ? "Resume copying the fresh installation without repartitioning or formatting." :
             c.state == RECOVERY_FRESH_COMMIT ? "Verify and publish the fresh installation commit without copying." :
             operation == RECOVER_ESP ? "Replace only the contents of the EFI system partition." :
             operation == RECOVER_RUNTIME ? "Repair runtime only. Keep GPT, ESP, accounts, settings and /home." :
             operation == RECOVER_RESUME ? "Erase root and rebuild ESP. Keep GPT and /home." :
             "Verify the committed system and ESP and clear only the recovery record.");
        if (!confirm_disk(disk)) {
            puts("Operation cancelled. Disk unchanged.");
            free(devices);
            return 1;
        }
        request.mode = INSTALL_RECOVER_APPLY;
        request.expected_recovery = &c;
        request.confirm_recovery = disk;
        request.operation = operation;
        result = install_run_checked(&request, progress, &request, devices, count);
        if (!result.error && (result.state == DISK_RUNTIME_PENDING || result.state == DISK_FRESH_PENDING)) {
            puts(result.state == DISK_FRESH_PENDING ?
                 "ESP repaired and verified. Installation record retained. Keep the same ISO attached. Inspecting again." :
                 "ESP repaired and verified. Runtime repair still required. Keep the same ISO attached. Inspecting again.");
            free(devices);
            return recover_disk(disk, RECOVER_NONE);
        }
        if (!result.error && result.state == DISK_COMMITTED_PENDING)
            printf("ESP repaired and verified. Recovery record retained. Keep the ISO attached.\n"
                   "Inspect again: szpontinstall --recover-check --disk %s\n", disk);
        else if (!result.error) puts("Recovery verified. Remove the ISO and reboot.");
    }
    free(devices);
    if (!result.error) return 0;
    fprintf(stderr, "Recovery failed at %s: %s\n", install_stage_name(result.stage),
            result.detail ? result.detail : diagnostic(&result, request.mode));
    if (result.state == DISK_COMMITTED_PENDING) fputs("System committed. Do not format root.\n", stderr);
    return 1;
}

static int existing_system(const char *disk, bool reinstall) {
    device_t *devices = NULL;
    int count = install_enumerate(&devices, inventory_warning);
    if (count < 0) {
        fputs("Cannot enumerate disks.\n", stderr);
        return 1;
    }
    install_request_t request = {.mode = reinstall ? INSTALL_REINSTALL_CHECK : INSTALL_REPAIR_CHECK, .disk = disk};
    install_result_t r = install_run_checked(&request, progress, &request, devices, count);
    if (!r.error) {
        printf("SzpontOS %s: %s PARTUUID=%s\n", r.binding.profile == PROFILE_DESKTOP ? "Desktop" : "CLI",
               r.root_path, r.partuuid);
        if (*r.home_path) printf("Home: %s PARTUUID=%s\n", r.home_path, r.home_partuuid);
        if (reinstall && r.prepared.action == REINSTALL_FINALIZE) {
            printf("Reinstallation committed. Clear only the recovery record on %s.\n"
                   "Keep GPT, ESP, root and /home unchanged. ", disk);
        } else if (reinstall) {
            if (r.prepared.pending_accounts) puts("Preserving the verified pending account transaction.");
            printf("%s on %s: erase root %s and rebuild ESP. Keep GPT and /home read-only.\n"
                   "Preserve accounts (UID:GID), passwords and groups: %s\n",
                   r.prepared.action == REINSTALL_RESUME ? "Resume interrupted reinstall" : "Reinstall", disk, r.root_path,
                   r.prepared.accounts);
        } else printf("Rebuild only the 512 MiB FAT32 ESP on %s (LBA [%lu,%lu)). All ESP contents will be lost.\n"
               "Restore BOOTX64.EFI, kernel, initramfs and limine.conf. Preserve GPT, root and /home.\n",
               disk, (unsigned long)r.plan.esp_start, (unsigned long)r.plan.root_start);
        if (!confirm_disk(disk)) {
            puts("Operation cancelled. Disk unchanged.");
            free(devices);
            return 1;
        }
        install_binding_t binding = r.binding;
        install_reinstall_target_t prepared = r.prepared;
        if (reinstall) {
            request.mode = INSTALL_REINSTALL_KEEP_HOME;
            request.confirm_reinstall = disk;
            request.expected_reinstall = &prepared;
        } else {
            request.mode = INSTALL_REPAIR_BOOT;
            request.confirm_repair = disk;
            request.expected_binding = &binding;
        }
        r = install_run_checked(&request, progress, &request, devices, count);
    }
    free(devices);
    if (r.state == DISK_COMMITTED_PENDING) {
        fprintf(stderr, "System committed. Finalization failed at %s. Do not format root.\n"
                "Inspect again: szpontinstall --recover-check --disk %s\n",
                install_stage_name(r.stage), disk);
        return 1;
    }
    if (r.error || r.state != (reinstall ? DISK_INSTALL_VERIFIED : DISK_REPAIRED)) {
        fprintf(stderr, "%s failed at %s: %s. %s\n", reinstall ? "Reinstall" : "UEFI repair", install_stage_name(r.stage),
                r.detail ? r.detail : diagnostic(&r, request.mode),
                r.state == DISK_UNCHANGED ? "Disk unchanged." : reinstall ? "Retry with --reinstall --keep-home." : "ESP may be incomplete.");
        return 1;
    }
    puts(reinstall && r.prepared.action == REINSTALL_FINALIZE ? "Recovery record cleared and verified. Remove the ISO and reboot." :
         reinstall ? "Reinstallation verified. Remove the ISO and reboot." :
         "UEFI repair verified. Remove the ISO and run reboot to start from disk.");
    return 0;
}

static void usage(FILE *stream) {
    fprintf(stream, "Usage: szpontinstall [--list] [--disk /dev/sdX] | --help\n"
                    "       szpontinstall --verify-source [--profile cli|desktop]\n"
                    "       szpontinstall --dry-run --disk /dev/sdX\n"
                    "       szpontinstall --inspect --disk /dev/sdX\n"
                    "       szpontinstall --recover-check --disk /dev/sdX\n"
                    "       szpontinstall --recover-esp --disk /dev/sdX\n"
                    "       szpontinstall --recover-runtime --disk /dev/sdX\n"
                    "       szpontinstall --recover-resume --disk /dev/sdX\n"
                    "       szpontinstall --recover-cleanup --disk /dev/sdX\n"
                    "       szpontinstall --repair-boot /dev/sdX\n"
                    "       szpontinstall --reinstall --disk /dev/sdX --keep-home\n"
                    "       szpontinstall --verify --disk /dev/sdX [--profile cli|desktop]\n"
                    "       szpontinstall --verify-esp --disk /dev/sdX\n"
                    "       szpontinstall --verify-all --disk /dev/sdX [--profile cli|desktop]\n"
                    "       szpontinstall --preflight --disk /dev/sdX [--profile cli|desktop]\n"
                    "       szpontinstall --write-gpt --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "       szpontinstall --prepare-disk --disk /dev/sdX --confirm-erase /dev/sdX\n"
                    "       szpontinstall --deploy --disk /dev/sdX --confirm-erase /dev/sdX [--profile cli|desktop]\n"
                    "       szpontinstall --install --disk /dev/sdX --confirm-erase /dev/sdX [--profile cli|desktop]\n"
                    "       szpontinstall --interactive [--profile cli|desktop]\n"
                    "Use a whole disk from --list for /dev/sdX, e.g. /dev/nvme0n1. Repeat that exact path for --confirm-erase.\n"
                    "Default profile: cli. Desktop requires the full ISO.\n"
                    "Plan, preflight, deploy or install: --language C.UTF-8|en_US.UTF-8|pl_PL.UTF-8\n"
                    "  --keyboard us|pl --timezone IANA_NAME --hostname NAME (see --list-timezones)\n"
                    "--interactive prompts for a profile unless you specify --profile.\n"
                    "--verify-source: verify live system files and UEFI boot assets without a disk.\n"
                    "--inspect: inspect existing installation metadata with a read-only Ext2 mount.\n"
                    "--recover-check: inspect without writes. Recovery actions require typing the disk path.\n"
                    "--verify: check installation metadata and required files against this ISO read-only.\n"
                    "--verify-esp: check FAT32 and four boot files against this ISO and root PARTUUID read-only.\n"
                    "--verify-all: check ESP and Ext2 read-only against this ISO and report both results.\n"
                    "--preflight: check UEFI installation readiness without writing or reserving the disk.\n"
                    "--install (root): erase a fresh disk and verify UEFI boot files and the live system.\n"
                    "Both paths must match exactly. Destroys data.\n"
                    "--deploy (root): erase and prepare a fresh disk, copy the live system and verify it.\n"
                    "Destroys data. Does not install a bootloader.\n"
                    "--list and --dry-run read sysfs only. No options: list and help.\n"
                    "GPT: 512 MiB ESP. --root-mib N|max (default 8192), --separate-home uses the remainder.\n"
                    "--write-gpt (root): both paths must match exactly. Replaces the partition table;\n"
                    "data may be lost. Writes only protective MBR and both GPT copies, no filesystems.\n"
                    "--prepare-disk (root): both paths must match exactly. Replaces GPT and formats\n"
                    "FAT32 and Ext2, destroying data. Does not copy system or boot files.\n"
                    "Partial writes cannot be rolled back. Reboot after --write-gpt or if live\n"
                    "rescan cannot verify all new partitions (including existing partition nodes).\n"
                    "Even damaged partition attributes exclude a disk. Orphans appear only in the full list.\n"
                    "unknown = missing, unreadable or invalid field; model and PARTUUID are optional.\n"
                    "Sizes and starts use 512-byte units, displayed in IEC units. Read errors go to stderr.\n"
                    "ro = read-only, rw = writable. mounted=1 includes read-only mounts and child partitions.\n"
                    "gpt-degraded = one valid copy at boot. Neither mounted=0 nor a lack of partitions\n"
                    "proves a disk is empty or safe to install on.\n"
                    "Exit: 0 success (even with unknown list fields), 1 failure or refusal, 2 invalid arguments.\n");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--list-timezones")) {
        size_t count;
        zone_record_t *zones = zone_catalog_load("", &count);
        if (!zones) { fputs("Cannot read time zone catalog.\n", stderr); return 1; }
        for (size_t i = 0; i < count; ++i) puts(zones[i].name);
        free(zones);
        return 0;
    }
    if (argc == 3 && !strcmp(argv[1], "--repair-boot")) return existing_system(argv[2], false);
    if (argc == 5 && !strcmp(argv[1], "--reinstall") && !strcmp(argv[2], "--disk") &&
        !strcmp(argv[4], "--keep-home")) return existing_system(argv[3], true);
    const char *disk = NULL, *confirm = NULL;
    install_mode_t mode = 0;
    install_operation_t operation = RECOVER_NONE;
    layout_options_t layout = {0};
    bool list = false, interactive = false, profile_set = false, help = false;
    install_profile_t profile = PROFILE_CLI;
    install_config_t config = install_config_defaults();
    struct { const char *option; char *value; size_t capacity; bool seen; } fields[] = {
        {"--language", config.language, sizeof(config.language), false},
        {"--keyboard", config.keyboard, sizeof(config.keyboard), false},
        {"--timezone", config.timezone, sizeof(config.timezone), false},
        {"--hostname", config.hostname, sizeof(config.hostname), false}
    };
    bool configured = false;
    for (int i = 1; i < argc; i++) {
        unsigned j = 0;
        while (j < sizeof(fields) / sizeof(*fields) && strcmp(argv[i], fields[j].option)) ++j;
        if (j < sizeof(fields) / sizeof(*fields)) {
            if (fields[j].seen || ++i == argc || strlen(argv[i]) >= fields[j].capacity) {
                fprintf(stderr, "szpontinstall: invalid or duplicate %s\n", fields[j].option);
                return 2;
            }
            configured = fields[j].seen = true;
            strcpy(fields[j].value, argv[i]);
            continue;
        }
        if (!strcmp(argv[i], "--root-mib")) {
            if (layout.root_mib || layout.use_all || ++i == argc || !install_parse_root(argv[i], &layout)) {
                fprintf(stderr, "szpontinstall: specify --root-mib once with a positive MiB count or max\n");
                return 2;
            }
        } else if (!strcmp(argv[i], "--separate-home") && !layout.separate_home) {
            layout.separate_home = true;
        } else if (!strcmp(argv[i], "--profile")) {
            if (profile_set) {
                fprintf(stderr, "szpontinstall: duplicate --profile; specify it only once\n");
                return 2;
            }
            if (i + 1 == argc || !argv[i + 1][0] || !strncmp(argv[i + 1], "--", 2)) {
                fprintf(stderr, "szpontinstall: missing value for --profile; use --profile cli or --profile desktop\n");
                return 2;
            }
            const char *value = argv[++i];
            if (!strcmp(value, "desktop")) profile = PROFILE_DESKTOP;
            else if (strcmp(value, "cli")) {
                fprintf(stderr, "szpontinstall: unknown profile '%s'; use --profile cli or --profile desktop\n", value);
                return 2;
            }
            profile_set = true;
        } else if (!strcmp(argv[i], "--help") && !help) {
            help = true;
        } else if (!strcmp(argv[i], "--interactive") && !interactive) {
            interactive = true;
        } else if (!strcmp(argv[i], "--verify-source") && !mode && !list) {
            mode = INSTALL_VERIFY_SOURCE;
        } else if (!strcmp(argv[i], "--dry-run") && !mode && !list) {
            mode = INSTALL_PLAN;
        } else if (!strcmp(argv[i], "--inspect") && !mode && !list) {
            mode = INSTALL_INSPECT;
        } else if (!mode && !list && (!strcmp(argv[i], "--recover-check") || !strcmp(argv[i], "--recover-esp") ||
                   !strcmp(argv[i], "--recover-runtime") || !strcmp(argv[i], "--recover-resume") || !strcmp(argv[i], "--recover-cleanup"))) {
            mode = INSTALL_RECOVER_CHECK;
            if (!strcmp(argv[i], "--recover-esp")) operation = RECOVER_ESP;
            if (!strcmp(argv[i], "--recover-runtime")) operation = RECOVER_RUNTIME;
            if (!strcmp(argv[i], "--recover-resume")) operation = RECOVER_RESUME;
            if (!strcmp(argv[i], "--recover-cleanup")) operation = RECOVER_CLEANUP;
        } else if (!strcmp(argv[i], "--verify") && !mode && !list) {
            mode = INSTALL_VERIFY;
        } else if (!strcmp(argv[i], "--verify-esp") && !mode && !list) {
            mode = INSTALL_VERIFY_ESP;
        } else if (!strcmp(argv[i], "--verify-all") && !mode && !list) {
            mode = INSTALL_VERIFY_ALL;
        } else if (!strcmp(argv[i], "--preflight") && !mode && !list) {
            mode = INSTALL_PREFLIGHT;
        } else if (!strcmp(argv[i], "--list") && !mode && !list) {
            list = true;
        } else if (!strcmp(argv[i], "--write-gpt") && !mode && !list) {
            mode = INSTALL_WRITE_GPT;
        } else if (!strcmp(argv[i], "--prepare-disk") && !mode && !list) {
            mode = INSTALL_PREPARE;
        } else if (!strcmp(argv[i], "--deploy") && !mode && !list) {
            mode = INSTALL_DEPLOY;
        } else if (!strcmp(argv[i], "--install") && !mode && !list) {
            mode = INSTALL_UEFI;
        } else if (!strcmp(argv[i], "--confirm-erase") && !confirm && i + 1 < argc) {
            confirm = argv[++i];
        } else if (!strcmp(argv[i], "--disk") && !disk && i + 1 < argc &&
                   !strncmp(argv[i + 1], "/dev/", 5) && install_valid_name(argv[i + 1] + 5)) {
            disk = argv[++i];
        } else {
            fprintf(stderr, "szpontinstall: invalid argument: %s\n", argv[i]);
            usage(stderr);
            return 2;
        }
    }
    const char *error = install_config_error(&config);
    if (error || (configured && (help || interactive || (mode != INSTALL_PLAN && mode != INSTALL_PREFLIGHT &&
                                                         mode != INSTALL_DEPLOY && mode != INSTALL_UEFI)))) {
        fprintf(stderr, "szpontinstall: %s\n", error ? error : "settings require a planning or installation mode");
        return 2;
    }
    if ((layout.root_mib || layout.use_all || layout.separate_home) &&
        (interactive || help || mode == INSTALL_RECOVER_CHECK ||
         (mode != INSTALL_PLAN && mode != INSTALL_PREFLIGHT && mode < INSTALL_WRITE_GPT))) {
        fprintf(stderr, "szpontinstall: layout options require a planning or installation mode\n");
        return 2;
    }
    bool supports_profile = interactive || mode == INSTALL_VERIFY_SOURCE || mode == INSTALL_PREFLIGHT ||
                            mode == INSTALL_DEPLOY || mode == INSTALL_UEFI || mode == INSTALL_VERIFY ||
                            mode == INSTALL_VERIFY_ALL;
    if (profile_set && (help || !supports_profile)) {
        fprintf(stderr, "szpontinstall: --profile is not supported in this mode; remove --profile and its value\n");
        return 2;
    }
    if (help) {
        usage(argc == 2 ? stdout : stderr);
        return argc == 2 ? 0 : 2;
    }
    if (interactive) {
        if (list || mode || disk || confirm) { usage(stderr); return 2; }
        return install_interactive(profile_set ? &profile : NULL, inventory_warning, diagnostic);
    }
    if (mode == INSTALL_VERIFY_SOURCE) {
        if (disk || confirm) { usage(stderr); return 2; }
        return run((install_request_t){.mode = mode, .profile = profile}, "--verify-source");
    }
    bool commit = mode == INSTALL_WRITE_GPT || mode == INSTALL_PREPARE || mode == INSTALL_DEPLOY || mode == INSTALL_UEFI;
    const char *option = mode == INSTALL_UEFI ? "--install" : mode == INSTALL_DEPLOY ? "--deploy" :
                         mode == INSTALL_PREPARE ? "--prepare-disk" : "--write-gpt";
    if (confirm && !commit) {
        fprintf(stderr, "szpontinstall: --confirm-erase is only valid for destructive operations\n");
        return 2;
    }
    if (commit && (!disk || !confirm || strcmp(disk, confirm))) {
        fprintf(stderr, "szpontinstall: %s requires matching --disk and --confirm-erase paths\n", option);
        return 2;
    }
    if (mode && !disk) {
        fprintf(stderr, "szpontinstall: %s requires --disk /dev/sdX\n",
                mode == INSTALL_PREFLIGHT ? "--preflight" : mode == INSTALL_INSPECT ? "--inspect" :
                mode == INSTALL_VERIFY ? "--verify" : mode == INSTALL_VERIFY_ESP ? "--verify-esp" :
                mode == INSTALL_VERIFY_ALL ? "--verify-all" : mode == INSTALL_RECOVER_CHECK ? "recovery" : "--dry-run");
        return 2;
    }
    if (mode == INSTALL_RECOVER_CHECK) return recover_disk(disk, operation);
    if (mode) return run((install_request_t){.mode = mode, .disk = disk, .confirm_erase = confirm,
                                             .inventory_warning = inventory_warning, .profile = profile, .layout = layout,
                                             .config = &config}, option);
    device_t *devices;
    int count = install_enumerate(&devices, inventory_warning);
    if (count < 0) {
        fprintf(stderr, "szpontinstall: cannot enumerate %s\n", BLOCK_ROOT);
        return 1;
    }
    int status = show_list(devices, count, disk);
    free(devices);
    if (argc == 1) usage(stdout);
    return status;
}
