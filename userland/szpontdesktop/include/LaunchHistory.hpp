#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <atomic>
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

    // Only the worker touches batch_, result_ and published_ until joined.
    Edits pending_, batch_;
    List saved_, published_;
    Save result_{};
    pthread_t thread_{};
    bool running_{};
    std::atomic<bool> done_{};

    Save process() {
        using namespace SzpontUI;
        for (int attempt = 0; attempt < 4 && attached(); ++attempt) {
            if (batch_.empty()) {
                ProfileRead state;
                published_ = ProfileIO::read_profile<List>(profile, {}, load, &state);
                if (state == ProfileRead::Conflict) continue;
                return state == ProfileRead::Unreadable ? Save::Failed : Save::Saved;
            }
            // Rebase operations, never a cached list, on the latest locked snapshot.
            std::string error;
            auto status = ProfileIO::update_profile(profile, published_, load, [&](List &current) {
                apply(current, batch_);
                published_ = std::move(current);
                return Save::Saved;
            }, [&](FILE *out) {
                for (const auto &id : published_) if (fprintf(out, "%s\n", id.c_str()) < 0) return false;
                return true;
            }, error, [&](const std::string &path, int) {
                return attached() && path == directory_ + "/launch-history.conf";
            });
            if (status != Save::Conflict) return status;
        }
        return Save::Failed;
    }

    void start() {
        if (running_) return;
        batch_.clear();
        batch_.swap(pending_);
        done_ = false;
        running_ = !pthread_create(&thread_, nullptr, [](void *arg) -> void * {
            auto &job = *static_cast<LaunchHistory *>(arg);
            try { job.result_ = job.process(); }
            catch (const std::bad_alloc &) { job.result_ = Save::Failed; }
            job.done_ = true;
            if (job.fd >= 0) while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
            return nullptr;
        }, this);
        if (!running_) { batch_.clear(); notify(Save::Failed); }
    }

    void notify(Save status) {
        if (!changed) return;
        auto ids = saved_;
        if (running_) apply(ids, batch_);
        apply(ids, pending_);
        changed(ids, status);
    }

public:
    const int fd{eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)};
    std::function<void(const List &, Save)> changed;
    ~LaunchHistory() { changed = {}; finish(); if (fd >= 0) close(fd); }
    void refresh() { start(); }
    void edit(const std::string &id, bool remove) {
        if (!valid(id) && !(remove && id.empty())) return;
        if (id.empty()) pending_.clear();
        pending_.push_back({id, remove});
        notify(Save::Saved);
        start();
    }
    void poll(bool wait = false) {
        if (!running_ || (!wait && !done_)) return;
        pthread_join(thread_, nullptr);
        eventfd_t count;
        if (fd >= 0) while (eventfd_read(fd, &count) < 0 && errno == EINTR) {}
        running_ = false;
        batch_.clear();
        if (result_ == Save::Saved || result_ == Save::PublishedUnsynced) saved_ = std::move(published_);
        notify(result_);
        if (!pending_.empty()) start();
    }
    void finish() { while (running_) poll(true); }
};

} // namespace SzpontDesktop
