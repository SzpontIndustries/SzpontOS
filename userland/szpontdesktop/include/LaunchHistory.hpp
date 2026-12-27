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

    static bool load(int fd, State &state) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
            st.st_size < 0 || st.st_size > off_t(1025 * limit + 64)) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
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
        uint64_t base{};
        Save result{};
        bool sync{}, uncertain{}, stale{};
        std::atomic<bool> done{false}, cancelled{false};

        Save process() {
            using namespace SzpontUI;
            stale = false;
            if (cancelled || !attached()) return Save::Failed;
            if (batch.empty()) {
                ProfileRead state;
                published = ProfileIO::read_profile<State>(profile, {}, load, &state);
                if (state == ProfileRead::Conflict) return Save::Conflict;
                if (state == ProfileRead::Unreadable) return Save::Failed;
                stale = published.generation != base;
                if (sync && (!attached() || !sync_parent_directory(directory_ + "/launch-history.conf")))
                    return Save::PublishedUnsynced;
                return Save::Saved;
            }
            // Rebase operations, never a cached list, on the latest locked snapshot.
            std::string error;
            bool skipped = false;
            auto status = ProfileIO::update_profile(profile, published, load, [&](State &current) {
                if (cancelled || !attached()) return Save::Failed;
                // Never replay an ambiguous transaction over a newer revision. A reset
                // also invalidates edits queued while this worker waited for the lock.
                bool advanced = uncertain && current.revision >= published.revision &&
                                current.generation == published.generation;
                stale = current.generation != (advanced ? published.generation : base);
                if (advanced || stale) {
                    published = std::move(current);
                    skipped = true;
                    return Save::Conflict; // stop before publish
                }
                uncertain = false;
                if (current.revision == UINT64_MAX) return Save::Failed;
                ++current.revision;
                // Two writers may attempt the same revision after an ambiguous
                // rename. Only our own reset may carry our queued launches forward.
                if (std::any_of(batch.begin(), batch.end(), [](const Edit &e) { return e.id.empty(); })) {
                    if (getentropy(&current.generation, sizeof(current.generation)) ||
                        !current.generation || current.generation == base) return Save::Failed;
                }
                apply(current, batch);
                published = std::move(current);
                return Save::Saved;
            }, [&](FILE *out) {
                if (fprintf(out, "/v1 %lu %lu %d\n", (unsigned long)published.revision,
                            (unsigned long)published.generation, int(published.enabled)) < 0) return false;
                for (const auto &id : published.ids) if (fprintf(out, "%s\n", id.c_str()) < 0) return false;
                return true;
            }, error, [&](const std::string &path, int) {
                return !cancelled && attached() && path == directory_ + "/launch-history.conf";
            });
            if (skipped) return sync || uncertain ? Save::PublishedUnsynced : Save::Saved;
            if (status == Save::Indeterminate) uncertain = true;
            return status;
        }
    };

    using Clock = std::chrono::steady_clock;
    std::shared_ptr<Job> job_ = std::make_shared<Job>();
    Edits pending_;
    State saved_;
    bool ready_{}, enabled_{};
    Clock::time_point check_{};
    pthread_t thread_{};
    bool running_{}, refresh_{}, finished_{};
    Clock::time_point next_{};
    int delay_{1};
    Save last_{Save::Saved};

    bool dirty() const { return !job_->batch.empty() || !pending_.empty() || job_->sync; }

    void retry(Save status) {
        next_ = Clock::now() + std::chrono::seconds(delay_);
        delay_ = std::min(16, delay_ * 2);
        notify(status);
    }

    void start() {
        if (running_ || finished_ || (!refresh_ && !dirty()) || Clock::now() < next_) return;
        // Keep the unacknowledged prefix intact, even across thread creation failures.
        if (job_->batch.empty()) {
            job_->base = saved_.generation;
            job_->batch.swap(pending_);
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
        enabled_ = ready_ && view.enabled;
        if (changed) changed(view.ids, ready_, enabled_, dirty(), status);
    }

public:
    const int fd{job_->fd};
    std::function<void(const List &, bool, bool, bool, Save)> changed;
    LaunchHistory() = default;
    LaunchHistory(const LaunchHistory &) = delete;
    LaunchHistory &operator=(const LaunchHistory &) = delete;
    ~LaunchHistory() { finish(); }
    void refresh() { refresh_ = true; start(); }
    bool enabled() const { return enabled_; }
    uint64_t generation() const { return saved_.generation; }
    void set_enabled(bool value) {
        if (!ready_ || value == enabled_) return;
        pending_.clear();
        pending_.push_back({{}, value ? Action::Enable : Action::Disable});
        notify(last_);
        start();
    }
    void edit(const std::string &id, bool remove) {
        if (!enabled_ || (!valid(id) && !(remove && id.empty()))) return;
        pending_.push_back({id, id.empty() ? Action::Clear : remove ? Action::Remove : Action::Launch});
        notify(last_);
        start();
    }
    void poll() {
        if (finished_) return;
        if (!running_) {
            if (Clock::now() >= check_) refresh_ = true;
            return start();
        }
        if (!job_->done) return;
        pthread_join(thread_, nullptr);
        eventfd_t count;
        if (fd >= 0) while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
        running_ = false;
        auto status = job_->result;
        if (status != Save::Saved && status != Save::PublishedUnsynced) {
            refresh_ = true;
            return retry(status);
        }
        auto preference = [](const Edit &e) { return e.action == Action::Enable || e.action == Action::Disable; };
        bool overridden = job_->stale && enabled_ != job_->published.enabled &&
                          (std::any_of(pending_.begin(), pending_.end(), preference) ||
                           std::any_of(job_->batch.begin(), job_->batch.end(), preference));
        if (job_->stale) pending_.clear();
        saved_ = std::move(job_->published);
        ready_ = true;
        check_ = Clock::now() + std::chrono::seconds(3);
        job_->batch.clear();
        job_->uncertain = false;
        job_->sync = status == Save::PublishedUnsynced;
        if (job_->sync && pending_.empty()) return retry(status);
        if (overridden) {
            refresh_ = true;
            return retry(Save::Conflict);
        }
        delay_ = 1;
        next_ = {};
        notify(status);
        start();
    }
    void finish() {
        if (finished_) return;
        changed = {};
        refresh_ = false;
        const auto deadline = Clock::now() + std::chrono::milliseconds(500);
        next_ = {}; // Give deferred changes one final chance without waiting for backoff.
        while ((running_ || dirty()) && Clock::now() < deadline) {
            poll();
            if (!running_) break;
            usleep(5000);
        }
        finished_ = true;
        if (running_) {
            job_->cancelled = true;
            pthread_detach(thread_);
        }
        if (dirty()) fprintf(stderr, "[szpontdesktop] Launch history at logout: %zu unconfirmed edits%s.\n",
                             job_->batch.size() + pending_.size(), job_->sync ? ", disk sync pending" : "");
    }
};

} // namespace SzpontDesktop
