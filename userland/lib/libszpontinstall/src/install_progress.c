#define _POSIX_C_SOURCE 200809L
#include <time.h>
#include <SzpontInstall/szpontinstall.h>

const char *install_stage_name(install_stage_t stage) {
    switch (stage) {
    case STAGE_REQUEST: return "Checking installation request";
    case STAGE_PLAN: return "Checking disk layout";
    case STAGE_TARGET: return "Checking target availability";
    case STAGE_SOURCE: return "Checking live system files";
    case STAGE_BOOT_SOURCE: return "Checking UEFI boot source";
    case STAGE_INSPECT: return "Reading Ext2 installation identity";
    case STAGE_PREPARE_ESP: return "Preparing FAT32 image in memory";
    case STAGE_SYNC_ESP: return "Synchronizing ESP";
    case STAGE_VERIFY_ESP: return "Reading back FAT32 and UEFI files";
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
    case STAGE_CLEAR_RECOVERY: return "Clearing verified installation record";
    default: return "Unknown stage";
    }
}

int64_t install_monotonic_ms(void) {
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return -1;
    return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

bool install_progress_due(progress_view_t *view, install_stage_t stage, unsigned done, unsigned total) {
    int64_t now = install_monotonic_ms();
    /* Stage boundaries and final counts are useful even for fast operations. */
    if (view->shown && view->stage == stage) {
        if (!total) return false;
        if (done != total && (now < 0 || (view->last_update >= 0 && now - view->last_update < 1000))) return false;
    }
    view->shown = true;
    view->stage = stage;
    view->last_update = now;
    return true;
}
