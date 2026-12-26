#include "install_gui_controller.h"
#include <X11/Xlib.h>
#include <stdbool.h>
#include <stdio.h>

install_gui_recovery_view_t install_gui_describe(const install_recovery_t *c) {
    static const char *const files[] = {"unchecked", "match", "mismatch", "I/O error"};
    static const char *const esp[] = {"unchecked", "match", "mismatch", "error"};
    static const char *const commits[] = {"valid", "missing", "invalid", "I/O error", "unchecked"};
    static const char *const records[] = {"unchecked", "empty", "invalid", "SZKEEP02", "SZDONE02", "SZFRES01"};
    install_gui_recovery_view_t v = {.state = "Unknown or conflicting installation"};
    switch (c->state) {
    case RECOVERY_FRESH_PREPARING:
        v.state = "Empty Ext2 volumes verified";
        v.action = "Finish and resume";
        v.effects = "Finish ESP if needed and resume copying with the saved account and profile. Keep GPT and Ext2 UUIDs.";
        break;
    case RECOVERY_FRESH_ESP:
        v.state = "Fresh installation needs ESP repair";
        v.action = "Repair ESP first";
        v.effects = "Restore only ESP and its volume ID. Keep GPT, root, /home and progress. Inspect again.";
        break;
    case RECOVERY_ESP_THEN_RUNTIME:
        v.state = "ESP and runtime need repair";
        v.action = "Repair ESP first";
        v.effects = "Replace only ESP. Keep root and /home. Inspect again and confirm runtime repair separately.";
        break;
    case RECOVERY_RUNTIME:
        v.state = c->runtime.pending || c->runtime.interrupted_mount ? "Runtime repair interrupted" : "Startup files need repair";
        v.action = c->runtime.pending || c->runtime.interrupted_mount ? "Resume repair" : "Repair runtime";
        v.effects = "Repair root only. Keep GPT, ESP, accounts, settings and /home.";
        break;
    case RECOVERY_FRESH:
        v.state = "Fresh installation interrupted";
        v.action = "Resume copying";
        v.effects = "Resume copying and verify the system, then commit. Keep GPT and ESP. No formatting.";
        break;
    case RECOVERY_FRESH_COMMIT:
        v.state = "Fresh installation ready to publish";
        v.action = "Publish system";
        v.effects = "Verify and publish the commit, then clear the record. No copying, formatting or GPT changes.";
        break;
    case RECOVERY_RESUMABLE:
        v.state = "Reinstallation interrupted";
        v.action = "Resume reinstall";
        v.effects = "Erase root, reinstall the system and rebuild ESP. Keep GPT, accounts and separate /home.";
        break;
    case RECOVERY_PENDING:
        v.state = "System committed, cleanup pending";
        v.action = "Clear record";
        v.effects = "Verify the system and ESP. Clear only the transaction record. Keep GPT, ESP, root and /home.";
        break;
    case RECOVERY_REINSTALL_ESP:
        v.state = "System committed, ESP repair required";
        v.action = "Repair ESP";
        v.effects = "Replace only ESP. Keep GPT, root, /home and the record. Inspect again before cleanup.";
        break;
    case RECOVERY_REPAIRABLE:
        v.state = "UEFI boot files need repair";
        v.action = "Repair ESP";
        v.effects = "Replace only the EFI system partition contents. Keep GPT, root and /home.";
        break;
    case RECOVERY_VERIFIED: v.state = "System committed and verified"; break;
    case RECOVERY_UNCHANGED: v.state = "No installation metadata found"; break;
    case RECOVERY_INCOMPLETE: v.state = "Incomplete installation"; break;
    default: break;
    }
    if (!c->allowed) v.action = NULL;
    if (!v.action) v.effects = c->state == RECOVERY_VERIFIED ? "Remove the ISO and restart to boot from disk." :
        c->state == RECOVERY_INCOMPLETE && c->record == RECORD_FRESH ?
        "Ext2 formatting incomplete or volume changed. Back up data and explicitly start a new installation." :
        "No recovery writes allowed. Check the installation media and inspect again.";
    snprintf(v.checks, sizeof(v.checks), "Profile: %s    Manifest: %s    ESP: %s    Commit: %s",
             !c->profile_known ? "unknown" : c->profile == PROFILE_DESKTOP ? "Desktop" : "CLI",
             files[c->manifest], esp[c->esp], commits[c->commit]);
    snprintf(v.transaction, sizeof(v.transaction), "Transaction: %s    Generation: %lu    Write generation: %lu",
             records[c->record], c->generation, c->write_generation);
    return v;
}

/* Native event filter for the installer window, before SzpontUI dispatch. */
bool install_gui_filter(const void *native_event, unsigned long window, const char *path) {
    const XEvent *event = native_event;
    if (event->type == MapNotify && event->xmap.window == window && !event->xmap.send_event) {
        XSetInputFocus(event->xmap.display, window, RevertToParent, CurrentTime);
        XFlush(event->xmap.display);
        fprintf(stderr, "GUI ready %s\n", path);
    }
    return (event->type == KeyPress || event->type == KeyRelease ||
            event->type == ButtonPress || event->type == ButtonRelease) && event->xany.send_event;
}
