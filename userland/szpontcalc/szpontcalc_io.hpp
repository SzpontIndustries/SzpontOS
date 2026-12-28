/* Ordered worksheet I/O for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_relocation.hpp"
#include "szpontcalc_versions.hpp"
#include "szpontcalc_recent.hpp"
#include "szpontcalc_text_transfer.hpp"
#include <deque>
#include <functional>
#include <cstdlib>
#include <limits.h>
#include <pthread.h>
#include <sys/eventfd.h>

namespace CalcDocument {

// A picker approval is short-lived. An open worksheet binding, in contrast,
// may outlive unrelated changes to siblings and only pins the folder identity.
inline std::string check_picked_target(const Target &target) {
    file_version_t parent{};
    if (szpont_lversion(folder(target.path).c_str(), &parent) || !same(parent, target.parent) ||
        parent.changes != target.parent.changes) return failure(EAGAIN);
    return {};
}

inline std::string plan_account(SavePlan &plan, Draft &draft, Snapshot &next, const Target &target,
                                const Target &from, bool recreating = false) {
    Recent recent;
    auto error = recent.update(Recent::Change::Remember, target, from, {}, &plan);
    if (!error.empty()) return error;
    next.target = target;
    next.base = next.expressions();
    next.pending_sync = false;
    next.conflict = BindingConflict::None;
    next.history.published(next.history.position(), true);
    if (recreating) next.review.reset();
    else {
        if (next.edited) next.input.clear();
        next.edited = false;
        next.row_input.reset();
    }
    return draft.plan_store(plan, next);
}

template<class Sheet>
std::string save_document(Target &target, const std::string &image, bool &published, LinkReview *links,
                          Draft &draft, Snapshot next, const Target &from) {
    Versions archive;
    return save_sheet(target, image, published, nullptr, links,
        [&](Target, const file_version_t &id) { return archive.store(id); },
        [&](SavePlan &plan) {
            auto old = target;
            auto error = plan_account(plan, draft, next, target, from);
            if (!error.empty() || !old.version) return error;
            std::string bytes;
            error = read_sheet(old, bytes);
            if (!error.empty()) return error;
            Sheet verified;
            size_t corrected = 0;
            error = verified.parse(bytes, corrected);
            if (!error.empty()) return error;
            error = archive.plan_add(plan, old, std::move(bytes));
            return error.empty() ? error : Msg::version_history() + error;
        });
}

inline std::string recreate_document(Target &target, const std::string &image, bool &published,
                                     Draft &draft, Snapshot next) {
    auto state = observe(target.path);
    if (state.conflict(target) != BindingConflict::Missing) return failure(EAGAIN);
    const auto original = *target.version;
    // Keep the archive lease through the atomic publish-if-absent. No retry
    // may promote a newly arrived file to an approved replacement target.
    Versions archive;
    Target vacant{target.path, state.parent, std::nullopt};
    auto error = save_sheet(vacant, image, published, nullptr, nullptr,
        [&](const Target &, const file_version_t &id) { return archive.store(id); },
        [&](SavePlan &plan) {
            auto issue = plan_account(plan, draft, next, vacant, target, true);
            return issue.empty() ? archive.plan_inherit(plan, original) : issue;
        });
    if (published) target = std::move(vacant);
    return error;
}

// Protect both the original inode and the active name, even if the file or
// its containing directory has since been replaced outside the calculator.
inline std::string check_export_target(const Target &dest, const Target &sheet) {
    if (auto home = std::getenv("HOME"); home && *home == '/') {
        file_version_t recovery{};
        auto path = std::string(home) + "/.szpontcalc-recovery";
        if (!szpont_lversion(path.c_str(), &recovery) && same(recovery, dest.parent))
            return Msg::choose_a_destination_outside_the();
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
        return Msg::choose_a_destination_other_than();
    return {};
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

constexpr size_t max_import_files = 256;

template<size_t N>
inline bool import_suffix(const std::string &path, const char (&suffix)[N]) {
    return path.size() >= N - 1 && !strcasecmp(path.c_str() + path.size() - (N - 1), suffix);
}

inline bool local_import_path(const std::string &path) {
    char resolved[PATH_MAX];
    return !path.empty() && path.front() == '/' && path.size() < sizeof(resolved) &&
           path.find('\0') == path.npos &&
           realpath(path.c_str(), resolved) && path == resolved;
}

inline bool worksheet_name(const std::string &name) {
    return import_suffix(name, ".txt") || import_suffix(name, ".csv") || import_suffix(name, ".tsv") ||
           import_suffix(name, ".calc") || import_suffix(name, ".szcalc");
}

// Resolve lexically before touching any manifest-supplied path. Never let
// realpath turn a traversal or a symlink into an approved spelling.
inline std::string project_path(const std::string &root, const std::string &name, std::string &out) {
    if (name.empty() || name.find("://") != name.npos) return Msg::expected_a_local_filename();
    std::string path = name.front() == '/' ? "" : root;
    for (size_t start = 0; start < name.size();) {
        auto end = name.find('/', start);
        auto part = name.substr(start, end - start);
        if (part == "..") return Msg::outside_base();
        if (!part.empty() && part != ".") {
            if (path != "/") path += '/';
            path += part;
        }
        if (end == name.npos) break;
        start = end + 1;
    }
    if (path.empty()) path = "/";
    if (root != "/" && path != root && path.compare(0, root.size() + 1, root + "/")) return Msg::outside_base();
    if (path.size() >= PATH_MAX) return Msg::empty_or_oversized_path();
    // Check each intermediate component before looking up its children.
    // The root itself is pinned by the picker or the manifest's parent.
    size_t start = root == "/" ? 1 : root.size() + 1;
    for (auto slash = path.find('/', start); slash != path.npos; slash = path.find('/', slash + 1)) {
        struct stat st{};
        if (lstat(path.substr(0, slash).c_str(), &st)) return failure(errno);
        if (S_ISLNK(st.st_mode)) return Msg::import_link();
        if (!S_ISDIR(st.st_mode)) return Msg::expected_a_local_filename();
    }
    out = std::move(path);
    return {};
}

inline BindingResult commit_import(Draft &draft, const Snapshot &next, const std::vector<Target> &sources) {
    for (const auto &source : sources)
        if (!observe(source.path).matches(source)) return BindingResult::Stale;
    return store_snapshot(draft, next);
}

// Parse only the native rows into a fresh snapshot. The picker approval is
// kept outside the snapshot until the user explicitly chooses Edit.
template<class Sheet>
std::string parse_template(const std::string &bytes, Sheet &next) {
    if (bytes.size() > max_bytes) return Msg::template_exceeds_the_worksheet_limit();
    size_t changed = 0;
    auto error = next.parse(bytes, changed);
    if (!error.empty()) return error;
    if (changed) return Msg::saved_result_differs_on_line() + std::to_string(changed) + Msg::use_open_to_review_it();
    next.base.reset();
    next.history.reset(true);
    return {};
}

inline bool current_template(const Target &target) {
    TemplateFolder location;
    return location.resolve() && location.contains(target) && current(target);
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
                    std::function<void(uint64_t, bool, const std::string &)> done) {
        enqueue({[generation, snapshot = std::move(snapshot), done = std::move(done)](Draft &draft) {
            std::string detail;
            bool ok = snapshot.needs_draft() ? draft.store(snapshot, nullptr, &detail) : draft.discard();
            return [generation, ok, done, detail] { done(generation, ok, detail); };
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
