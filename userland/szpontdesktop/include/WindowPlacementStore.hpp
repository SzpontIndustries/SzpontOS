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
    struct Record {
        std::string app;
        int slot;
        Placement placement;
        SzpontUI::Rect floating, area;
    };

    static bool valid_id(const std::string &id) {
        return !id.empty() && id.size() <= 255 &&
            std::none_of(id.begin(), id.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    WindowPlacementStore() {
        if (attached(*job_)) records_ = SzpontUI::ProfileIO::read_profile<List>(name, {}, load);
    }

    const Record *find(const std::string &app, int slot) const {
        for (const auto &row : records_) if (row.slot == slot && row.app == app) return &row;
        return nullptr;
    }

    void remember(const Record &row) {
        auto old = find(row.app, row.slot);
        if (old && old->floating == row.floating && old->area == row.area && old->placement == row.placement) return;
        put(records_, row);
        put(pending_, row);
    }

    // Called by the desktop timer. The worker owns only its frozen batch;
    // it never follows ClientWindow pointers or uses the display connection.
    bool flush(bool final = false) {
        const auto now = Clock::now();
        if (running_) {
            if (!job_->done) return false;
            running_ = false;
            if (job_->edits.empty() && !job_->receipt) {
                failures_ = 0;
            } else backoff(now, final);
        }
        if (pending_.empty() && job_->edits.empty() && !job_->receipt) return true;
        if (failures_ && now < retry_ && (!final || now < final_retry_)) return false;
        for (const auto &row : pending_) put(job_->edits, row);
        pending_.clear();
        job_->done = false;
        // A blocked profile lock must not keep the display or the store alive.
        auto *owner = new std::shared_ptr<Job>(job_);
        pthread_t thread;
        if (pthread_create(&thread, nullptr, [](void *arg) -> void * {
            std::unique_ptr<std::shared_ptr<Job>> owner(static_cast<std::shared_ptr<Job> *>(arg));
            auto &job = **owner;
            try { publish(job); } catch (const std::bad_alloc &) { /* retry the retained batch */ }
            job.done = true;
            return nullptr;
        }, owner)) {
            delete owner;
            backoff(now, final);
        } else {
            running_ = true;
            pthread_detach(thread);
        }
        return false;
    }

private:
    using List = std::vector<Record>;
    static constexpr size_t limit = 128;
    static constexpr const char *name = "window-placement";
    struct Receipt {
        file_version_t parent{}, staged{};
        std::string temp;
        List uncertain;
    };
    struct Job {
        const std::string home = getenv("HOME") ? getenv("HOME") : "";
        const std::string directory = SzpontUI::ProfileIO::profile_directory();
        List edits;
        std::optional<Receipt> receipt;
        std::atomic<bool> done{};
    };
    std::shared_ptr<Job> job_ = std::make_shared<Job>();
    List records_, pending_;
    using Clock = std::chrono::steady_clock;
    Clock::time_point retry_{}, final_retry_{};
    bool running_{};
    unsigned failures_{};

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
        else if (list.size() == limit) list.erase(list.begin());
        list.push_back(row);
    }

    static bool load(int fd, List &rows) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 ||
            (st.st_mode & 0077) || st.st_size < 0 || st.st_size > off_t(320 * limit)) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        // Versioned rows: fixed numeric prefix, then the literal WM_CLASS
        // (including spaces). Ignore damaged rows without losing other apps.
        for (size_t pos = 0; pos < data.size();) {
            const auto end = data.find('\n', pos);
            if (end == std::string::npos) break;
            auto start = pos;
            pos = end + 1;
            if (end - start > 319 || data.compare(start, 3, "v1 ")) continue;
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
        return true;
    }

    static bool same_object(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    static bool same_version(const file_version_t &a, const file_version_t &b) {
        return same_object(a, b) && a.changes == b.changes;
    }

    // The profile lock spans reconciliation and the next read/modify/write.
    // Only a still-present staging file proves an ambiguous rename did not run.
    static bool reconcile(Job &job, const std::string &path, const file_version_t &current) {
        auto &receipt = *job.receipt;
        file_version_t parent{}, named{};
        if (szpont_lversion(job.directory.c_str(), &parent)) return false;
        if (!same_object(parent, receipt.parent)) {
            if (job.edits.empty()) return false;
            fputs("[szpontdesktop] Profile directory changed before window placement was confirmed.\n", stderr);
            job.receipt.reset();
            return true;
        }
        if (same_version(current, receipt.staged)) {
            receipt.uncertain.clear();
            // A fresh publication includes the installed rows and supplies
            // its own barrier. Keep the old receipt if staging fails.
            if (!job.edits.empty()) return true;
            int fd = open(job.directory.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
            if (fd < 0) return false;
            bool synced = !fversion(fd, &parent) && same_object(parent, receipt.parent) &&
                !szpont_lversion(path.c_str(), &named) && same_version(named, current) && !fsync(fd);
            if (close(fd) || !synced || szpont_lversion(job.directory.c_str(), &parent) ||
                !same_object(parent, receipt.parent) || szpont_lversion(path.c_str(), &named) ||
                !same_version(named, current)) return false;
        } else {
            bool superseded = true;
            if (!receipt.uncertain.empty()) {
                auto epoch = szpont_tree_epoch();
                if (!szpont_lversion(receipt.temp.c_str(), &named)) {
                    if (!same_version(named, receipt.staged)) return false;
                    List retry = receipt.uncertain;
                    for (const auto &row : job.edits) put(retry, row);
                    if (szpont_publish_sibling(receipt.temp.c_str(), nullptr, &named, nullptr, &parent, epoch))
                        return false;
                    job.edits.swap(retry);
                    superseded = false;
                } else if (errno != ENOENT) return false;
            }
            if (superseded) fputs("[szpontdesktop] Unconfirmed window placement profile was replaced.\n", stderr);
        }
        job.receipt.reset();
        return true;
    }

    static void publish(Job &job) {
        using namespace SzpontUI;
        if (!attached(job)) return;
        ProfileIO::ProfileFile file(name);
        if (file.open_locked(true) != ProfileRead::Loaded || !attached(job)) return;
        const auto path = job.directory + "/window-placement.conf";
        List merged;
        file_version_t current{};
        auto state = file.snapshot([&](int fd, const std::string &target) {
            return target == path && !fversion(fd, &current) && load(fd, merged);
        });
        if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return;
        if (job.receipt && !reconcile(job, path, current)) return;
        if (job.edits.empty()) return;
        for (const auto &row : job.edits) put(merged, row);
        Receipt next;
        std::string error;
        auto result = file.publish([&](FILE *out) {
            for (const auto &row : merged) {
                const auto &r = row.floating, &a = row.area;
                if (fprintf(out, "v1 %d %d %d %d %d %d %d %d %d %d %s\n", row.slot, int(row.placement),
                            r.x, r.y, r.width, r.height, a.x, a.y, a.width, a.height, row.app.c_str()) < 0)
                    return false;
            }
            return true;
        }, [&](const std::string &target, int fd) {
            return target == path && attached(job) && !fversion(fd, &next.staged) &&
                !szpont_lversion(job.directory.c_str(), &next.parent);
        }, error, [&](int fd, const std::string &temp) {
            next.temp = temp;
            List decoded;
            return load(fd, decoded) && decoded.size() == merged.size();
        });
        if (result == ProfileSave::Failed) return;
        if (result == ProfileSave::Conflict || result == ProfileSave::Indeterminate)
            next.uncertain.swap(job.edits);
        else job.edits.clear();
        if (result == ProfileSave::Saved) job.receipt.reset();
        else job.receipt = std::move(next);
    }
};

} // namespace SzpontDesktop
