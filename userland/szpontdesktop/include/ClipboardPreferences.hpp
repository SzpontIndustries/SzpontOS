#pragma once

#include "ClipboardPreferenceJournal.hpp"
#include <atomic>
#include <memory>
#include <optional>
#include <pthread.h>

namespace SzpontDesktop::ClipboardPreferences {

enum class Preference { Ready, Saving, ReadError, SaveError, Indeterminate, PublishedUnsynced };

struct Transaction {
    Preference state{Preference::ReadError};
    bool enabled{};
    file_version_t version{}; // Zero denotes a confirmed missing profile.
    bool superseded{};
    bool matches(const Transaction &other) const;
};
struct PreferenceJob {
    std::string profile_, directory_;
    Transaction transaction_, result, staged;
    std::optional<bool> save;
    std::atomic<bool> done{}, recovering_{};
    Transaction resolve_preference(std::optional<bool> edit);
    void run() { result = resolve_preference(save); }
};

inline std::string clipboard_profile() {
    return "clipboard-history-" + std::to_string(geteuid());
}

inline bool read_collecting(int fd, bool &enabled) {
    struct stat st{};
    SzpontUI::ProfileIO::Entries entries;
    if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
        !SzpontUI::ProfileIO::read_ini(fd, entries) || entries.size() != 1) return false;
    const auto &value = entries["collecting"];
    if (value != "0" && value != "1") return false;
    enabled = value == "1";
    return true;
}

inline bool Transaction::matches(const Transaction &other) const {
    return enabled == other.enabled && version.filesystem == other.version.filesystem &&
           version.inode == other.version.inode && version.generation == other.version.generation &&
           version.changes == other.version.changes;
}

inline Transaction PreferenceJob::resolve_preference(std::optional<bool> edit) try {
    using namespace SzpontUI;
    const auto expected = directory_ + "/" + profile_ + ".conf";
    auto attached = [this] {
        return !directory_.empty() && getuid() == geteuid() && profile_ == clipboard_profile() &&
               directory_ == ProfileIO::profile_directory();
    };
    if (!attached()) return {};
    ProfileIO::ProfileFile file(profile_);
    if (file.open_locked(true) != ProfileRead::Loaded || !attached()) return {};

    // All sessions take the same locks in profile -> journal order, including
    // periodic readers. A missing profile is never evidence of consent.
    ClipboardPreferenceJournal journal(directory_, profile_);
    auto pending = journal.load();
    // Stop accepting snapshots even if recovery blocks on the disk barrier.
    if (pending != ProfileRead::Missing) recovering_ = true;
    if (pending != ProfileRead::Missing && pending != ProfileRead::Loaded) return {};
    auto snapshot = [&](Transaction &out) {
        out = {Preference::Ready, false};
        auto state = file.snapshot([&](int fd, const std::string &path) {
            return path == expected && !fversion(fd, &out.version) && out.version.filesystem &&
                   read_collecting(fd, out.enabled);
        });
        return attached() && (state == ProfileRead::Loaded || state == ProfileRead::Missing);
    };
    Transaction current;
    if (!snapshot(current)) return {};
    const Transaction uncertain{Preference::Indeterminate};
    auto complete = [&](Transaction installed) {
        Transaction checked;
        if (!sync_parent_directory(expected) || !snapshot(checked) || !checked.matches(installed) ||
            !journal.retire() || !attached()) return uncertain;
        return installed;
    };

    const bool recovering = pending == ProfileRead::Loaded;
    if (recovering) {
        // Reconfirm an installed change without publishing it twice. Never
        // replay over a different revision, even one with the same old bit.
        if (!journal.present()) return uncertain;
        if (current.enabled == journal.intended && current.version.filesystem) {
            current.superseded = true;
            return complete(current);
        }
        Transaction base{Preference::Ready, !journal.intended, journal.base};
        if (!current.matches(base)) return uncertain;
        // An interrupted opt-in requires a fresh decision. Only an opt-out
        // may be rolled forward from the original, still installed version.
        if (journal.intended) {
            current.superseded = true;
            return complete(current);
        }
        edit = false;
    } else {
        if (!edit) return current;
        // The journal may already have been unlinked when its final sync failed.
        if (current.enabled == *edit) {
            Transaction checked;
            if (!sync_parent_directory(expected) || !snapshot(checked) || !checked.matches(current))
                return uncertain;
            return checked;
        }
        if (!current.matches(transaction_)) {
            current.superseded = true;
            return current;
        }
        if (!journal.prepare(current.version, *edit)) return uncertain;
    }

    const bool enabled = *edit;
    staged = {Preference::Ready, enabled, {}, recovering};
    std::string error;
    auto result = file.publish(
        [enabled](FILE *out) { return fprintf(out, "collecting=%d\n", enabled) > 0; },
        [&](const std::string &path, int) { return attached() && path == expected && journal.present(); }, error,
        [&](int fd, const std::string &) {
            bool value{};
            return !fversion(fd, &staged.version) && staged.version.filesystem &&
                   read_collecting(fd, value) && value == enabled;
        });
    if (!attached()) return uncertain;
    if (result == ProfileSave::Saved) return complete(staged);
    if (result == ProfileSave::PublishedUnsynced) return {Preference::PublishedUnsynced};
    return uncertain;
} catch (const std::bad_alloc &) {
    return {};
}

// Detached workers own their snapshots and never access X11 or the desktop.
template<class Job>
inline bool start_worker(const std::shared_ptr<Job> &job) {
    auto *owner = new std::shared_ptr<Job>(job);
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) {
        delete owner;
        return false;
    }
    pthread_t thread;
    int error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!error) error = pthread_create(&thread, &attr, [](void *arg) -> void * {
        std::unique_ptr<std::shared_ptr<Job>> hold(static_cast<std::shared_ptr<Job> *>(arg));
        auto &work = **hold;
        work.run();
        work.done = true;
        return nullptr;
    }, owner);
    pthread_attr_destroy(&attr);
    if (error) {
        delete owner;
        return false;
    }
    return true;
}

inline std::shared_ptr<PreferenceJob> start(const std::string &profile, const std::string &directory,
                                            const Transaction &base, std::optional<bool> save) try {
    auto job = std::make_shared<PreferenceJob>();
    job->profile_ = profile;
    job->directory_ = directory;
    job->transaction_ = base;
    job->save = save;
    if (!start_worker(job)) return {};
    return job;
} catch (const std::bad_alloc &) {
    return {};
}

} // namespace SzpontDesktop::ClipboardPreferences
