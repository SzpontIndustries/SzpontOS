/* Ordered worksheet I/O for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_relocation.hpp"
#include "szpontcalc_versions.hpp"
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

template<class Sheet>
std::string save_document(Target &target, const std::string &image, bool &published, LinkReview *links) {
    Versions archive;
    return save_sheet(target, image, published, nullptr, links,
        [&](Target old, const file_version_t &next) {
            if (!old.version) return std::string{};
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

inline std::string recreate_document(Target &target, const std::string &image, bool &published) {
    auto state = observe(target.path);
    if (state.conflict(target) != BindingConflict::Missing) return failure(EAGAIN);
    const auto original = *target.version;
    // Keep the archive lease through the atomic publish-if-absent. No retry
    // may promote a newly arrived file to an approved replacement target.
    Versions archive;
    Target vacant{target.path, state.parent, std::nullopt};
    auto error = save_sheet(vacant, image, published, nullptr, nullptr,
        [&](const Target &, const file_version_t &next) { return archive.inherit(original, next); });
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

// Pin the complete list before parsing rows. A manifest is an input too:
// replacing it after review must invalidate the selection it supplied.
inline std::string expand_import(const std::vector<Target> &inputs, std::vector<Target> &files,
                                 std::vector<Target> &manifests) {
    constexpr size_t manifest_limit = 256 * 1024;
    size_t remaining = manifest_limit;
    if (inputs.empty() || inputs.size() > max_import_files) return Msg::choose_1_to_256_files();
    auto pin = [](Target &target) -> std::string {
        if (!SzpontUI::Utf8::valid(target.path)) return Msg::invalid_utf_8_in_file();
        if (!local_import_path(target.path)) return Msg::choose_an_accessible_local_path() + target.path;
        auto disk = observe(target.path);
        if (disk.error || (target.version && !disk.matches(target)))
            return Msg::file_unavailable_or_changed_select() + target.path;
        target.parent = disk.parent;
        target.version = disk.file;
        return {};
    };
    for (auto input : inputs) {
        if (auto error = pin(input); !error.empty()) return error;
        if (!import_suffix(input.path, ".files0")) {
            if (files.size() >= max_import_files) return Msg::select_at_most_256_sources();
            files.push_back(std::move(input));
            continue;
        }
        std::string bytes;
        if (auto error = read_sheet(input, bytes, remaining); !error.empty()) return error + "\n" + input.path;
        remaining -= bytes.size();
        size_t record = 1;
        auto problem = [&](const std::string &reason) {
            return Msg::record() + std::to_string(record) + ": " + reason + input.path;
        };
        if (bytes.empty()) return problem(Msg::expected_nul_terminated_paths());
        auto base = folder(input.path);
        if (base != "/") base += '/';
        for (size_t pos = 0; pos < bytes.size(); ++record) {
            if (files.size() >= max_import_files) return problem(std::string(Msg::select_at_most_256_sources()) + "\n");
            auto end = bytes.find('\0', pos);
            if (end == bytes.npos) return problem(Msg::expected_nul_terminated_paths());
            if (end == pos || end - pos >= PATH_MAX) return problem(Msg::empty_or_oversized_path());
            auto name = bytes.substr(pos, end - pos);
            pos = end + 1;
            if (name.front() != '/') {
                size_t start = 0;
                while (!name.compare(start, 2, "./")) start += 2;
                if (start == name.size() || name[start] == '/' || name.find("://") != name.npos)
                    return problem(Msg::expected_a_local_filename());
                name = base + name.substr(start);
            }
            if (import_suffix(name, ".files0")) return problem(Msg::nested_collections_are_not_supported());
            Target file{std::move(name), {}, std::nullopt};
            if (auto error = pin(file); !error.empty()) return problem(error + "\n");
            files.push_back(std::move(file));
        }
        manifests.push_back(std::move(input));
    }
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
