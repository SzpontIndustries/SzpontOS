#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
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
    struct Edit { std::string id; bool remove; };
    using Edits = std::vector<Edit>;

    static bool valid(const std::string &id) {
        return !id.empty() && id.size() <= 1024 && id.find('/') == std::string::npos &&
               std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    static void apply(List &ids, const Edits &edits) {
        for (const auto &edit : edits) {
            if (edit.id.empty()) { ids.clear(); continue; }
            ids.erase(std::remove(ids.begin(), ids.end(), edit.id), ids.end());
            if (!edit.remove) ids.insert(ids.begin(), edit.id);
            if (ids.size() > limit) ids.pop_back();
        }
    }

    static bool load(int fd, List &ids) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
            st.st_size < 0 || st.st_size > off_t(1025 * limit)) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        for (size_t pos = 0; pos < data.size();) {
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
        List published;
        Save result{};
        bool sync{}, uncertain{};
        std::atomic<bool> done{false}, cancelled{false};

        Save process() {
            using namespace SzpontUI;
            if (cancelled || !attached()) return Save::Failed;
            if (batch.empty()) {
                ProfileRead state;
                published = ProfileIO::read_profile<List>(profile, {}, load, &state);
                if (state == ProfileRead::Conflict) return Save::Conflict;
                if (state == ProfileRead::Unreadable) return Save::Failed;
                if (sync && (!attached() || !sync_parent_directory(directory_ + "/launch-history.conf")))
                    return Save::PublishedUnsynced;
                return Save::Saved;
            }
            // Rebase operations, never a cached list, on the latest locked snapshot.
            std::string error;
            auto status = ProfileIO::update_profile(profile, published, load, [&](List &current) {
                if (cancelled || !attached()) return Save::Failed;
                // A late publication error may already have installed this batch.
                // Confirm the snapshot and retry only the directory barrier.
                if (uncertain && current == published) return Save::PublishedUnsynced;
                uncertain = false;
                apply(current, batch);
                published = std::move(current);
                return Save::Saved;
            }, [&](FILE *out) {
                for (const auto &id : published) if (fprintf(out, "%s\n", id.c_str()) < 0) return false;
                return true;
            }, error, [&](const std::string &path, int) {
                return !cancelled && attached() && path == directory_ + "/launch-history.conf";
            });
            if (status == Save::Indeterminate) uncertain = true;
            return status;
        }
    };

    using Clock = std::chrono::steady_clock;
    std::shared_ptr<Job> job_ = std::make_shared<Job>();
    Edits pending_;
    List saved_;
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
        if (job_->batch.empty()) job_->batch.swap(pending_);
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
        if (!changed) return;
        auto ids = saved_;
        apply(ids, job_->batch);
        apply(ids, pending_);
        changed(ids, status);
    }

public:
    const int fd{job_->fd};
    std::function<void(const List &, Save)> changed;
    LaunchHistory() = default;
    LaunchHistory(const LaunchHistory &) = delete;
    LaunchHistory &operator=(const LaunchHistory &) = delete;
    ~LaunchHistory() { finish(); }
    void refresh() { refresh_ = true; start(); }
    void edit(const std::string &id, bool remove) {
        if (!valid(id) && !(remove && id.empty())) return;
        pending_.push_back({id, remove});
        notify(last_);
        start();
    }
    void poll() {
        if (finished_) return;
        if (!running_) return start();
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
        saved_ = std::move(job_->published);
        job_->batch.clear();
        job_->uncertain = false;
        job_->sync = status == Save::PublishedUnsynced;
        if (job_->sync && pending_.empty()) return retry(status);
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
