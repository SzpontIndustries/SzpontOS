#include <SzpontUI/SzpontUI.hpp>
#include "DocumentLaunch.hpp"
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
    explicit WindowController(Application &app) : app_(app) {}

    int run(int argc, char **argv, const Launch::DirectoryRequest *request) {
        // A registered, unmapped window keeps the UI loop alive during profile I/O.
        first_ = std::make_shared<SzponterWindow>(profile_);
        job_ = std::make_unique<Session::Job>();
        job_->reading = true;
        job_->restoring = argc < 2 && !request;
        job_->start();
        timer_ = app_.set_interval(20, [this, argc, argv, request] {
            if (!job_->done) return;
            app_.cancel_timer(timer_);
            job_->join();
            publication_ = std::move(job_->publication);
            last_ = job_->result;
            bool readable = last_ == ProfileSave::Saved || last_ == ProfileSave::PublishedUnsynced;
            if (last_ == ProfileSave::Conflict) report_conflict();
            else if (!readable) fprintf(stderr, "szponter: could not recover session; preserving saved workspace\n");
            profile_ = std::move(job_->loaded);
            job_.reset();
            auto &space = profile_.workspace;
            // A one-off CLI/XDG launch must not replace an existing workspace.
            owns_session_ = readable && ((!request && argc < 2) || space.windows.empty());
            if (request) {
                const auto &hit = request->hit;
                const auto &path = request->open_parent ? request->parent_path : hit.path;
                const auto &expected = request->open_parent ? hit.parent : hit.version;
                if (int error = open(path, &expected, request)) {
                    fprintf(stderr, "szponter: cannot open approved directory '%s': %s\n", path.c_str(), strerror(error));
                    return app_.quit(Launch::stale_result);
                }
            } else if (argc > 1) {
                for (int i = 1; i < argc; ++i) {
                    if (int error = open(argv[i]))
                        fprintf(stderr, "szponter: cannot open directory '%s': %s\n", argv[i], strerror(error));
                }
                if (windows_.empty()) return app_.quit(1);
            } else if (profile_.restore && !space.windows.empty()) {
                // The last mapped window receives focus from the window manager.
                for (size_t i = 0; i < space.windows.size(); ++i)
                    if (i != space.active) show({}, nullptr, &space.windows[i]);
                show({}, nullptr, &space.windows[space.active]);
            } else show();
            timer_ = app_.set_interval(300, [this] {
                if (closing_.empty()) flush(false);
            });
        });
        int result = app_.exec();
        app_.cancel_timer(timer_);
        if (close_timer_) app_.cancel_timer(close_timer_);
        if (grace_) app_.cancel_timer(grace_);
        return result;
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
              const Session::Location *saved = nullptr) {
        auto window = first_ ? std::move(first_) : std::make_shared<SzponterWindow>(profile_);
        auto id = ++next_id_;
        active_ = id;
        windows_.emplace(id, window);
        if (saved) {
            locations_[id] = *saved;
            saved_ids_.resize(profile_.workspace.windows.size());
            saved_ids_[saved - profile_.workspace.windows.data()] = id;
        }
        else if (expected && Session::valid(path) && Session::usable(*expected))
            locations_[id].history.push_back({path, *expected});
        window->activated = [this, id] {
            if (active_ == id) return;
            active_ = id;
            changed_ = true;
        };
        window->navigated = [this, id] {
            locations_[id] = windows_.at(id)->location();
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
        window->reserve_repair = [this](const Session::Publication &base) {
            if (repairing_ || job_ || !closing_.empty() || !pending_.empty() ||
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
                for (size_t i = 0; i < saved_ids_.size() && i < space->windows.size(); ++i) {
                    auto key = saved_ids_[i];
                    auto live = windows_.find(key);
                    if (live != windows_.end())
                        live->second->apply_repair(profile_.workspace.windows[i], space->windows[i]);
                    else if (locations_.count(key)) locations_[key] = space->windows[i];
                }
                profile_.workspace = *space;
                changed_ = true;
                if (!closing_.empty() && closing_.size() == windows_.size()) capture(true);
            }
            for (auto &[key, live] : windows_) live->reload_places();
        };
        window->start(path, expected, saved);
        window->show();
        window->focus_files();
    }

private:
    using CloseAction = SzponterWindow::CloseAction;

    void handle_close(unsigned long id, CloseAction action) {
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
            deciding_ = leave_ = false;
            changed_ = true;
            return;
        }
        if (!deciding_) return;
        deciding_ = false;
        if (action == CloseAction::Leave) {
            // Defer destruction until the button's event has unwound.
            leave_ = true;
            return;
        }
        publication_.replace = publication_.revision_conflict;
        retry_ = 0;
        for (auto key : closing_) windows_.at(key)->show_close_state();
        start_save();
    }

    void advance_close() {
        if (grace_ || deciding_ || repairing_) return;
        for (auto id : closing_) if (!windows_.at(id)->drained()) return;
        if (closing_.size() == windows_.size() && !leave_) {
            flush(true);
            if (job_) return;
            if (last_ != ProfileSave::Saved) {
                deciding_ = true;
                for (auto id : closing_)
                    windows_.at(id)->show_close_state(last_, publication_.revision_conflict);
                return;
            }
        }
        app_.cancel_timer(close_timer_);
        close_timer_ = 0;
        for (auto id : closing_) {
            auto location = windows_.at(id)->location();
            if (location.pending()) locations_[id] = std::move(location);
            else locations_.erase(id);
            windows_.at(id)->finish_close();
            windows_.erase(id);
        }
        closing_.clear();
        if (!windows_.empty()) {
            if (!windows_.count(active_)) active_ = windows_.begin()->first;
            changed_ = true;
        }
    }

    void report_conflict() {
        fprintf(stderr, "szponter: session recovery conflict: invalid journal, changed profile or replaced directory; automatic saves stopped\n");
    }

    void committed(Session::Profile &disk) {
        profile_.workspace = std::move(disk.workspace);
        if (!pending_.toggle) {
            profile_.restore = disk.restore;
            if (!disk.restore) pending_.workspace = {};
        }
    }

    void capture(bool exiting) {
        if (!changed_) return;
        changed_ = false;
        if (!owns_session_ || !profile_.restore) return;
        Session::Workspace space;
        std::vector<unsigned long> ids;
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
        for (auto &[id, location] : locations_) {
            if (location.history.empty()) continue;
            if (location.pending() || id == active) --reserved;
            else if (space.windows.size() + reserved >= Session::max_windows) continue;
            if (space.windows.size() == Session::max_windows) break;
            if (id == active && !location.pending() && reserved + space.windows.size() >= Session::max_windows) continue;
            if (id == active) space.active = space.windows.size();
            space.windows.push_back(location);
            ids.push_back(id);
        }
        if (!space.windows.empty()) {
            pending_.workspace = std::move(space);
            pending_ids_ = std::move(ids);
        }
    }

    void flush(bool exiting) {
        if (repairing_) return;
        if (!exiting) capture(false);
        if (job_) {
            if (!job_->done) return;
            job_->join();
            last_ = job_->result;
            publication_ = std::move(job_->publication);
            if (last_ == ProfileSave::Saved) {
                if (!saving_ids_.empty()) saved_ids_ = std::move(saving_ids_);
                if (job_->loaded.workspace.windows.empty()) saved_ids_.clear();
                committed(job_->loaded);
            } else {
                if (pending_.workspace.windows.empty()) pending_ids_ = std::move(saving_ids_);
                if (pending_.empty()) retry_ = 16;
                job_->changes.merge(std::move(pending_));
                pending_ = std::move(job_->changes);
            }
            job_.reset();
            if (last_ == ProfileSave::Conflict) report_conflict();
            if (exiting && last_ != ProfileSave::Saved && !disabling_restore()) return;
        }
        if (last_ == ProfileSave::Conflict && !disabling_restore()) return;
        if (pending_.empty() && !publication_.active()) return;
        if (!exiting && retry_) { --retry_; return; }
        start_save();
    }

    bool disabling_restore() const {
        // Opting out discards the conflicting layout rather than replacing it.
        return publication_.revision_conflict && pending_.toggle && !pending_.restore;
    }

    void start_save() {
        saving_ids_.clear();
        if (!pending_.workspace.windows.empty()) saving_ids_ = std::move(pending_ids_);
        job_ = std::make_unique<Session::Job>();
        job_->changes = std::move(pending_);
        job_->publication = std::move(publication_);
        pending_ = {};
        publication_ = {};
        job_->start();
    }

    Application &app_;
    TimerId timer_{}, close_timer_{}, grace_{};
    Session::Profile profile_;
    Session::Changes pending_;
    Session::Publication publication_;
    bool repairing_{};
    std::vector<unsigned long> saved_ids_, saving_ids_, pending_ids_;
    ProfileSave last_{ProfileSave::Saved};
    std::unique_ptr<Session::Job> job_;
    bool changed_{}, owns_session_{};
    unsigned retry_{};
    bool deciding_{}, leave_{};
    unsigned long next_id_{}, active_{}, before_close_{};
    std::vector<unsigned long> closing_;
    std::shared_ptr<SzponterWindow> first_;
    std::map<unsigned long, Session::Location> locations_;
    std::map<unsigned long, std::shared_ptr<SzponterWindow>> windows_;
};
}

int main(int argc, char *argv[]) {
    Launch::DirectoryRequest request;
    bool approved = Launch::DirectoryRequest::requested(argc, argv);
    if (approved && !request.parse(argc, argv)) {
        fprintf(stderr, "szponter: invalid directory request\n");
        return Launch::stale_result;
    }
    Application app(argc, argv);
    WindowController windows(app);
    return windows.run(argc, argv, approved ? &request : nullptr);
}
