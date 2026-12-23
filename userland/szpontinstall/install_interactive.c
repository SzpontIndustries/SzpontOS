#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "install_interactive.h"
#include "install_inventory.h"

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
    int result = line(input, sizeof(input));
    if (result <= 0) return result;
    if (!strcmp(input, "q") || !strcmp(input, "Q") || !*input) return -1;
    unsigned long n = strtoul(input, &end, 10);
    if (*end || n < 1 || n > max) return -1;
    *value = (unsigned)n;
    return 1;
}

int install_interactive(void (*warning)(const char *path), install_progress_t progress) {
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
    printf("\nPreflight for %s (no disk changes) ...\n", path);
    install_request_t preflight = {.mode = INSTALL_PREFLIGHT, .disk = path, .inventory_warning = warning};
    install_result_t check = install_run(&preflight, progress, &preflight);
    if (check.error) {
        fprintf(stderr, "szpontinstall: interactive preflight refused for %s; no disk changes made\n", path);
        free(devices);
        return 1;
    }
    printf("Plan: GPT, 512 MiB FAT32 ESP, 8192 MiB Ext2 root (/).\n");
    printf("GPT ranges: ESP [%lu,%lu), Ext2 [%lu,%lu) LBA\n",
           (unsigned long)check.plan.esp_start, (unsigned long)check.plan.root_start,
           (unsigned long)check.plan.root_start, (unsigned long)check.plan.root_end);
    printf("Type the full path %s to confirm, or q to cancel: ", path);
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
    install_request_t request = {.mode = INSTALL_UEFI, .disk = path, .confirm_erase = path,
                                 .inventory_warning = warning};
    install_result_t result = install_run(&request, progress, &request);
    free(devices);
    if (result.error) {
        fprintf(stderr, "szpontinstall: interactive installation failed before completion.\n");
        return 1;
    }
    puts("Installation complete. UEFI boot files and Ext2 system verified.");
    puts("Power off, remove the ISO, and boot the installed disk in UEFI mode.");
    return 0;
}
