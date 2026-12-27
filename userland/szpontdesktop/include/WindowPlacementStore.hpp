#pragma once

#include "WindowManager.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

class WindowPlacementStore {
public:
    static constexpr int slots = 16;
    // One application-wide key independent of the per-window geometry slots.
    static constexpr int workspace_slot = -1;
    struct Record {
        std::string app;
        int slot;
        Placement placement;
        SzpontUI::Rect floating, area;
        std::optional<unsigned> workspace{}; // Empty on a rule means a journaled removal.
        bool rule() const { return slot == workspace_slot; }
        bool removed() const { return rule() && !workspace; }
        bool operator==(const Record &other) const {
            return app == other.app && slot == other.slot && placement == other.placement &&
                   floating == other.floating && area == other.area && workspace == other.workspace;
        }
    };

    static bool valid_id(const std::string &id) {
        return !id.empty() && id.size() <= 255 &&
            std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    static bool valid_rule_id(const std::string &id) {
        return valid_id(id) && id.find('/') == std::string::npos &&
               id.front() != ' ' && id.back() != ' ' && id != "." && id != "..";
    }

    std::optional<unsigned> workspace_for(const std::string &app) const {
        auto *row = find(app, workspace_slot);
        return row ? row->workspace : std::nullopt;
    }

    void set_workspace(const std::string &app, std::optional<unsigned> target) {
        if (!valid_rule_id(app) || (target && *target >= WindowManager::workspace_count) ||
            workspace_for(app) == target) return;
        remember({app, workspace_slot, Placement::Floating, {}, {}, target});
    }

    WindowPlacementStore() {
        using namespace SzpontUI;
        if (!attached(job_) || !lock_available(job_, name) || !lock_available(job_, pending_name)) return;
        ProfileRead state{};
        job_.base = ProfileIO::read_profile<List>(name, {}, load, &state);
        if (!readable(state)) return;
        records_ = job_.base;
        auto journal = ProfileIO::read_profile<Journal>(pending_name, {}, load_journal, &state);
        if (!readable(state)) return;
        job_.recover = !journal.edits.empty();
        if (!job_.recover) job_.state = PlacementSave::Confirmed;
        for (const auto &row : journal.edits)
            if (applicable(journal, job_.base, row)) put(records_, row);
    }

    const Record *find(const std::string &app, int slot) const {
        return lookup(records_, app, slot);
    }

    void remember(const Record &row) {
        auto old = find(row.app, row.slot);
        if (old && *old == row) return;
        // Preserve what the user saw, even if an in-flight worker discovers
        // another writer's change to this slot before we collect it.
        if (!lookup(pending_, row.app, row.slot)) set_base(pending_base_, row, old);
        put(records_, row);
        put(pending_, row);
    }

    // Called by the desktop timer. The worker owns only its frozen batch;
    // it never follows ClientWindow pointers or uses the display connection.
    bool flush(bool final = false, bool collect_only = false) {
        if (job_.abandoned) return false;
        const auto now = Clock::now();
        if (running_) {
            if (!job_.done || !collect()) return false;
            if (!job_.recover) failures_ = 0;
            else backoff(now, final);
        }
        if (pending_.empty() && !job_.recover) return true;
        if (collect_only) return false;
        if (failures_ && now < retry_ && (!final || now < final_retry_) && pending_.empty()) return false;
        freeze();
        job_.done = false;
        auto owner = new (std::nothrow) std::shared_ptr<Job>(storage_);
        if (!owner || pthread_create(&thread_, nullptr, [](void *arg) -> void * {
            std::unique_ptr<std::shared_ptr<Job>> owner(static_cast<std::shared_ptr<Job> *>(arg));
            auto &job = **owner;
            attempt(job);
            job.done = true;
            return nullptr;
        }, owner)) {
            delete owner;
            job_.state = PlacementSave::Failed;
            backoff(now, final);
        } else running_ = true;
        return false;
    }

    PlacementSave status() const {
        auto state = job_.state.load();
        return state == PlacementSave::Confirmed && !pending_.empty() ? PlacementSave::Publishing : state;
    }

    void retry_now() { failures_ = 0; }

    // Never join a stalled profile writer or start another publication after
    // explicit consent to leave. The worker owns its frozen data until return.
    void abandon() {
        job_.abandoned = true;
        if (running_) pthread_detach(thread_);
    }

    bool finish() {
        if (job_.abandoned) return false;
        if (running_ && !collect()) return false;
        if (pending_.empty() && !job_.recover) return true;
        freeze();
        attempt(job_);
        return !job_.recover;
    }

private:
    using List = std::vector<Record>;
    static constexpr size_t limit = 128;
    static constexpr const char *name = "window-placement";
    static constexpr const char *pending_name = "window-placement-pending";
    struct Journal {
        List base, attempted, edits;
    };
    struct Job {
        const std::string home = getenv("HOME") ? getenv("HOME") : "";
        const std::string directory = SzpontUI::ProfileIO::profile_directory();
        List base, edit_base, edits, unconfirmed;
        bool recover{true};
        std::atomic<bool> done{}, abandoned{};
        std::atomic<PlacementSave> state{PlacementSave::Recovering};
    };
    std::shared_ptr<Job> storage_ = std::make_shared<Job>();
    Job &job_ = *storage_;
    pthread_t thread_{};
    List records_, pending_, pending_base_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point retry_{}, final_retry_{};
    bool running_{};
    unsigned failures_{};

    void freeze() {
        for (const auto &row : pending_) {
            if (!lookup(job_.edits, row.app, row.slot))
                set_base(job_.edit_base, row, lookup(pending_base_, row.app, row.slot));
            put(job_.edits, row);
        }
        pending_.clear();
        pending_base_.clear();
        job_.recover = true;
    }

    bool collect() {
        if (pthread_join(thread_, nullptr)) return false;
        running_ = false;
        if (!job_.recover) {
            records_ = job_.base;
            for (const auto &row : pending_) put(records_, row);
        }
        return true;
    }

    static void attempt(Job &job) {
        job.state = job.edits.empty() ? PlacementSave::Recovering : PlacementSave::Publishing;
        try { publish(job); } catch (const std::bad_alloc &) { /* retain the batch for retry */ }
        if (!job.recover) job.state = PlacementSave::Confirmed;
        else if (job.state != PlacementSave::Busy && job.state != PlacementSave::AwaitingSync)
            job.state = PlacementSave::Failed;
    }

    void backoff(Clock::time_point now, bool final) {
        retry_ = now + std::chrono::milliseconds(750 << failures_);
        final_retry_ = final ? now + std::chrono::milliseconds(150) : now;
        if (failures_ < 5) ++failures_;
    }

    static bool attached(const Job &job) {
        const auto &home_ = job.home, &directory_ = job.directory;
        const char *home = getenv("HOME");
        if (!home || home_ != home || home_.empty() || home_[0] != '/' || directory_.find(home_ + "/") != 0 ||
            directory_.find("/../") != std::string::npos || directory_ != SzpontUI::ProfileIO::profile_directory())
            return false;
        for (size_t end = home_.size();; end = directory_.find('/', end + 1)) {
            struct stat st{};
            if (lstat(directory_.substr(0, end).c_str(), &st)) return end != home_.size() && errno == ENOENT;
            if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return false;
            if (end == std::string::npos) return true;
        }
    }

    static void put(List &list, const Record &row) {
        auto it = std::find_if(list.begin(), list.end(), [&](const Record &other) {
            return row.slot == other.slot && row.app == other.app;
        });
        if (it != list.end()) list.erase(it);
        else if (list.size() >= limit) {
            // Geometry churn must never evict an explicit application rule.
            auto same_kind = [&](const Record &other) { return other.rule() == row.rule(); };
            if (std::count_if(list.begin(), list.end(), same_kind) >= int(limit))
                list.erase(std::find_if(list.begin(), list.end(), same_kind));
        }
        list.push_back(row);
    }

    static void set_base(List &rows, const Record &key, const Record *base) {
        if (base) put(rows, *base);
        else if (auto *old = lookup(rows, key.app, key.slot)) rows.erase(rows.begin() + (old - rows.data()));
    }

    // ProfileFile acquires a blocking flock. Defer busy profiles to the next
    // timer tick rather than queuing a joinable worker behind a stalled writer.
    static bool lock_available(Job &job, const char *profile) {
        const auto path = job.directory + "/." + profile + ".lock";
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) return errno == ENOENT;
        struct stat st{};
        bool available = !fstat(fd, &st) && S_ISREG(st.st_mode);
        if (available && flock(fd, LOCK_EX | LOCK_NB)) {
            available = false;
            if (errno == EAGAIN || errno == EWOULDBLOCK) job.state = PlacementSave::Busy;
        }
        close(fd);
        return available;
    }

    static bool read_data(int fd, std::string &data, size_t maximum) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 0 || st.st_size > off_t(maximum)) return false;
        data.resize(st.st_size);
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    static bool load(int fd, List &rows) {
        std::string data;
        if (!read_data(fd, data, 320 * limit * 2)) return false;
        decode(data, rows);
        return true;
    }

    static void decode(const std::string &data, List &rows, bool journal = false) {
        // Versioned rows: fixed numeric prefix, then the literal WM_CLASS
        // (including spaces). Ignore damaged rows without losing other apps.
        for (size_t pos = 0; pos < data.size();) {
            const auto end = data.find('\n', pos);
            if (end == std::string::npos) break;
            auto start = pos;
            pos = end + 1;
            if (end - start > 319) continue;
            if (!data.compare(start, 3, "w1 ")) {
                // Zero is a deletion in the log; desktop numbers on disk start at one.
                auto sep = data.find(' ', start + 3);
                int desktop;
                if (sep >= end || !SzpontUI::ProfileIO::integer(data.substr(start + 3, sep - start - 3),
                        journal ? 0 : 1, WindowManager::workspace_count, desktop)) continue;
                Record rule{data.substr(sep + 1, end - sep - 1), workspace_slot, Placement::Floating, {}, {}};
                if (desktop) rule.workspace = desktop - 1;
                if (valid_rule_id(rule.app)) put(rows, rule);
                continue;
            }
            if (data.compare(start, 3, "v1 ")) continue;
            start += 3;
            auto number = [&](int &out, int min = 0, int max = UINT16_MAX) {
                auto sep = data.find(' ', start);
                if (sep >= end || sep - start > 5 ||
                    !SzpontUI::ProfileIO::integer(data.substr(start, sep - start), min, max, out)) return false;
                start = sep + 1;
                return true;
            };
            Record row{};
            int state;
            auto &r = row.floating, &a = row.area;
            if (!number(row.slot, 0, slots - 1) || !number(state, 0, int(Placement::Maximized)) ||
                !number(r.x) || !number(r.y) || !number(r.width, 1) || !number(r.height, 1) ||
                !number(a.x) || !number(a.y) || !number(a.width, 1) || !number(a.height, 1) ||
                a.right() > UINT16_MAX || a.bottom() > UINT16_MAX) continue;
            row.app = data.substr(start, end - start);
            row.placement = static_cast<Placement>(state);
            if (valid_id(row.app)) put(rows, row);
        }
    }

    static bool same_object(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    static bool same_version(const file_version_t &a, const file_version_t &b) {
        return same_object(a, b) && a.changes == b.changes;
    }

    static const Record *lookup(const List &rows, const std::string &app, int slot) {
        for (const auto &row : rows) if (row.slot == slot && row.app == app) return &row;
        return nullptr;
    }

    static bool applicable(const Journal &journal, const List &current, const Record &edit) {
        const auto *now = lookup(current, edit.app, edit.slot);
        const auto *base = lookup(journal.base, edit.app, edit.slot);
        const auto *previous = lookup(journal.attempted, edit.app, edit.slot);
        if (!now) return !base || base->removed() || (previous && previous->removed());
        return *now == edit || (base && *now == *base) || (previous && *now == *previous);
    }

    static bool readable(SzpontUI::ProfileRead state) {
        return state == SzpontUI::ProfileRead::Loaded || state == SzpontUI::ProfileRead::Missing;
    }

    static std::string encode(const List &rows) {
        std::string data;
        for (const auto &row : rows) {
            if (row.rule()) {
                data += "w1 " + std::to_string(row.workspace ? *row.workspace + 1 : 0) + " " + row.app + '\n';
                continue;
            }
            const auto &r = row.floating, &a = row.area;
            char prefix[128];
            snprintf(prefix, sizeof(prefix), "v1 %d %d %d %d %d %d %d %d %d %d ", row.slot,
                     int(row.placement), r.x, r.y, r.width, r.height, a.x, a.y, a.width, a.height);
            data += prefix;
            data += row.app;
            data += '\n';
        }
        return data;
    }

    // A missing baseline row means the slot was absent. Keep the last attempted
    // value separately: a newer edit may arrive before its rename is confirmed.
    static std::string encode(const Journal &journal) {
        return "base-v1\n" + encode(journal.base) + "attempted\n" + encode(journal.attempted) +
               "edits\n" + encode(journal.edits) + "end\n";
    }

    static bool load_journal(int fd, Journal &journal) {
        std::string data;
        if (!read_data(fd, data, 3 * 320 * limit * 2 + 64)) return false;
        auto split = data.find("\nattempted\n"), edits = data.find("\nedits\n");
        if (split == std::string::npos || edits == std::string::npos || split >= edits) return false;
        decode(data.substr(0, split + 1), journal.base, true);
        decode(data.substr(split + 1, edits - split), journal.attempted, true);
        decode(data.substr(edits + 1), journal.edits, true);
        // Unlike a best-effort geometry profile, a truncated log must never
        // silently turn an unknown baseline into permission to create a slot.
        return encode(journal) == data;
    }

    static bool confirm(const Job &job, const std::string &path, const file_version_t &version) {
        file_version_t parent{}, named{};
        int fd = open(job.directory.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        bool synced = !fversion(fd, &parent) && !szpont_lversion(path.c_str(), &named) &&
                      same_version(named, version) && !fsync(fd);
        return !close(fd) && synced && attached(job) && !szpont_lversion(job.directory.c_str(), &named) &&
               same_object(parent, named) && !szpont_lversion(path.c_str(), &named) && same_version(named, version);
    }

    static bool install(Job &job, SzpontUI::ProfileIO::ProfileFile &file,
                        const std::string &path, const std::string &data) {
        using namespace SzpontUI;
        if (job.abandoned) return false;
        std::string error;
        file_version_t staged{}, named{};
        auto result = file.publish([&](FILE *out) {
            return fwrite(data.data(), 1, data.size(), out) == data.size();
        }, [&](const std::string &target, int fd) {
            return !job.abandoned && target == path && attached(job) && !fversion(fd, &staged);
        }, error, [&](int fd, const std::string &) {
            std::string actual;
            return read_data(fd, actual, data.size()) && actual == data;
        });
        if (result == ProfileSave::PublishedUnsynced) job.state = PlacementSave::AwaitingSync;
        if (result != ProfileSave::Saved) return false;
        return attached(job) && !szpont_lversion(path.c_str(), &named) && same_version(staged, named);
    }

    static void publish(Job &job) {
        using namespace SzpontUI;
        if (job.abandoned || !attached(job) || !lock_available(job, pending_name)) return;
        // Always lock the log first. Checkpoint new edits even when the main
        // profile is unreadable, then hold this lock through acknowledgement.
        ProfileIO::ProfileFile log(pending_name);
        if (log.open_locked(true) != ProfileRead::Loaded || !attached(job)) return;
        const auto log_path = job.directory + "/" + pending_name + ".conf";
        Journal journal;
        file_version_t logged{};
        auto state = log.snapshot([&](int fd, const std::string &target) {
            return target == log_path && !fversion(fd, &logged) && load_journal(fd, journal);
        });
        if (!readable(state)) return;
        auto snapshot = encode(journal);
        List submitted;
        for (const auto &edit : job.edits) {
            const auto *base = lookup(job.edit_base, edit.app, edit.slot);
            if (const auto *logged_edit = lookup(journal.edits, edit.app, edit.slot)) {
                // Another session may have checkpointed this slot while we
                // waited for the lock. Only supersede a value we actually saw.
                auto *previous = lookup(job.unconfirmed, edit.app, edit.slot);
                if (!(base && *logged_edit == *base) && !(previous && *logged_edit == *previous)) continue;
            } else {
                set_base(journal.base, edit, base);
                put(journal.attempted, edit);
            }
            put(journal.edits, edit);
            put(submitted, edit);
        }
        const auto checkpoint = encode(journal);
        if (checkpoint != snapshot) {
            List decoded;
            decode(encode(journal.edits), decoded, true);
            if (decoded != journal.edits) return;
            if (!install(job, log, log_path, checkpoint)) {
                // The rename may already be visible. A later local edit can
                // build on this checkpoint even before its fsync succeeds.
                if (job.state == PlacementSave::AwaitingSync) job.unconfirmed = std::move(submitted);
                return;
            }
        } else if (state == ProfileRead::Loaded && !confirm(job, log_path, logged)) {
            job.state = PlacementSave::AwaitingSync;
            return;
        }
        job.edits.clear();
        job.edit_base.clear();
        job.unconfirmed.clear();

        if (job.abandoned || !lock_available(job, name)) return;
        ProfileIO::ProfileFile file(name);
        if (file.open_locked(true) != ProfileRead::Loaded || !attached(job)) return;
        const auto path = job.directory + "/window-placement.conf";
        List current;
        file_version_t version{};
        state = file.snapshot([&](int fd, const std::string &target) {
            return target == path && !fversion(fd, &version) && load(fd, current);
        });
        if (!readable(state)) return;
        List merged = current;
        Journal next;
        for (const auto &edit : journal.edits) {
            if (!applicable(journal, current, edit)) {
                fputs("[szpontdesktop] Keeping externally changed window placement slot.\n", stderr);
                continue;
            }
            const auto *now = lookup(current, edit.app, edit.slot);
            if ((now && *now == edit) || (!now && edit.removed())) continue;
            if (now) put(next.base, *now);
            put(next.edits, edit);
            if (edit.removed()) set_base(merged, edit, nullptr);
            else put(merged, edit);
        }
        if (!next.edits.empty()) {
            next.attempted = next.edits;
            const auto intent = encode(next);
            // ProfileFile's compare-and-swap uses the last snapshot as its
            // expected version. Re-open after each journal replacement.
            if (intent != checkpoint && !replace_log(job, log, log_path, checkpoint, intent)) return;
            job.state = PlacementSave::Publishing;
            if (!install(job, file, path, encode(merged))) return;
        } else if (state == ProfileRead::Loaded && !confirm(job, path, version)) {
            job.state = PlacementSave::AwaitingSync;
            return;
        }
        job.base = std::move(merged);
        if (job.abandoned) return;
        if (!journal.edits.empty() && !replace_log(job, log, log_path,
                next.edits.empty() ? checkpoint : encode(next), encode(Journal{}))) return;
        job.recover = false;
    }

    static bool replace_log(Job &job, SzpontUI::ProfileIO::ProfileFile &log, const std::string &path,
                            const std::string &expected, const std::string &replacement) {
        auto state = log.snapshot([&](int fd, const std::string &target) {
            std::string data;
            return target == path && read_data(fd, data, expected.size()) && data == expected;
        });
        return state == SzpontUI::ProfileRead::Loaded && install(job, log, path, replacement);
    }
};

} // namespace SzpontDesktop
