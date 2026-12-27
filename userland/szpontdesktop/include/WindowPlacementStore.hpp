#pragma once

#include "WorkspaceRules.hpp"
#include <SzpontUI/Core/Geometry.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <memory>
#include <optional>
#include <vector>
#include <pthread.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {

enum class PlacementSave { Confirmed, Publishing, Recovering, AwaitingSync, Busy, Failed };
enum class Placement { Floating, Left, Right, TopLeft, TopRight, BottomLeft, BottomRight,
                       Horizontal, Vertical, Maximized };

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
        return WorkspaceRules::valid_id(id);
    }

    using Rules = WorkspaceRules::Values;
    struct RuleSnapshot {
        std::string directory;
        Rules values;
        Rules conflicts; // Unacknowledged WM choices that diverged from disk.
    };

    static bool read_rules(RuleSnapshot &out) {
        RuleSnapshot snapshot;
        if (access_rules(snapshot, {}) != SzpontUI::ProfileSave::Saved) return false;
        out = std::move(snapshot);
        return true;
    }

    static SzpontUI::ProfileSave update_rules(RuleSnapshot base, const Rules &changes) {
        if (changes.empty() || base.directory.empty()) return SzpontUI::ProfileSave::Failed;
        return access_rules(base, changes);
    }

    static bool keep_saved_rule(RuleSnapshot seen, const std::string &id) {
        return seen.conflicts.count(id) && access_rules(seen, {}, id) == SzpontUI::ProfileSave::Saved;
    }

    // Check on demand before routing a new window. Never replace an edit
    // owned by the asynchronous publisher or awaiting journal recovery.
    void refresh_rules() {
        if (running_ && job_.done) flush(false, true);
        if (job_.abandoned || !attached(job_)) return;
        const auto path = job_.directory + "/window-placement.conf";
        file_version_t version{};
        if (szpont_lversion(path.c_str(), &version)) {
            if (errno != ENOENT) return;
        } else if (same_version(version, rules_version_)) return;
        RuleSnapshot snapshot;
        if (!read_rules(snapshot) || snapshot.directory != job_.directory) return;
        records_.erase(std::remove_if(records_.begin(), records_.end(), [&](const Record &row) {
            return row.rule() && !frozen_rules_.count(row.app);
        }), records_.end());
        // During a concurrent insertion the union can temporarily exceed the
        // disk limit. Never evict a dirty key to make room for a clean one.
        for (const auto &[app, target] : snapshot.values)
            if (!frozen_rules_.count(app) && !lookup(pending_, app, workspace_slot))
                records_.push_back({app, workspace_slot, Placement::Floating, {}, {}, target - 1});
        for (const auto &row : pending_) if (row.rule()) {
            set_base(records_, row, nullptr);
            records_.push_back(row);
        }
        rules_version_ = version;
    }

    std::optional<unsigned> workspace_for(const std::string &app) const {
        auto *row = find(app, workspace_slot);
        return row ? row->workspace : std::nullopt;
    }

    void set_workspace(const std::string &app, std::optional<unsigned> target) {
        if (!valid_rule_id(app) || (target && *target >= WorkspaceRules::count) ||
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
    static constexpr size_t limit = WorkspaceRules::limit;
    static constexpr const char *name = "window-placement";
    static constexpr const char *pending_name = "window-placement-pending";
    struct Journal {
        List base, attempted, edits;
    };
    struct Job {
        const std::string home = getenv("HOME") ? getenv("HOME") : "";
        const std::string directory = SzpontUI::ProfileIO::profile_directory();
        List base, edit_base, edits, unconfirmed;
        bool recover{true}, reconciled{};
        std::atomic<bool> done{}, abandoned{};
        std::atomic<PlacementSave> state{PlacementSave::Recovering};
    };
    std::shared_ptr<Job> storage_ = std::make_shared<Job>();
    Job &job_ = *storage_;
    pthread_t thread_{};
    List records_, pending_, pending_base_;
    file_version_t rules_version_{};
    Rules frozen_rules_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point retry_{}, final_retry_{};
    bool running_{};
    unsigned failures_{};

    void freeze() {
        for (const auto &row : pending_) {
            if (row.rule()) frozen_rules_[row.app] = row.workspace ? *row.workspace + 1 : 0;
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
        if (job_.reconciled) {
            frozen_rules_.clear();
            rules_version_ = {};
            records_ = job_.base;
            for (const auto &row : pending_) put(records_, row);
        }
        return true;
    }

    static void attempt(Job &job) {
        job.reconciled = false;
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
                unsigned desktop;
                Record rule{{}, workspace_slot, Placement::Floating, {}, {}};
                if (!WorkspaceRules::parse(std::string_view(data).substr(start, end - start), rule.app, desktop, journal)) continue;
                if (desktop) rule.workspace = desktop - 1;
                put(rows, rule);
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

    static SzpontUI::ProfileSave access_rules(RuleSnapshot &base, const Rules &changes, const std::string &keep = {}) {
        using namespace SzpontUI;
        Job job;
        const bool writing = !changes.empty() || !keep.empty();
        if (getuid() != geteuid() || !attached(job) || (writing && job.directory != base.directory) ||
            !lock_available(job, pending_name)) return ProfileSave::Failed;
        // Same lock order as publish(). The journal belongs to the WM; an
        // unacknowledged edit reserves its key even if already visible on disk.
        ProfileIO::ProfileFile log(pending_name), file(name);
        Journal journal;
        auto state = log.open_locked(writing);
        if (state == ProfileRead::Loaded) state = ProfileIO::snapshot(log, journal, load_journal);
        if (!readable(state) || !lock_available(job, name)) return ProfileSave::Failed;
        const auto path = job.directory + "/window-placement.conf";
        std::string data, other;
        state = file.open_locked(writing);
        if (state == ProfileRead::Loaded) state = file.snapshot([&](int fd, const std::string &target) {
            return target == path && read_data(fd, data, 320 * limit * 2);
        });
        if (!readable(state) || !attached(job)) return ProfileSave::Failed;
        Rules current;
        for (std::string_view tail(data); !tail.empty();) {
            auto end = tail.find('\n');
            if (end == tail.npos) return ProfileSave::Failed;
            auto line = tail.substr(0, end);
            if (line.substr(0, 3) == "w1 ") {
                std::string id;
                unsigned target;
                if (!WorkspaceRules::parse(line, id, target) || !current.emplace(id, target).second ||
                    current.size() > limit) return ProfileSave::Failed;
            } else other.append(tail.substr(0, end + 1));
            tail.remove_prefix(end + 1);
        }
        List rows;
        decode(data, rows);
        if (!keep.empty()) {
            auto *edit = lookup(journal.edits, keep, workspace_slot);
            if (!edit || applicable(journal, rows, *edit) ||
                WorkspaceRules::get(current, keep) != WorkspaceRules::get(base.values, keep) ||
                (edit->workspace ? *edit->workspace + 1 : 0) != base.conflicts.at(keep)) return ProfileSave::Conflict;
            auto expected = encode(journal);
            const Record key = *edit;
            for (auto *part : {&journal.base, &journal.attempted, &journal.edits}) set_base(*part, key, nullptr);
            return replace_log(job, log, job.directory + "/window-placement-pending.conf", expected, encode(journal))
                ? ProfileSave::Saved : ProfileSave::Failed;
        }
        if (!writing) {
            Rules conflicts;
            for (const auto &edit : journal.edits) if (edit.rule()) {
                if (!applicable(journal, rows, edit)) {
                    conflicts[edit.app] = edit.workspace ? *edit.workspace + 1 : 0;
                    continue;
                }
                if (edit.workspace) current[edit.app] = *edit.workspace + 1;
                else current.erase(edit.app);
            }
            if (current.size() > limit) return ProfileSave::Failed;
            base = {job.directory, std::move(current), std::move(conflicts)};
            return ProfileSave::Saved;
        }
        for (const auto &[id, target] : changes) {
            if (!valid_rule_id(id) || target > WorkspaceRules::count) return ProfileSave::Failed;
            auto now = WorkspaceRules::get(current, id);
            if (auto *pending = lookup(journal.edits, id, workspace_slot)) {
                // The only allowed resolution here is the explicitly reviewed
                // pending value. The next WM checkpoint acknowledges it.
                if (!base.conflicts.count(id) || base.conflicts.at(id) != target ||
                    (pending->workspace ? *pending->workspace + 1 : 0) != target) return ProfileSave::Conflict;
            }
            if (now != target && now != WorkspaceRules::get(base.values, id)) return ProfileSave::Conflict;
            if (target) current[id] = target;
            else current.erase(id);
        }
        // Leave space for unacknowledged additions. Otherwise their next
        // replay could evict a rule outside the user's selection.
        size_t reserved = current.size();
        for (const auto &edit : journal.edits)
            if (edit.rule() && edit.workspace && !current.count(edit.app)) ++reserved;
        if (reserved > limit) return ProfileSave::Failed;
        other += WorkspaceRules::encode(current);
        if (other.size() > 320 * limit * 2) return ProfileSave::Failed;
        if (install(job, file, path, other)) return ProfileSave::Saved;
        return job.state == PlacementSave::AwaitingSync ? ProfileSave::PublishedUnsynced : ProfileSave::Failed;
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
        Journal next, conflicts;
        for (const auto &edit : journal.edits) {
            if (!applicable(journal, current, edit)) {
                if (edit.rule()) {
                    // Preserve both choices until the account owner resolves
                    // the collision. Unrelated geometry can still be saved.
                    set_base(conflicts.base, edit, lookup(journal.base, edit.app, edit.slot));
                    set_base(conflicts.attempted, edit, lookup(journal.attempted, edit.app, edit.slot));
                    put(conflicts.edits, edit);
                    continue;
                }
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
            for (const auto &row : conflicts.base) put(next.base, row);
            for (const auto &row : conflicts.attempted) put(next.attempted, row);
            for (const auto &row : conflicts.edits) put(next.edits, row);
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
        const auto expected = next.edits.empty() ? checkpoint : encode(next);
        const auto remaining = encode(conflicts);
        if (expected != remaining && !replace_log(job, log, log_path, expected, remaining)) return;
        // Conflicts remain durable in the log, but unrelated published slots
        // no longer need the in-flight overlay on the display thread.
        job.reconciled = true;
        job.recover = !conflicts.edits.empty();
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
