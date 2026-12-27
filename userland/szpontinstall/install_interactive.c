#include <SzpontSession/zone_catalog.h>
#include <stdio.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "install_interactive.h"
#include <SzpontAccounts/terminal_auth.h>

bool install_prompt_account(install_account_t *account) {
    char name[33], full[65], password[128], repeat[128];
    const char *error = "Account setup requires complete input on a secure terminal.";
    if (terminal_line("Full name: ", full, sizeof(full), false) &&
        terminal_line("Username (lowercase, 1-32 characters): ", name, sizeof(name), false) &&
        terminal_line("Password (10-126 bytes): ", password, sizeof(password), true) &&
        terminal_line("Confirm password: ", repeat, sizeof(repeat), true))
        error = install_account_prepare(account, name, full, password, repeat);
    erase_secret(password, sizeof(password));
    erase_secret(repeat, sizeof(repeat));
    if (error) fprintf(stderr, "szpontinstall: %s\n", error);
    return !error;
}

static void show_elapsed(FILE *out, int64_t start, int64_t now) {
    int64_t elapsed = now - start;
    if (start < 0 || elapsed < 0) fputs("elapsed time unavailable", out);
    else fprintf(out, "elapsed %" PRId64 ".%" PRId64 " s", elapsed / 1000, elapsed % 1000 / 100);
}

static void show_progress(void *context, const install_result_t *r, uint64_t bytes,
                          unsigned done, unsigned total) {
    (void)bytes;
    progress_view_t *view = context;
    bool counted = total && (r->stage == STAGE_COPY || r->stage == STAGE_VERIFY);
    if (r->error || !install_progress_due(view, r->stage, done, counted ? total : 0)) return;
    printf("%s", install_stage_name(r->stage));
    if (counted) printf(": %u/%u manifest entries (%u%%)", done, total,
                        (unsigned)((uint64_t)done * 100 / total));
    fputs(" [", stdout);
    show_elapsed(stdout, view->started, view->last_update);
    puts("]");
    fflush(stdout);
}

void install_existing_nodes_hint(const char *path, const install_result_t *result) {
    if (result->error != INSTALL_EXISTING_NODES || result->state != DISK_UNCHANGED) return;
    fputs("Back up your data first. Choose another empty disk for installation.\n", stderr);
    fprintf(stderr, "Next step: szpontinstall --inspect --disk %s\n", path);
    fputs("Only if inspection recommends it, run --verify-all from the original installation ISO.\n"
          "Use the installed profile. Desktop requires the full ISO.\n", stderr);
}

static void show_failure(const char *path, install_profile_t profile, const install_result_t *r,
                         const char *reason, int64_t started) {
    fprintf(stderr, "szpontinstall: %s: failed at %s: %s", path, install_stage_name(r->stage), reason);
    if (r->inventory_path[0]) fprintf(stderr, ": %s", r->inventory_path);
    fputs(" [", stderr);
    show_elapsed(stderr, started, install_monotonic_ms());
    fprintf(stderr, "]. %s\n", r->state == DISK_UNCHANGED ? "Disk writes did not start; disk was not modified."
            : r->state == DISK_COMMITTED_PENDING ? "Commit pending verification. Do not erase or reinstall."
            : "Disk writes started; disk may have been partially modified.");
    if (r->cleanup == CLEANUP_FAILED)
        fputs("Cleanup failed; check the private mountpoint before continuing.\n", stderr);
    if (r->state == DISK_UNCHANGED) {
        install_existing_nodes_hint(path, r);
        return;
    }

    const char *name = profile == PROFILE_DESKTOP ? "desktop" : "cli";
    fprintf(stderr, "Recovery (profile: %s): Back up your data first.\n", name);
    fputs("Run diagnostics from the original installation ISO.\n", stderr);
    if (profile == PROFILE_DESKTOP) fputs("Desktop requires the full ISO.\n", stderr);
    fprintf(stderr, "  szpontinstall --inspect --disk %s\n", path);
    fputs("Only if inspection recommends file verification, run:\n", stderr);
    fprintf(stderr, "  szpontinstall --verify-all --disk %s --profile %s\n", path, name);
}

static void show_disk(unsigned number, const device_t *disk, const device_t *all, int count) {
    char size[32];
    printf("%u) /dev/%s  model=%s  capacity=%s  partition_table=%s\n", number,
           disk->name, disk->model[0] ? disk->model : "unknown", install_capacity(disk->size, size), disk->table);
    bool partition = false;
    for (int i = 0; i < count; i++) {
        if (all[i].disk != disk) continue;
        char part_size[32];
        printf("   - /dev/%s  %s  start=%" PRIu64 " sectors  PARTUUID=%s\n",
               all[i].name, install_capacity(all[i].size, part_size), all[i].start,
               all[i].partuuid[0] ? all[i].partuuid : "unknown");
        partition = true;
    }
    if (!partition) puts("   - no partitions detected (contents unknown)");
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
    install_view_t inventory = {0};
    install_refresh(&inventory, warning);
    device_t *devices = inventory.devices;
    int count = inventory.count, disks = 0;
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
    const device_t *target = install_disk_at(&inventory, selected - 1);
    char path[40];
    snprintf(path, sizeof(path), "/dev/%s", target->name);
    bool desktop = inventory.desktop;
    printf("\nAvailable profiles:\n1) %s\n", install_profile_label(PROFILE_CLI));
    if (desktop) printf("2) %s\n", install_profile_label(PROFILE_DESKTOP));
    if (!preset && choose_number("Profile number (q to cancel): ", desktop ? 2 : 1, &selected) <= 0) {
        puts("Installation cancelled.");
        free(devices);
        return 1;
    }
    install_profile_t profile = preset ? *preset : (selected == 2 ? PROFILE_DESKTOP : PROFILE_CLI);
    printf("\nProfile: %s\nPreflight for %s (no disk changes) ...\n",
           profile == PROFILE_DESKTOP ? "desktop" : "cli", path);
    install_config_t config = install_config_defaults();
    struct { const char *label; char *value; size_t capacity; } fields[] = {
        {"Language (C.UTF-8, en_US.UTF-8, pl_PL.UTF-8)", config.language, sizeof(config.language)},
        {"Keyboard (us, pl)", config.keyboard, sizeof(config.keyboard)},
        {"IANA time zone (? or ?City to list)", config.timezone, sizeof(config.timezone)},
        {"Computer name", config.hostname, sizeof(config.hostname)}
    };
    for (unsigned i = 0; i < sizeof(fields) / sizeof(*fields); ++i) {
        char value[128];
        printf("%s [%s]: ", fields[i].label, fields[i].value);
        fflush(stdout);
        if (line(value, sizeof(value)) != 1 || strlen(value) >= fields[i].capacity) {
            puts("Invalid input. Installation cancelled.");
            free(devices);
            return 1;
        }
        if (fields[i].value == config.timezone && *value == '?') {
            size_t count;
            zone_record_t *zones = zone_catalog_load("", &count);
            if (!zones) { puts("Cannot read time zone catalog."); free(devices); return 1; }
            for (size_t j = 0; j < count; ++j)
                if (!value[1] || strcasestr(zones[j].name, value + 1)) puts(zones[j].name);
            free(zones);
            --i;
            continue;
        }
        if (*value) strcpy(fields[i].value, value);
    }
    const char *error = install_config_error(&config);
    if (error) { puts(error); free(devices); return 1; }
    install_request_t preflight = {.mode = INSTALL_PREFLIGHT, .disk = path, .inventory_warning = warning,
                                   .profile = profile, .config = &config};
    char input_size[32], home[8];
    fputs("Root size in MiB (Enter = 8192, max = all available): ", stdout);
    fflush(stdout);
    if (line(input_size, sizeof(input_size)) != 1 ||
        (*input_size && !install_parse_root(input_size, &preflight.layout))) {
        puts("Invalid root size. Installation cancelled.");
        free(devices);
        return 1;
    }
    if (!preflight.layout.use_all) {
        fputs("Use remaining space for separate /home? [y/N]: ", stdout);
        fflush(stdout);
        if (line(home, sizeof(home)) != 1 || (*home && (home[1] || !strchr("yYnN", *home)))) {
            puts("Installation cancelled.");
            free(devices);
            return 1;
        }
        preflight.layout.separate_home = *home == 'y' || *home == 'Y';
    }
    progress_view_t view = {.started = install_monotonic_ms()};
    install_result_t check = install_run_checked(&preflight, show_progress, &view, devices, count);
    if (check.error) {
        show_failure(path, profile, &check, diagnostic(&check, preflight.mode), view.started);
        free(devices);
        return 1;
    }
    preview_result_t preview = install_preview_result(&check);
    printf("Plan: %s\n%s\n", preview.layout, preview.ranges);
    printf("Host: %s   Language: %s   XKB: %s   Time zone: %s\n", config.hostname, config.language,
           config.keyboard, config.timezone);
    printf("Type the full path %s to confirm, or q to cancel: ", path);
    fflush(stdout);
    char confirmation[256];
    input = line(confirmation, sizeof(confirmation));
    if (input <= 0) { puts(input == 0 ? "Installation cancelled (EOF)." : "Installation cancelled."); free(devices); return 1; }
    if (strcmp(confirmation, path)) { puts("Confirmation did not match; installation cancelled."); free(devices); return 1; }

    install_request_t request = preflight;
    install_account_t account;
    if (!install_prompt_account(&account)) { free(devices); return 1; }
    request.account = &account;
    request.mode = INSTALL_UEFI;
    request.confirm_erase = path;
    printf("\nInstalling on %s\n", path);
    view = (progress_view_t){.started = install_monotonic_ms()};
    install_result_t result = install_run_checked(&request, show_progress, &view, devices, count);
    free(devices);
    if (result.error || result.state != DISK_INSTALL_VERIFIED) {
        show_failure(path, profile, &result, result.error == INSTALL_CHANGED ? "disk inventory changed; select the target again"
                     : result.error ? diagnostic(&result, request.mode)
                     : "installation commit was not verified", view.started);
        return 1;
    }
    fputs("Installation complete. UEFI boot files and Ext2 system verified [", stdout);
    show_elapsed(stdout, view.started, install_monotonic_ms());
    puts("].");
    puts("Power off, remove the ISO, and boot the installed disk in UEFI mode.");
    return 0;
}
