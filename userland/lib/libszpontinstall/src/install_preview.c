#ifndef _DEFAULT_SOURCE
#define _DEFAULT_SOURCE 1
#endif
#include <SzpontInstall/install_preview.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void install_refresh(install_view_t *view, void (*warning)(const char *)) {
    free(view->devices);
    *view = (install_view_t){.desktop = install_desktop_available()};
    view->count = install_enumerate(&view->devices, warning);
}

const device_t *install_disk_at(const install_view_t *view, int index) {
    if (index < 0) return NULL;
    for (int i = 0; i < view->count; ++i)
        if (!view->devices[i].is_partition && index-- == 0) return &view->devices[i];
    return NULL;
}

const char *install_capacity(uint64_t sectors, char out[32]) {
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

const char *install_profile_label(install_profile_t profile) {
    return profile == PROFILE_DESKTOP ? "Desktop (Xorg and SzpontDesktop)" : "CLI";
}

static const char *reason(const install_result_t *r) {
    switch (r->error) {
    case INSTALL_OK: return "Preflight passed. Disk unchanged.";
    case INSTALL_CHANGED: case INSTALL_NOT_FOUND: return "Inventory changed. Refresh and select again.";
    case INSTALL_ENUMERATION: return "Incomplete device inventory. Check sysfs and refresh.";
    case INSTALL_EXISTING_NODES: return "Existing partitions detected. Installation requires a fresh disk.";
    case INSTALL_TARGET: return "Private mountpoint unavailable.";
    case INSTALL_SOURCE: return "Selected profile unavailable or live system files failed verification.";
    case INSTALL_BOOT_SOURCE: return "UEFI boot files unavailable or invalid.";
    case INSTALL_CAPACITY: return "Selected profile does not fit on the Ext2 partition.";
    default: return r->detail ? r->detail : "Preflight failed while preparing the disk layout.";
    }
}

preview_result_t install_preview_result(const install_result_t *r) {
    preview_result_t out = {.stale = r->error == INSTALL_CHANGED || r->error == INSTALL_NOT_FOUND ||
                                    r->error == INSTALL_ENUMERATION || r->inventory_path[0]};
    if (r->inventory_path[0])
        snprintf(out.status, sizeof(out.status), "Incomplete inventory: %s: %s", r->inventory_path, reason(r));
    else snprintf(out.status, sizeof(out.status), "%s", reason(r));
    if (out.stale || r->state != DISK_UNCHANGED || r->cleanup == CLEANUP_FAILED) return out;
    if (r->refusal && r->checked_disk[0]) {
        out.refusal = r->refusal;
        const char *disk = r->checked_disk;
        switch (out.refusal) {
        case REFUSAL_PARTITIONS:
            snprintf(out.status, sizeof(out.status), "%s: Existing partitions detected. Disk unchanged.", disk);
            strcpy(out.advice, "Back up your data first. Choose another empty disk for installation.");
            snprintf(out.command, sizeof(out.command), "szpontinstall --inspect --disk %s", disk);
            break;
        case REFUSAL_MOUNTED:
            snprintf(out.status, sizeof(out.status), "%s: Disk or child partition is mounted. Disk unchanged.", disk);
            strcpy(out.advice, "Check active mounts or choose another empty disk.");
            strcpy(out.command, "szpontinstall --list");
            break;
        case REFUSAL_MOUNT_UNKNOWN:
            snprintf(out.status, sizeof(out.status), "%s: Unknown mount state. Disk unchanged.", disk);
            strcpy(out.advice, "Check mount information in sysfs, then refresh with F5 and check again.");
            strcpy(out.command, "szpontinstall --list");
            break;
        case REFUSAL_MOUNTPOINT:
            snprintf(out.status, sizeof(out.status), "%s: Private mountpoint /install unavailable. Disk unchanged.", disk);
            strcpy(out.advice, "Check whether /install is in use. Leave its contents intact.");
            break;
        case REFUSAL_NONE: break;
        }
        return out;
    }
    layout_t p = r->plan;
    if (p.sector && r->error == INSTALL_OK) {
        if (p.home_end) {
            snprintf(out.layout, sizeof(out.layout), "GPT, 512 MiB FAT32 ESP, Ext2: / %lu MiB, /home %lu MiB.",
                     (unsigned long)((p.root_end - p.root_start) * p.sector / 1048576),
                     (unsigned long)((p.home_end - p.root_end) * p.sector / 1048576));
            snprintf(out.ranges, sizeof(out.ranges), "LBA: ESP [%lu,%lu) / [%lu,%lu) /home [%lu,%lu)",
                     (unsigned long)p.esp_start, (unsigned long)p.root_start, (unsigned long)p.root_start,
                     (unsigned long)p.root_end, (unsigned long)p.root_end, (unsigned long)p.home_end);
            return out;
        }
        snprintf(out.layout, sizeof(out.layout), "GPT, %lu MiB FAT32 ESP, %lu MiB Ext2 root (/).",
                 (unsigned long)((p.root_start - p.esp_start) * p.sector / 1048576),
                 (unsigned long)((p.root_end - p.root_start) * p.sector / 1048576));
        snprintf(out.ranges, sizeof(out.ranges), "GPT ranges: ESP [%lu,%lu), Ext2 [%lu,%lu) LBA",
                 (unsigned long)p.esp_start, (unsigned long)p.root_start,
                 (unsigned long)p.root_start, (unsigned long)p.root_end);
    }
    return out;
}

preview_result_t install_preview(const install_view_t *view, install_profile_t profile) {
    if (!view->selected || view->selected->is_partition)
        return (preview_result_t){.status = "Select a whole disk."};
    if (profile == PROFILE_DESKTOP && !view->desktop)
        return (preview_result_t){.status = "Desktop profile unavailable on this medium."};
    char path[40];
    snprintf(path, sizeof(path), "/dev/%s", view->selected->name);
    install_request_t request = {.mode = INSTALL_PREFLIGHT, .disk = path, .profile = profile,
                                 .layout = view->layout, .config = view->config, .replace_partitions = view->replace_partitions};
    install_result_t r = install_run_checked(&request, NULL, NULL, view->devices, view->count);
    return install_preview_result(&r);
}
