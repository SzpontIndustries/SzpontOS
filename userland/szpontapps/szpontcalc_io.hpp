/* Ordered worksheet I/O for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_relocation.hpp"
#include "szpontcalc_versions.hpp"
#include "szpontcalc_text_transfer.hpp"
#include <deque>
#include <functional>
#include <pthread.h>
#include <sys/eventfd.h>

namespace CalcDocument {

template<class Sheet>
std::string save_document(Target &target, const Sheet &sheet, bool &published, LinkReview *links) {
    Versions archive;
    return save_sheet(target, sheet.serialize(), published, nullptr, links,
        [&](Target old, const file_version_t &next) {
            std::string bytes;
            auto error = read_sheet(old, bytes);
            if (!error.empty()) return error;
            Sheet verified;
            size_t corrected = 0;
            error = verified.parse(bytes, corrected);
            if (!error.empty()) return error;
            return archive.add(old, next, std::move(bytes));
        });
}

// Protect both the original inode and the active name, even if the file or
// its containing directory has since been replaced outside the calculator.
inline std::string check_export_target(const Target &dest, const Target &sheet) {
    if (auto home = std::getenv("HOME"); home && *home == '/') {
        file_version_t recovery{};
        auto path = std::string(home) + "/.szpontcalc-recovery";
        if (!szpont_lversion(path.c_str(), &recovery) && same(recovery, dest.parent))
            return "Choose a destination outside the recovery folder.";
    }
    if (sheet.path.empty()) return {};
    const auto leaf = [](const std::string &path) { return path.substr(path.rfind('/') + 1); };
    file_version_t parent{}, file{};
    bool active_name = leaf(dest.path) == leaf(sheet.path) &&
        (same(dest.parent, sheet.parent) ||
         (!szpont_lversion(folder(sheet.path).c_str(), &parent) && same(dest.parent, parent)));
    bool active_inode = dest.version && ((sheet.version && same(*dest.version, *sheet.version)) ||
        (!szpont_lversion(sheet.path.c_str(), &file) && same(*dest.version, file)));
    if (dest.path == sheet.path || active_name || active_inode)
        return "Choose a destination other than the current worksheet.";
    return {};
}

// Export never adopts the published version as a worksheet or draft binding.
inline std::string export_text(Target &dest, const Target &sheet, const std::vector<Record> &rows,
                               bool tsv, bool &published, TextEncoding encoding = TextEncoding::Utf8,
                               bool utf8_bom = false) {
    published = false;
    if (rows.empty()) return "Select calculations first.";
    if (auto error = check_export_target(dest, sheet); !error.empty()) return error;
    std::string bytes;
    auto error = encode_transfer(encode_text(rows, tsv), encoding, bytes, utf8_bom);
    if (!error.empty()) return error;
    if (bytes.size() > max_transfer_bytes) return "Export exceeds the import size limit.";
    error = save_sheet(dest, bytes, published);
    if (published && !error.empty()) error = confirm_sync(dest);
    return error;
}

enum class BindingResult { Stale, Failed, RetrySync, Ready };

inline BindingResult store_snapshot(Draft &draft, const Snapshot &next) {
    bool installed;
    if (draft.store(next, &installed)) return BindingResult::Ready;
    return installed ? BindingResult::RetrySync : BindingResult::Failed;
}

// A barrier on the ordered worker: older checkpoints have completed and UI
// edits are frozen until the new binding has been installed. A rename that
// succeeded before fsync failed already changed the leased draft on disk.
inline BindingResult commit_binding(Draft &draft, const Snapshot &next, const Target &approved) {
    if (!observe(approved.path).matches(approved)) return BindingResult::Stale;
    if (!next.needs_draft()) return draft.discard() ? BindingResult::Ready : BindingResult::Failed;
    return store_snapshot(draft, next);
}

inline BindingResult commit_import(Draft &draft, const Snapshot &next, const std::vector<Target> &sources) {
    for (const auto &source : sources)
        if (!current(source)) return BindingResult::Stale;
    return store_snapshot(draft, next);
}

// Called on the ordered worker. Resolve against the immutable plan so the
// user can revisit decisions without realigning or re-reading the file.
template<class Calculate>
bool render_merge(const Merge &plan, const std::vector<Decision> &decisions, Snapshot &out, Calculate calculate) {
    auto append = [&](const Expressions &rows) {
        for (const auto &expression : rows) {
            std::string result;
            if (!calculate(expression, result) || !out.append(expression, std::move(result))) return false;
        }
        return true;
    };
    for (const auto &part : plan) {
        auto index = part.conflict ? decision_index(decisions, part.identity) : decisions.size();
        if (part.conflict && index == decisions.size()) return false;
        char choice = part.conflict ? decisions[index].choice : 'L';
        if (choice != 'D' && !append(part.local)) return false;
        if (choice != 'L' && !append(part.disk)) return false;
    }
    size_t conflicts = 0;
    for (const auto &part : plan) if (part.conflict) {
        if (decision_index(decisions, part.identity) == decisions.size()) return false;
        ++conflicts;
    }
    return decisions.size() == conflicts;
}

// Only the worker touches the active lease. Completions run on the UI thread,
// outside the queue lock, and may enqueue another operation.
class Executor {
public:
    using Completion = std::function<void()>;
    using Work = std::function<Completion(Draft &)>;

    Executor() {
        if (fd_ >= 0 && pthread_create(&thread_, nullptr, [](void *arg) -> void * {
                static_cast<Executor *>(arg)->run();
                return nullptr;
            }, this)) {
            close(fd_);
            fd_ = -1;
        }
    }
    Executor(const Executor &) = delete;
    Executor &operator=(const Executor &) = delete;
    ~Executor() {
        if (fd_ >= 0) {
            pthread_mutex_lock(&mutex_);
            stopping_ = true;
            pthread_cond_signal(&ready_);
            pthread_mutex_unlock(&mutex_);
            pthread_join(thread_, nullptr);
            close(fd_);
        }
        pthread_cond_destroy(&ready_);
        pthread_mutex_destroy(&mutex_);
    }

    int fd() const { return fd_; }
    void submit(Work work) { enqueue({std::move(work), false}); }

    void checkpoint(uint64_t generation, Snapshot snapshot,
                    std::function<void(uint64_t, bool)> done) {
        enqueue({[generation, snapshot = std::move(snapshot), done = std::move(done)](Draft &draft) {
            bool ok = snapshot.needs_draft() ? draft.store(snapshot) : draft.discard();
            return [generation, ok, done] { done(generation, ok); };
        }, true});
    }

    void dispatch() {
        eventfd_t count;
        while (eventfd_read(fd_, &count) && errno == EINTR) {}
        std::deque<Completion> batch;
        pthread_mutex_lock(&mutex_);
        batch.swap(done_);
        pthread_mutex_unlock(&mutex_);
        for (auto &finish : batch) finish();
    }

private:
    struct Job { Work work; bool checkpoint; };
    void enqueue(Job job) {
        pthread_mutex_lock(&mutex_);
        // A save, switch or close is a barrier: never merge across it.
        if (job.checkpoint && !queue_.empty() && queue_.back().checkpoint)
            std::swap(queue_.back(), job);
        else queue_.push_back(std::move(job));
        pthread_cond_signal(&ready_);
        pthread_mutex_unlock(&mutex_);
    }

    void run() {
        Draft draft;
        for (;;) {
            pthread_mutex_lock(&mutex_);
            while (queue_.empty() && !stopping_) pthread_cond_wait(&ready_, &mutex_);
            if (queue_.empty()) {
                pthread_mutex_unlock(&mutex_);
                return;
            }
            auto job = std::move(queue_.front());
            queue_.pop_front();
            pthread_mutex_unlock(&mutex_);

            auto finish = job.work(draft);
            pthread_mutex_lock(&mutex_);
            done_.push_back(std::move(finish));
            pthread_mutex_unlock(&mutex_);
            while (eventfd_write(fd_, 1) && errno == EINTR) {}
        }
    }

    int fd_{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    pthread_t thread_{};
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t ready_ = PTHREAD_COND_INITIALIZER;
    bool stopping_{};
    std::deque<Job> queue_;
    std::deque<Completion> done_;
};
} // namespace CalcDocument
