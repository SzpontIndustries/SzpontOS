#include <SzpontUI/SzpontUI.hpp>
#include "DocumentLaunch.hpp"
#include "DocumentManifest.hpp"
#include "RevealSelection.hpp"
#include "SzponterWindow.hpp"
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

using namespace SzpontUI;
using namespace Szponter;

namespace {
namespace Launch = SzpontDesktop::DocumentLaunch;

bool current(const Launch::DirectoryRequest &request) {
    const auto &hit = request.hit;
    char resolved[PATH_MAX];
    struct stat st{};
    file_version_t child{}, parent{};
    return realpath(hit.path.c_str(), resolved) && hit.path == resolved &&
           !lstat(hit.path.c_str(), &st) && S_ISDIR(st.st_mode) &&
           !access(hit.path.c_str(), R_OK | X_OK) &&
           (!request.open_parent || !access(request.parent_path.c_str(), R_OK | X_OK)) &&
           !szpont_lversion(hit.path.c_str(), &child) && Launch::same_object(child, hit.version) &&
           !szpont_lversion(request.parent_path.c_str(), &parent) && Launch::same_object(parent, hit.parent);
}

class WindowController {
public:
    WindowController(Application &app, RevealSelection::Selection selection)
        : app_(app), initial_selection_(std::move(selection)) {}

    int run(int argc, char **argv, const Launch::DirectoryRequest *request,
            const std::vector<DocumentManifest::File> &approved) {
        // A registered, unmapped window keeps the UI loop alive during profile I/O.
        first_ = std::make_shared<SzponterWindow>(profile_);
        job_ = std::make_unique<Session::Job>();
        job_->reading = true;
        job_->restoring = argc < 2 && !request;
        job_->start();
        timer_ = app_.set_interval(20, [this, argc, argv, request, &approved] {
            if (!job_->done) return;
            app_.cancel_timer(timer_);
            job_->join();
            publication_ = std::move(job_->publication);
            last_ = job_->result;
            bool readable = last_ == ProfileSave::Saved || last_ == ProfileSave::PublishedUnsynced;
            if (last_ == ProfileSave::Conflict) report_conflict();
            else if (!readable) fprintf(stderr, tr("szponter: could not recover session; preserving saved workspace\n", "szponter: nie odzyskano sesji; zachowano zapisany obszar roboczy\n").text().c_str());
            base_ = std::move(job_->original);
            profile_ = std::move(job_->loaded);
            job_.reset();
            auto &space = profile_.workspace;
            // Explicit launches start with an empty widget ancestor. Their new
            // IDs append to the profile without claiming its unopened windows.
            owns_session_ = readable;
            if (request) {
                const auto &hit = request->hit;
                const auto &path = request->open_parent ? request->parent_path : hit.path;
                const auto &expected = request->open_parent ? hit.parent : hit.version;
                if (int error = open(path, &expected, request)) {
                    fprintf(stderr, tr("szponter: cannot open approved directory '%s': %s\n", "szponter: nie można otworzyć zatwierdzonego katalogu '%s': %s\n").text().c_str(), path.c_str(), error_text(error).text().c_str());
                    return app_.quit(Launch::stale_result);
                }
            } else if (argc > 1) {
                for (int i = approved.empty() ? 1 : 2; i < argc; ++i) {
                    if (int error = open_operand(argv[i], approved.empty() ? nullptr : &approved[i - 2]))
                        fprintf(stderr, tr("szponter: cannot open '%s': %s\n", "szponter: nie można otworzyć '%s': %s\n").text().c_str(), argv[i], error_text(error).text().c_str());
                }
                if (windows_.empty()) return app_.quit(approved.empty() ? 1 : Launch::stale_result);
            } else if (profile_.restore && !space.windows.empty()) {
                previous_ = base_.workspace;
                for (auto &window : space.windows) order_.push_back(window.id);
                // The last mapped window receives focus from the window manager.
                for (size_t i = 0; i < space.windows.size(); ++i)
                    if (i != space.active) show({}, nullptr, &space.windows[i]);
                show({}, nullptr, &space.windows[space.active]);
            } else show();
            timer_ = app_.set_interval(300, [this] {
                if (closing_.empty()) flush(false);
            });
        });
        auto &regions = ThemeManager::instance().region_changed;
        bool pl = polish();
        auto connection = regions.connect([this, &pl](const auto &region) {
            bool next = region->messages == "pl_PL.UTF-8";
            if (pl == next) return;
            pl = next;
            if (first_) first_->refresh_language();
            for (auto &[id, window] : windows_) window->refresh_language();
        });
        int result = app_.exec();
        regions.disconnect(connection);
        app_.cancel_timer(timer_);
        if (close_timer_) app_.cancel_timer(close_timer_);
        if (grace_) app_.cancel_timer(grace_);
        return result;
    }

    int open_operand(const std::string &path, const DocumentManifest::File *approved) {
        namespace M = DocumentManifest;
        char resolved[PATH_MAX];
        if (!realpath(path.c_str(), resolved)) return errno;
        if (approved && path != resolved) return EAGAIN;
        struct stat st{};
        if (lstat(resolved, &st)) return errno;
        if (S_ISDIR(st.st_mode)) {
            if (!approved) return open(resolved);
            Launch::DirectoryRequest directory;
            directory.hit = {path, approved->version, approved->parent};
            directory.parent_path = M::folder(path);
            return open(path, &approved->version, &directory);
        }
        auto kind = Launch::manifest(path);
        if (!S_ISREG(st.st_mode) || kind == Launch::Manifest::Unknown || kind != Launch::manifest(resolved)) return EINVAL;
        M::File source{resolved, {}, {}};
        auto parent = M::folder(source.path);
        if (approved) source = *approved;
        else if (szpont_lversion(parent.c_str(), &source.parent) || szpont_lversion(path.c_str(), &source.version))
            return errno;
        if (!M::current(source)) return EAGAIN;
        if (access(resolved, R_OK) || access(parent.c_str(), R_OK | X_OK)) return errno;
        show(parent, &source.parent, nullptr, &source);
        return 0;
    }

    int open(const std::string &path, const file_version_t *expected = nullptr,
             const Launch::DirectoryRequest *request = nullptr) {
        // Resolve relative arguments against the invoking process's cwd.
        char *resolved = realpath(path.c_str(), nullptr);
        if (!resolved) return errno;
        std::string target(resolved);
        free(resolved);
        if (request && target != path) return EAGAIN;
        struct stat st{};
        if (stat(target.c_str(), &st)) return errno;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        int fd = ::open(target.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0) return errno;
        file_version_t identity{};
        int error = Session::identify(fd, identity);
        if (close(fd) && !error) error = errno;
        if (error) return error;
        if (expected && expected->filesystem && !Launch::same_object(identity, *expected)) return EAGAIN;
        if (request && !current(*request)) return EAGAIN;
        // Pin the validated directory through the first asynchronous scan.
        show(target, expected ? expected : &identity);
        return 0;
    }

    void show(const std::string &path = {}, const file_version_t *expected = nullptr,
              const Session::Location *saved = nullptr, const DocumentManifest::File *manifest = nullptr) {
        auto window = first_ ? std::move(first_) : std::make_shared<SzponterWindow>(profile_);
        auto id = saved ? saved->id : Session::new_id();
        while (!saved && (locations_.count(id) || Session::find_window(base_.workspace, id)))
            id = Session::new_id();
        active_ = id;
        if (!saved) order_.push_back(id);
        windows_.emplace(id, window);
        locations_[id].id = id;
        if (saved) locations_[id] = *saved;
        else if (expected && Session::valid(path) && Session::usable(*expected))
            locations_[id].history.push_back({path, *expected});
        window->activated = [this, id] {
            if (active_ == id) return;
            active_ = id;
            changed_ = true;
        };
        window->navigated = [this, id] {
            locations_[id] = windows_.at(id)->location();
            locations_[id].id = id;
            changed_ = true;
        };
        window->selection_changed = [this] { changed_ = true; };
        window->view_changed = [this](const Session::Directory &key, Session::View view) {
            Session::remember(profile_.views, key, view);
            Session::remember(pending_.views, key, view);
            changed_ = true;
        };
        window->toggle_restore = [this] {
            retry_ = 0;
            pending_.toggle = true;
            pending_.restore = profile_.restore = !profile_.restore;
            if (!pending_.restore) pending_.workspace = {};
            changed_ = owns_session_ = true;
        };
        window->open_window = [this](const std::string &target, const file_version_t *identity) {
            return open(target, identity);
        };
        window->session_close = [this, id](auto action) { handle_close(id, action); };
        window->resolve_session = [this, id](Session::Choice choice) { resolve(id, choice); };
        window->cancel_review = [this, id] { cancel_review(id); };
        window->review_paused = [this] { return paused_; };
        window->retry_review = [this] {
            paused_ = false;
            retry_ = 0;
            if (closing_.empty()) flush(false);
        };
        window->retry_publication = [this] {
            if (job_ || repairing_ || reviewing_ || paused_ || !closing_.empty()) return;
            // An unreadable startup intent may have no in-memory edits yet.
            // Reopen it under the profile lock even for an empty batch.
            retry_ = 0;
            start_save();
        };
        window->reserve_repair = [this](const Session::Publication &base) {
            if (repairing_ || job_ || held_ || !closing_.empty() || !pending_.empty() ||
                last_ != ProfileSave::Saved || publication_.active() ||
                !Session::same(publication_.parent, base.parent) || !Session::same(publication_.seen, base.seen))
                return false;
            for (auto &[key, live] : windows_) if (!live->repair_ready()) return false;
            return repairing_ = true;
        };
        window->finish_repair = [this](const Session::Publication *revision, const Session::Workspace *space) {
            repairing_ = false;
            if (revision && space) {
                publication_ = *revision;
                for (size_t i = 0; i < space->windows.size(); ++i) {
                    auto key = space->windows[i].id;
                    auto live = windows_.find(key);
                    if (live != windows_.end())
                        live->second->apply_repair(profile_.workspace.windows[i], space->windows[i]);
                    else if (locations_.count(key)) locations_[key] = space->windows[i];
                }
                base_.workspace = profile_.workspace = *space;
                changed_ = true;
                if (!closing_.empty() && closing_.size() == windows_.size()) capture(true);
            }
            for (auto &[key, live] : windows_) live->reload_places();
        };
        window->start(path, expected, saved, std::move(initial_selection_), manifest, windows_.size() == 1);
        window->show();
        window->focus_files();
    }

private:
    using CloseAction = SzponterWindow::CloseAction;

    void handle_close(unsigned long id, CloseAction action) {
        if (reviewing_ && action != CloseAction::Request) return;
        if (action == CloseAction::Request) {
            if (closing_.empty()) {
                before_close_ = active_;
                close_timer_ = app_.set_interval(40, [this] { advance_close(); });
            }
            closing_.push_back(id);
            if (grace_) app_.cancel_timer(grace_);
            grace_ = 0;
            if (closing_.size() == windows_.size()) {
                // Freeze at request time, before slow cancellation or focus
                // transfers can change the layout selected for logout.
                changed_ = true;
                capture(true);
                retry_ = 0;
            } else {
                grace_ = app_.set_timeout(500, [this] { grace_ = 0; });
            }
            return;
        }
        if (closing_.empty()) return;
        if (action == CloseAction::Resume) {
            if (grace_) app_.cancel_timer(grace_);
            grace_ = 0;
            app_.cancel_timer(close_timer_);
            close_timer_ = 0;
            for (auto key : closing_) windows_.at(key)->resume_work();
            closing_.clear();
            deciding_ = false;
            changed_ = true;
            return;
        }
        if (!deciding_) return;
        deciding_ = false;
        retry_ = 0;
        for (auto key : closing_) windows_.at(key)->show_close_state();
        start_save();
    }

    void advance_close() {
        if (grace_ || deciding_ || repairing_ || reviewing_) return;
        for (auto id : closing_) if (!windows_.at(id)->drained()) return;
        if (closing_.size() == windows_.size()) {
            paused_ = false;
            flush(true);
            if (job_ || reviewing_) return;
            if (last_ != ProfileSave::Saved) {
                deciding_ = true;
                for (auto id : closing_)
                    windows_.at(id)->show_close_state(last_);
                return;
            }
        }
        app_.cancel_timer(close_timer_);
        close_timer_ = 0;
        for (auto id : closing_) {
            auto location = windows_.at(id)->location();
            if (location.pending()) locations_[id] = std::move(location);
            else {
                locations_.erase(id);
                order_.erase(std::remove(order_.begin(), order_.end(), id), order_.end());
            }
            windows_.at(id)->finish_close();
            windows_.erase(id);
        }
        closing_.clear();
        if (!windows_.empty()) {
            if (!windows_.count(active_))
                for (auto key : order_) if (windows_.count(key)) { active_ = key; break; }
            changed_ = true;
        }
    }

    void report_conflict() {
        fprintf(stderr, tr("szponter: session recovery conflict: invalid journal, changed profile or replaced directory; will retry\n", "szponter: konflikt odzyskiwania sesji: błędny dziennik, zmieniony profil lub podmieniony katalog; próba zostanie ponowiona\n").text().c_str());
    }

    void committed(Session::Job &job) {
        if (!job.changes.workspace.windows.empty()) previous_ = std::move(job.changes.workspace);
        base_ = std::move(job.loaded);
        if (!base_.restore) previous_ = {};
        profile_ = base_;
        for (auto &[key, view] : pending_.views) Session::remember(profile_.views, key, view);
        if (pending_.toggle) profile_.restore = pending_.restore;
        if (!profile_.restore) pending_.workspace = {};
    }

    void resolve(unsigned long id, Session::Choice choice) {
        if (!reviewing_ || !held_) return;
        auto &review = held_->changes.review;
        if (!review.question || (choice == Session::Choice::Both && !review.question->both)) return;
        reviewing_ = false;
        review.answers.push_back(choice);
        review.question.reset();
        windows_.at(id)->hide_session_review();
        start_save(); // Re-read under the profile lock before using any answer.
    }

    void cancel_review(unsigned long id) {
        if (!reviewing_ || !held_) return;
        // No intent has been prepared for this question. Return dirty fields
        // to the live batch, applying events received during review last.
        auto &batch = held_->changes;
        for (auto &[key, view] : pending_.views) Session::remember(batch.views, key, view);
        pending_.views = std::move(batch.views);
        if (!pending_.toggle && batch.toggle) {
            pending_.toggle = true;
            pending_.restore = batch.restore;
        }
        if (pending_.workspace.windows.empty() && profile_.restore)
            pending_.workspace = std::move(batch.workspace);
        held_.reset();
        reviewing_ = false;
        paused_ = changed_ = true;
        windows_.at(id)->hide_session_review();
        if (!closing_.empty()) handle_close(id, CloseAction::Resume);
    }

    void capture(bool exiting) {
        if (!changed_) return;
        changed_ = false;
        if (!owns_session_ || !profile_.restore) return;
        Session::Workspace space;
        auto active = exiting ? before_close_ : active_;
        // Closed windows with unresolved history remain recoverable. Reserve
        // their slots before applying the ordinary active-window preference.
        for (auto &[id, window] : windows_) {
            auto live = window->location();
            if (!live.history.empty()) locations_[id] = std::move(live);
        }
        size_t reserved = 0;
        for (auto &[id, location] : locations_)
            if (location.pending() || (id == active && !location.history.empty())) ++reserved;
        for (auto id : order_) {
            auto &location = locations_.at(id);
            if (location.history.empty()) continue;
            if (location.pending() || id == active) --reserved;
            else if (space.windows.size() + reserved >= Session::max_windows) continue;
            if (space.windows.size() == Session::max_windows) break;
            if (id == active && !location.pending() && reserved + space.windows.size() >= Session::max_windows) continue;
            if (id == active) space.active = space.windows.size();
            location.id = id;
            space.windows.push_back(location);
        }
        if (!space.windows.empty()) {
            pending_.workspace = std::move(space);
        }
    }

    void flush(bool exiting) {
        if (repairing_) return;
        if (!exiting) capture(false);
        if (reviewing_ || paused_) return;
        if (job_) {
            if (!job_->done) return;
            job_->join();
            last_ = job_->result;
            publication_ = std::move(job_->publication);
            if (last_ == ProfileSave::Saved) {
                committed(*job_);
                job_.reset();
                retry_ = 0;
            } else {
                // Freeze this exact batch across review and journal retries.
                // New widget events continue to accumulate in pending_.
                held_ = std::move(job_);
                auto &review = held_->changes.review;
                if (review.question) {
                    reviewing_ = true;
                    auto id = windows_.count(active_) ? active_ : windows_.begin()->first;
                    windows_.at(id)->show_session_review(*review.question, review.answers.size() + 1);
                    return;
                }
                if (last_ == ProfileSave::Conflict) report_conflict();
                retry_ = 16;
                if (exiting) return;
            }
        }
        if (!held_ && pending_.empty() && !publication_.active()) return;
        if (!exiting && retry_) { --retry_; return; }
        start_save();
    }

    void start_save() {
        if (held_) job_ = std::move(held_);
        else {
            job_ = std::make_unique<Session::Job>();
            job_->changes = std::move(pending_);
            job_->changes.base = base_;
            job_->changes.previous = previous_;
            pending_ = {};
        }
        job_->publication = std::move(publication_);
        publication_ = {};
        job_->start();
    }

    Application &app_;
    RevealSelection::Selection initial_selection_;
    TimerId timer_{}, close_timer_{}, grace_{};
    Session::Profile profile_, base_;
    Session::Workspace previous_;
    Session::Changes pending_;
    Session::Publication publication_;
    bool repairing_{};
    bool reviewing_{}, paused_{};
    ProfileSave last_{ProfileSave::Saved};
    std::unique_ptr<Session::Job> job_, held_;
    bool changed_{}, owns_session_{};
    unsigned retry_{};
    bool deciding_{};
    unsigned long active_{}, before_close_{};
    std::vector<unsigned long> closing_, order_;
    std::shared_ptr<SzponterWindow> first_;
    std::map<unsigned long, Session::Location> locations_;
    std::map<unsigned long, std::shared_ptr<SzponterWindow>> windows_;
};
}

int main(int argc, char *argv[]) {
    Launch::DirectoryRequest request;
    RevealSelection::Selection selection;
    std::vector<DocumentManifest::File> documents;
    bool directory = Launch::DirectoryRequest::requested(argc, argv);
    if (Launch::present(argc, argv) && Launch::decode(argc, argv, 2, Launch::file_manager, documents))
        directory = false;
    if (directory && (!request.parse(argc, argv) ||
        (!request.selection_fd.empty() && !RevealSelection::receive(request, selection)))) {
        fprintf(stderr, tr("szponter: invalid launch request\n", "szponter: błędne żądanie uruchomienia\n").text().c_str());
        return Launch::stale_result;
    }
    Application app(argc, argv);
    WindowController windows(app, std::move(selection));
    return windows.run(argc, argv, directory ? &request : nullptr, documents);
}
