#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
#include <charconv>
#include <chrono>
#include <memory>
#include <pthread.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace SzpontDesktop {

class LaunchHistory {
    using List = std::vector<std::string>;
    using Save = SzpontUI::ProfileSave;
    static constexpr size_t limit = 16;
    static constexpr const char *profile = "launch-history";
    struct State {
        List ids;
        uint64_t revision{}, generation{};
        bool enabled{true};
    };
    enum class Action { Launch, Remove, Clear, Enable, Disable };
    struct Edit { std::string id; Action action; };
    using Edits = std::vector<Edit>;

    static bool valid(const std::string &id) {
        return !id.empty() && id.size() <= 1024 && id.find('/') == std::string::npos &&
               std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    static void apply(State &state, const Edits &edits) {
        auto &ids = state.ids;
        for (const auto &edit : edits) {
            if (edit.id.empty()) {
                ids.clear();
                if (edit.action != Action::Clear) state.enabled = edit.action == Action::Enable;
                continue;
            }
            if (!state.enabled) continue;
            ids.erase(std::remove(ids.begin(), ids.end(), edit.id), ids.end());
            if (edit.action == Action::Launch) ids.insert(ids.begin(), edit.id);
            if (ids.size() > limit) ids.pop_back();
        }
    }

    static bool read_private(int fd, std::string &data, off_t maximum) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
            st.st_size < 0 || st.st_size > maximum) return false;
        data.resize(st.st_size);
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    static bool load(int fd, State &state) {
        std::string data;
        if (!read_private(fd, data, 1025 * limit + 64)) return false;
        // A slash cannot start a legacy desktop ID. Legacy lists belong to generation zero.
        size_t pos = 0;
        if (!data.empty() && data.front() == '/') {
            if (data.compare(0, 4, "/v1 ")) return false;
            const char *cursor = data.data() + 4, *end = data.data() + data.size();
            auto number = [&](uint64_t &value) {
                auto result = std::from_chars(cursor, end, value);
                cursor = result.ptr;
                return result.ec == std::errc{} && cursor != end && *cursor++ == ' ';
            };
            if (!number(state.revision) || !number(state.generation) || !state.revision ||
                end - cursor < 2 || cursor[1] != '\n' ||
                (*cursor != '0' && *cursor != '1')) return false;
            state.enabled = *cursor == '1';
            pos = cursor + 2 - data.data();
            if (!state.enabled && (!state.generation || pos != data.size())) return false;
        }
        auto &ids = state.ids;
        while (pos < data.size()) {
            auto end = data.find('\n', pos);
            if (end == std::string::npos || ids.size() == limit) return false;
            auto id = data.substr(pos, end - pos);
            if (!valid(id) || std::find(ids.begin(), ids.end(), id) != ids.end()) return false;
            ids.push_back(std::move(id));
            pos = end + 1;
        }
        return true;
    }

    // Redo only an empty reset, never a snapshot of application IDs. The
    // launch-history lock serializes both files, including journal retirement.
    struct Reset {
        uint64_t revision{}, base{}, target{};
        bool enabled{};

        static bool load_record(int fd, Reset &record) {
            std::string data;
            if (!read_private(fd, data, 80)) return false;
            if (data == "/done\n") return true;
            if (data.compare(0, 4, "/v1 ")) return false;
            const char *cursor = data.data() + 4, *end = data.data() + data.size();
            for (auto field : {&record.revision, &record.base, &record.target}) {
                auto number = std::from_chars(cursor, end, *field);
                cursor = number.ptr;
                if (number.ec != std::errc{} || cursor == end || *cursor++ != ' ') return false;
            }
            if (end - cursor != 2 || cursor[1] != '\n' || (*cursor != '0' && *cursor != '1')) return false;
            record.enabled = *cursor == '1';
            return record.revision != UINT64_MAX && record.target && record.base != record.target;
        }
    };

    // A blocked profile lock can outlive logout. The worker owns its wakeup
    // descriptor and account snapshot, never the desktop or its callbacks.
    struct Job {
        const int fd{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
        ~Job() { if (fd >= 0) close(fd); }
        const std::string home_ = getenv("HOME") ? getenv("HOME") : "";
        const std::string directory_ = SzpontUI::ProfileIO::profile_directory();
        bool attached() const {
            auto home = getenv("HOME");
            if (!home || home_ != home || home_.empty() || home_.front() != '/' || directory_.find(home_ + "/") != 0 ||
                directory_ != SzpontUI::ProfileIO::profile_directory() || directory_.find("/../") != std::string::npos)
                return false;
            // Do not follow a redirected configuration tree into another account.
            for (size_t end = home_.size();; end = directory_.find('/', end + 1)) {
                struct stat st{};
                if (lstat(directory_.substr(0, end).c_str(), &st)) return end != home_.size() && errno == ENOENT;
                if (!S_ISDIR(st.st_mode) || st.st_uid != geteuid()) return false;
                if (end == std::string::npos) return true;
            }
        }

        Edits batch;
        State published;
        uint64_t base{}, target{}, attempted{};
        Save result{};
        bool stale{}, barrier{};
        std::atomic<bool> done{false}, cancelled{false}, recovering{false};

        static constexpr const char *journal = "launch-history-reset";

        Save record(const Reset &reset) {
            using namespace SzpontUI;
            Reset actual;
            std::string error;
            return ProfileIO::update_profile(journal, actual, Reset::load_record,
                [](const Reset &) { return Save::Saved; }, [&](FILE *out) {
                    if (!reset.target) return fputs("/done\n", out) >= 0;
                    return fprintf(out, "/v1 %lu %lu %lu %d\n", (unsigned long)reset.revision,
                                   (unsigned long)reset.base, (unsigned long)reset.target, int(reset.enabled)) > 0;
                }, error, [&](const std::string &path, int) {
                    return !cancelled && attached() && path == directory_ + "/launch-history-reset.conf";
                });
        }

        Save publish(SzpontUI::ProfileIO::ProfileFile &file) {
            std::string error;
            State actual;
            return file.publish([&](FILE *out) {
                if (fprintf(out, "/v1 %lu %lu %d\n", (unsigned long)published.revision,
                            (unsigned long)published.generation, int(published.enabled)) < 0) return false;
                for (const auto &id : published.ids) if (fprintf(out, "%s\n", id.c_str()) < 0) return false;
                return true;
            }, [&](const std::string &path, int) {
                return !cancelled && attached() && path == directory_ + "/launch-history.conf";
            }, error, SzpontUI::ProfileIO::reader(actual, load));
        }

        Save process() {
            using namespace SzpontUI;
            if (cancelled || !attached()) return Save::Failed;
            ProfileIO::ProfileFile file(profile);
            auto state = file.open_locked(true);
            if (state != ProfileRead::Loaded || cancelled || !attached()) return Save::Failed;
            published = {};
            state = ProfileIO::snapshot(file, published, load);
            if (state == ProfileRead::Conflict) return Save::Conflict;
            if (state == ProfileRead::Unreadable) return Save::Failed;
            auto reset = ProfileIO::read_profile<Reset>(journal, {}, Reset::load_record, &state);
            if (reset.target || !published.enabled) recovering = true;
            if (state == ProfileRead::Conflict) return Save::Conflict;
            if (state == ProfileRead::Unreadable || cancelled || !attached()) return Save::Failed;

            // An observed rename may still lack its directory barrier. Confirm
            // it before relying on the journal or retiring an installed reset.
            if ((reset.target || barrier || attempted) && !sync_parent_directory(directory_ + "/launch-history.conf"))
                return Save::PublishedUnsynced;
            barrier = false;
            if (reset.target) {
                if (published.revision == reset.revision && published.generation == reset.base) {
                    published = {{}, reset.revision + 1, reset.target, reset.enabled};
                    auto status = publish(file);
                    if (status != Save::Saved) return status;
                }
                barrier = true;
                auto status = record({});
                if (status != Save::Saved) return status;
                barrier = false;
                // Recovery consumed this snapshot. Never reuse its old CAS base.
                if (published.generation == reset.target) {
                    stale = published.generation != (target ? target : base);
                    return Save::Saved;
                }
            }

            stale = published.generation != base;
            if (target && published.generation == target) {
                stale = false;
                return Save::Saved;
            }
            if (stale || batch.empty() || (attempted && published.revision >= attempted)) return Save::Saved;
            if (published.revision == UINT64_MAX) return Save::Failed;
            const bool resetting = batch.front().id.empty();
            if (resetting) {
                uint64_t token;
                if (getentropy(&token, sizeof(token)) || !token || token == base) return Save::Failed;
                target = token;
                reset = {published.revision, base, target, batch.front().action == Action::Enable ||
                         (batch.front().action == Action::Clear && published.enabled)};
                auto status = record(reset);
                if (status != Save::Saved) return status;
                published.generation = target;
            }
            ++published.revision;
            apply(published, batch);
            attempted = published.revision;
            auto status = publish(file);
            if (status == Save::Failed) attempted = 0;
            if (status != Save::Saved || !resetting) return status;
            barrier = true;
            return record({});
        }
    };

    using Clock = std::chrono::steady_clock;
    std::shared_ptr<Job> job_ = std::make_shared<Job>();
    Edits pending_;
    State saved_;
    bool ready_{}, enabled_{};
    Clock::time_point check_{};
    pthread_t thread_{};
    bool running_{}, refresh_{}, finished_{}, draining_{}, paused_{}, conflict_{};
    Clock::time_point next_{};
    int delay_{1};
    Save last_{Save::Saved};

    bool dirty() const { return !job_->batch.empty() || !pending_.empty(); }

    void retry(Save status) {
        next_ = Clock::now() + std::chrono::seconds(delay_);
        delay_ = std::min(16, delay_ * 2);
        notify(status);
    }

    void start() {
        if (running_ || finished_ || paused_ || (!refresh_ && !dirty()) || Clock::now() < next_) return;
        // A pending disable supersedes even a failed launch write. Resolve
        // earlier resets in order, since they may already own a generation.
        if (!pending_.empty() && pending_.front().action == Action::Disable &&
            !job_->batch.empty() && !job_->batch.front().id.empty()) {
            job_->batch.clear();
            job_->attempted = 0;
        }
        // Keep the unacknowledged prefix intact, even across thread creation failures.
        if (job_->batch.empty()) {
            job_->base = saved_.generation;
            // Publish resets separately so recovery never needs to log IDs.
            auto end = std::find_if(pending_.begin(), pending_.end(), [](const Edit &e) { return e.id.empty(); });
            if (end == pending_.begin() && end != pending_.end()) ++end;
            job_->batch.assign(pending_.begin(), end);
            pending_.erase(pending_.begin(), end);
        }
        job_->done = false;
        auto *owner = new (std::nothrow) std::shared_ptr<Job>(job_);
        running_ = owner && !pthread_create(&thread_, nullptr, [](void *arg) -> void * {
            std::unique_ptr<std::shared_ptr<Job>> holder(static_cast<std::shared_ptr<Job> *>(arg));
            auto &job = **holder;
            try { job.result = job.process(); }
            catch (const std::bad_alloc &) { job.result = Save::Failed; }
            job.done = true;
            if (job.fd >= 0) while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
            return nullptr;
        }, owner);
        if (!running_) { delete owner; retry(Save::Failed); }
        else refresh_ = false;
    }

    void notify(Save status) {
        last_ = status;
        auto view = saved_;
        apply(view, job_->batch);
        apply(view, pending_);
        enabled_ = ready_ && view.enabled && !conflict_;
        if (!enabled()) view.ids.clear();
        if (changed) changed(view.ids, ready_, enabled_, dirty(), status);
    }

public:
    const int fd{job_->fd};
    std::function<void(const List &, bool, bool, bool, Save)> changed;
    LaunchHistory() = default;
    LaunchHistory(const LaunchHistory &) = delete;
    LaunchHistory &operator=(const LaunchHistory &) = delete;
    ~LaunchHistory() { finish(); }
    void refresh() { if (!draining_) { refresh_ = true; start(); } }
    bool enabled() const { return enabled_ && last_ == Save::Saved && !job_->recovering; }
    uint64_t generation() const { return saved_.generation; }
    void set_enabled(bool value) {
        if (draining_ || !ready_ || value == enabled_) return;
        conflict_ = false;
        pending_.clear();
        pending_.push_back({{}, value ? Action::Enable : Action::Disable});
        notify(last_);
        start();
    }
    void edit(const std::string &id, bool remove) {
        if (draining_ || !enabled() || (!valid(id) && !(remove && id.empty()))) return;
        pending_.push_back({id, id.empty() ? Action::Clear : remove ? Action::Remove : Action::Launch});
        notify(last_);
        start();
    }
    void poll() {
        if (finished_) return;
        if (!running_) {
            if (!draining_ && Clock::now() >= check_) refresh_ = true;
            return start();
        }
        if (!job_->done) return;
        pthread_join(thread_, nullptr);
        eventfd_t count;
        if (fd >= 0) while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
        running_ = false;
        auto status = job_->result;
        if (status != Save::Saved) {
            refresh_ = true;
            return retry(status);
        }
        auto preference = [](const Edit &e) { return e.action == Action::Enable || e.action == Action::Disable; };
        auto desired = saved_;
        apply(desired, job_->batch);
        apply(desired, pending_);
        bool overridden = job_->stale && desired.enabled != job_->published.enabled &&
            (std::any_of(pending_.begin(), pending_.end(), preference) ||
             std::any_of(job_->batch.begin(), job_->batch.end(), preference));
        if (job_->stale) pending_.clear();
        saved_ = std::move(job_->published);
        ready_ = true;
        check_ = Clock::now() + std::chrono::seconds(3);
        job_->batch.clear();
        job_->target = job_->attempted = 0;
        job_->barrier = false;
        job_->recovering = false;
        if (overridden) conflict_ = true;
        if (!saved_.enabled) conflict_ = false;
        delay_ = 1;
        next_ = {};
        notify(conflict_ ? Save::Conflict : status);
        start();
    }
    void drain() {
        draining_ = true;
        paused_ = false;
        next_ = {};
        if (conflict_) refresh_ = true;
        poll();
    }
    bool unresolved() const {
        return !job_->directory_.empty() && (running_ || dirty() || refresh_ || conflict_ || !ready_);
    }
    Save status() const { return last_; }
    bool busy() const { return running_; }
    void pause() { paused_ = true; }
    void resume() {
        if (!draining_) return;
        draining_ = paused_ = false;
        refresh();
    }
    void finish() {
        if (finished_) return;
        changed = {};
        refresh_ = false;
        const auto deadline = Clock::now() + std::chrono::milliseconds(500);
        next_ = {}; // Give deferred changes one final chance without waiting for backoff.
        while (!draining_ && (running_ || dirty()) && Clock::now() < deadline) {
            poll();
            if (!running_) break;
            usleep(5000);
        }
        finished_ = true;
        if (running_) {
            job_->cancelled = true;
            pthread_detach(thread_);
        }
        if (unresolved()) fputs("[szpontdesktop] Launch history unconfirmed at exit.\n", stderr);
    }
};

} // namespace SzpontDesktop
