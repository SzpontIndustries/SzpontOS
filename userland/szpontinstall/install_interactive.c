#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "install_interactive.h"
#include "install_inventory.h"

typedef struct {
    int64_t started, last_update;
    install_stage_t stage;
    bool shown;
} progress_view_t;

static const char *stage_name(install_stage_t stage) {
    switch (stage) {
    case STAGE_REQUEST: return "Checking installation request";
    case STAGE_PLAN: return "Checking disk layout";
    case STAGE_TARGET: return "Checking target availability";
    case STAGE_SOURCE: return "Checking live system files";
    case STAGE_BOOT_SOURCE: return "Checking UEFI boot source";
    case STAGE_MOUNTPOINT: return "Preparing private mountpoint";
    case STAGE_RESERVE: return "Reserving target disk";
    case STAGE_REVALIDATE: return "Rechecking reserved disk";
    case STAGE_PREFLIGHT: return "Preparing disk layout and filesystems";
    case STAGE_GPT: return "GPT: writing partition table";
    case STAGE_FAT32: return "FAT32: formatting ESP";
    case STAGE_EXT2: return "Ext2: formatting root partition";
    case STAGE_ESP: return "ESP: writing and verifying UEFI boot files";
    case STAGE_PUBLISH: return "Publishing partitions";
    case STAGE_CLOSE: return "Releasing target disk";
    case STAGE_RESOLVE: return "Locating prepared Ext2 partition";
    case STAGE_COPY: return "Ext2: copying system";
    case STAGE_SYNC_SYSTEM: return "Ext2: synchronizing system files";
    case STAGE_VERIFY: return "Ext2: verifying system";
    case STAGE_COMMIT: return "Writing installation commit";
    case STAGE_SYNC_COMMIT: return "Ext2: synchronizing installation commit";
    case STAGE_VERIFY_COMMIT: return "Verifying installation commit";
    case STAGE_CLEANUP: return "Cleaning up mountpoint";
    default: return "Unknown stage";
    }
}

static int64_t monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void show_elapsed(FILE *out, int64_t start, int64_t now) {
    int64_t elapsed = now - start;
    if (start < 0 || elapsed < 0) fputs("elapsed time unavailable", out);
    else fprintf(out, "elapsed %" PRId64 ".%" PRId64 " s", elapsed / 1000, elapsed % 1000 / 100);
}

static void show_progress(void *context, const install_result_t *r, uint64_t bytes,
                          unsigned done, unsigned total) {
    (void)bytes; /* The engine reports entry counts, not transferred bytes. */
    progress_view_t *view = context;
    if (r->error) return; /* Keep the failing stage visible during cleanup. */
    bool counted = total && (r->stage == STAGE_COPY || r->stage == STAGE_VERIFY);
    bool new_stage = !view->shown || view->stage != r->stage;
    int64_t now = monotonic_ms();
    /* Stage boundaries and final counts are useful even for fast operations. */
    if (!new_stage) {
        if (!counted) return;
        if (done != total && (now < 0 || (view->last_update >= 0 && now - view->last_update < 1000))) return;
    }

    printf("%s", stage_name(r->stage));
    if (counted) printf(": %u/%u manifest entries (%u%%)", done, total,
                        (unsigned)((uint64_t)done * 100 / total));
    fputs(" [", stdout);
    show_elapsed(stdout, view->started, now);
    puts("]");
    fflush(stdout);
    view->shown = true;
    view->stage = r->stage;
    view->last_update = now;
}

static void show_failure(const char *path, const install_result_t *r, const char *reason, int64_t started) {
    fprintf(stderr, "szpontinstall: %s: failed at %s: %s", path, stage_name(r->stage), reason);
    if (r->inventory_path[0]) fprintf(stderr, ": %s", r->inventory_path);
    fputs(" [", stderr);
    show_elapsed(stderr, started, monotonic_ms());
    fprintf(stderr, "]. %s\n", r->state == DISK_UNCHANGED ? "Disk writes did not start; disk was not modified."
            : "Disk writes started; disk may have been partially modified.");
}

static const char *iec(uint64_t sectors, char out[32]) {
    static const char *units[] = {"B", "KiB", "MiB", "GiB", "TiB", "PiB", "EiB"};
    uint64_t bytes = sectors * 512, scale = 1;
    unsigned unit = 0;
    if (!sectors) return "unknown";
    while (unit + 1 < sizeof(units) / sizeof(units[0]) && bytes / scale >= 1024) {
        scale *= 1024;
        unit++;
    }
    uint64_t tenths = (bytes % scale * 10 + scale / 2) / scale;
    uint64_t whole = bytes / scale + tenths / 10;
    if (tenths % 10) snprintf(out, 32, "%lu.%lu %s", (unsigned long)whole,
                              (unsigned long)(tenths % 10), units[unit]);
    else snprintf(out, 32, "%lu %s", (unsigned long)whole, units[unit]);
    return out;
}

static void show_disk(unsigned number, const device_t *disk, const device_t *all, int count) {
    char size[32];
    printf("%u) /dev/%s  model=%s  capacity=%s  partition_table=%s\n", number,
           disk->name, disk->model[0] ? disk->model : "unknown", iec(disk->size, size), disk->table);
    bool partition = false;
    for (int i = 0; i < count; i++) {
        if (all[i].disk != disk) continue;
        char part_size[32];
        printf("   - /dev/%s  %s  start=%" PRIu64 " sectors  PARTUUID=%s\n",
               all[i].name, iec(all[i].size, part_size), all[i].start,
               all[i].partuuid[0] ? all[i].partuuid : "unknown");
        partition = true;
    }
    if (!partition) puts("   - no partitions detected (contents unknown)");
}

/* Keep this comparison deliberately conservative: any inventory field used to
 * identify or describe the target changing requires a new user selection. */
static bool same_inventory(const device_t *a, int ac, const device_t *b, int bc) {
    if (ac != bc) return false;
    for (int i = 0; i < ac; i++) {
        if (strcmp(a[i].name, b[i].name) || strcmp(a[i].parent, b[i].parent) ||
            strcmp(a[i].model, b[i].model) || strcmp(a[i].partuuid, b[i].partuuid) ||
            a[i].is_partition != b[i].is_partition || a[i].size != b[i].size ||
            a[i].start != b[i].start || a[i].sector != b[i].sector ||
            a[i].partition != b[i].partition || strcmp(a[i].table, b[i].table)) return false;
    }
    return true;
}

static int line(char *buf, size_t size) {
    if (!fgets(buf, size, stdin)) return 0;
    size_t n = strlen(buf);
    if (!n || buf[n - 1] != '\n') {
        int c;
        while ((c = getchar()) != '\n' && c != EOF) {}
        return -1;
    }
    buf[n - 1] = '\0';
    if (n > 1 && buf[n - 2] == '\r') buf[n - 2] = '\0';
    return 1;
}

static int choose_number(const char *prompt, unsigned max, unsigned *value) {
    char input[64], *end;
    fputs(prompt, stdout);
    fflush(stdout);
    int result = line(input, sizeof(input));
    if (result <= 0) return result;
    if (!strcmp(input, "q") || !strcmp(input, "Q") || !*input) return -1;
    unsigned long n = strtoul(input, &end, 10);
    if (*end || n < 1 || n > max) return -1;
    *value = (unsigned)n;
    return 1;
}

int install_interactive(const install_profile_t *preset, void (*warning)(const char *path),
                        const char *(*diagnostic)(const install_result_t *, install_mode_t)) {
    device_t *devices, *fresh = NULL;
    int count = install_enumerate(&devices, warning), disks = 0;
    if (count < 0) {
        fprintf(stderr, "szpontinstall: cannot enumerate %s\n", BLOCK_ROOT);
        return 1;
    }
    puts("SzpontOS installation wizard");
    puts("Select a whole disk. Existing data on the selected disk will be erased.");
    for (int i = 0; i < count; i++) if (!devices[i].is_partition) show_disk(++disks, &devices[i], devices, count);
    if (!disks) { puts("No whole disks detected."); free(devices); return 1; }

    unsigned selected;
    int input = choose_number("Disk number (q to cancel): ", (unsigned)disks, &selected);
    if (input <= 0) { puts(input == 0 ? "Installation cancelled (EOF)." : "Installation cancelled."); free(devices); return 1; }
    const device_t *target = NULL;
    unsigned number = 0;
    for (int i = 0; i < count; i++) if (!devices[i].is_partition && ++number == selected) target = &devices[i];
    char path[40];
    snprintf(path, sizeof(path), "/dev/%s", target->name);
    bool desktop = install_desktop_available();
    puts("\nAvailable profiles:\n1) CLI");
    if (desktop) puts("2) Desktop (Xorg and SzpontDesktop)");
    if (!preset && choose_number("Profile number (q to cancel): ", desktop ? 2 : 1, &selected) <= 0) {
        puts("Installation cancelled.");
        free(devices);
        return 1;
    }
    install_profile_t profile = preset ? *preset : (selected == 2 ? PROFILE_DESKTOP : PROFILE_CLI);
    printf("\nProfile: %s\nPreflight for %s (no disk changes) ...\n",
           profile == PROFILE_DESKTOP ? "desktop" : "cli", path);
    install_request_t preflight = {.mode = INSTALL_PREFLIGHT, .disk = path, .inventory_warning = warning,
                                   .profile = profile};
    progress_view_t view = {.started = monotonic_ms()};
    install_result_t check = install_run(&preflight, show_progress, &view);
    if (check.error) {
        show_failure(path, &check, diagnostic(&check, preflight.mode), view.started);
        free(devices);
        return 1;
    }
    printf("Plan: GPT, 512 MiB FAT32 ESP, 8192 MiB Ext2 root (/).\n");
    printf("GPT ranges: ESP [%lu,%lu), Ext2 [%lu,%lu) LBA\n",
           (unsigned long)check.plan.esp_start, (unsigned long)check.plan.root_start,
           (unsigned long)check.plan.root_start, (unsigned long)check.plan.root_end);
    printf("Type the full path %s to confirm, or q to cancel: ", path);
    fflush(stdout);
    char confirmation[256];
    input = line(confirmation, sizeof(confirmation));
    if (input <= 0) { puts(input == 0 ? "Installation cancelled (EOF)." : "Installation cancelled."); free(devices); return 1; }
    if (strcmp(confirmation, path)) { puts("Confirmation did not match; installation cancelled."); free(devices); return 1; }

    int fresh_count = install_enumerate(&fresh, warning);
    bool unchanged = fresh_count >= 0 && same_inventory(devices, count, fresh, fresh_count);
    if (fresh_count >= 0) free(fresh);
    if (!unchanged) {
        fprintf(stderr, "szpontinstall: disk inventory changed; select the target again. No disk changes made.\n");
        free(devices);
        return 1;
    }
    install_request_t request = preflight;
    request.mode = INSTALL_UEFI;
    request.confirm_erase = path;
    printf("\nInstalling on %s\n", path);
    view = (progress_view_t){.started = monotonic_ms()};
    install_result_t result = install_run(&request, show_progress, &view);
    free(devices);
    if (result.error || result.state != DISK_INSTALL_VERIFIED) {
        show_failure(path, &result, result.error ? diagnostic(&result, request.mode)
                     : "installation commit was not verified", view.started);
        return 1;
    }
    fputs("Installation complete. UEFI boot files and Ext2 system verified [", stdout);
    show_elapsed(stdout, view.started, monotonic_ms());
    puts("].");
    puts("Power off, remove the ISO, and boot the installed disk in UEFI mode.");
    return 0;
}
