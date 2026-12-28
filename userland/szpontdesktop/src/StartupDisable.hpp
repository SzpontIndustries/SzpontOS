#pragma once

#include "StartupReview.hpp"
#pragma push_macro("Status")
#undef Status
#include <SzpontSession/SettingsJournal.hpp>
#pragma pop_macro("Status")
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <atomic>
#include <cstring>
#include <sys/eventfd.h>
#include <unistd.h>

namespace SzpontDesktop {

struct StartupDisable {
    using Entry = XdgRegistry::AutostartEntry;
    using Result = StartupFailure;
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    std::atomic<bool> done{false};
    std::map<std::string, Result> rows;

    ~StartupDisable() { if (fd >= 0) close(fd); }

    // One transaction per choice: a protected entry must not undo a sibling
    // already committed. Only the original login snapshot authorizes a write.
    static Result::Kind publish(const Entry &base, int &error) {
        SzpontSession::SettingsJournal journal;
        if (!journal.begin(false, SzpontUI::ProfileIO::profile_directory(), XdgRegistry::defaults_path())) {
            if (!strcmp(journal.error, journal.message(SETTINGS_BUSY))) return Result::Busy;
            if (!strcmp(journal.error, journal.message(SETTINGS_PENDING)) ||
                !strcmp(journal.error, journal.message(SETTINGS_INVALID))) return Result::Recovery;
            error = !strcmp(journal.error, journal.message(SETTINGS_IO)) ? EIO : EACCES;
            return Result::SaveFailed;
        }
        // Recheck the schedule under the same account lock as Settings.
        // update_autostart itself checks the two .desktop versions at rename.
        auto catalog = XdgRegistry::autostart_entries(error);
        auto current = std::find_if(catalog.begin(), catalog.end(), [&](const Entry &e) { return e.app.id == base.app.id; });
        if (current == catalog.end()) {
            if (error) return Result::Catalog;
            error = ENOENT;
            return Result::Changed;
        }
        error = 0; // an unreadable sibling does not invalidate this entry
        if (!base.same_profile(*current) || !(base.schedule == current->schedule) || current->app.hidden)
            return Result::Changed;
        auto record = [&](const XdgRegistry::AutostartChange &change, const std::string *replacement) {
            return journal.record_startup(change.path, change.sibling, change.parent,
                                          change.previous, change.staged, replacement);
        };
        error = XdgRegistry::update_autostart(base, false, record);
        std::string changed;
        if (!error && !journal.verify_startup(changed)) error = EAGAIN;
        if (!error && journal.commit()) return journal.error ? Result::Unsynced : Result::Disabled;
        if (!error) error = EIO;
        if (!journal.rollback_startup() || !journal.discard()) return Result::Recovery;
        if (error == EAGAIN) return Result::Changed;
        if (error == EINVAL) return Result::Uneditable;
        return Result::SaveFailed;
    }

    void apply() {
        for (auto &[id, row] : rows) {
            row.error = 0;
            row.kind = row.reviewed ? publish(*row.reviewed, row.error) : Result::Uneditable;
        }
        int error = 0;
        auto catalog = XdgRegistry::autostart_entries(error);
        for (auto &[id, row] : rows) {
            if (row.kind != Result::Disabled) continue;
            auto current = std::find_if(catalog.begin(), catalog.end(), [&](const Entry &e) { return e.app.id == id; });
            if (current == catalog.end() || !current->user || !current->app.hidden ||
                !row.reviewed->same_profile(*current) || !(current->schedule == row.reviewed->schedule)) {
                row.kind = Result::VerifyFailed;
                row.error = error ? error : EAGAIN;
            } else row.reviewed = std::make_shared<Entry>(*current);
        }
    }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<StartupDisable>> owner(static_cast<std::shared_ptr<StartupDisable> *>(arg));
        auto &job = **owner;
        try {
            job.apply();
        } catch (const std::bad_alloc &) {
            for (auto &[id, row] : job.rows) {
                row.kind = Result::Recovery;
                row.error = ENOMEM;
            }
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

} // namespace SzpontDesktop
