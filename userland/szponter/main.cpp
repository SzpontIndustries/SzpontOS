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
            timer_ = app_.set_interval(300, [this] { flush(false); });
        });
        int result = app_.exec();
        app_.cancel_timer(timer_);
        if (close_timer_) app_.cancel_timer(close_timer_);
        if (flush(true) != ProfileSave::Saved) {
            fprintf(stderr, "szponter: could not confirm session save before exit\n");
            if (!result) result = 1;
        }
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
        ++open_windows_;
        if (saved) locations_[id] = *saved;
        window->activated = [this, id] {
            if (active_ == id) return;
            active_ = id;
            changed_ = true;
        };
        window->navigated = [this, id] {
            locations_[id] = windows_.at(id)->location();
            changed_ = true;
        };
        window->view_changed = [this](const Session::Directory &key, Session::View view) {
            Session::remember(profile_.views, key, view);
            Session::remember(pending_.views, key, view);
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
        window->on_close.connect([this, id] {
            // Coalesce WM_DELETE_WINDOW bursts during logout. If exec exits
            // first, persist the workspace as it was before the first close.
            if (!close_timer_) before_close_ = active_;
            else app_.cancel_timer(close_timer_);
            closing_.push_back(id);
            if (--open_windows_ == 0) {
                // X11 teardown can outlast the grace period. Freeze this
                // burst now, before any of its locations can be erased.
                close_timer_ = 0;
                active_ = before_close_;
                capture(true);
            } else {
                close_timer_ = app_.set_timeout(500, [this] {
                    close_timer_ = 0;
                    for (auto closed : closing_) locations_.erase(closed);
                    closing_.clear();
                    changed_ = true;
                });
            }
            // Window::close still has to save the selection and unregister.
            // For the last window exec() drains X11 before controller teardown.
            app_.set_timeout(0, [this, id] { windows_.erase(id); });
        });
        window->start(path, expected, saved);
        window->show();
        window->focus_files();
    }

private:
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
        if (exiting && close_timer_) active_ = before_close_;
        if (!changed_ || (close_timer_ && !exiting)) return;
        changed_ = false;
        if (!owns_session_ || !profile_.restore) return;
        Session::Workspace space;
        for (auto &[id, location] : locations_) {
            if (location.history.empty()) continue;
            if (space.windows.size() == Session::max_windows) {
                if (id != active_) continue;
                space.windows.pop_back();
            }
            if (id == active_) space.active = space.windows.size();
            space.windows.push_back(location);
        }
        if (!space.windows.empty()) pending_.workspace = std::move(space);
    }

    ProfileSave flush(bool exiting) {
        if (last_ == ProfileSave::Conflict) return last_;
        capture(exiting);
        if (job_) {
            if (!job_->done && !exiting) return ProfileSave::Indeterminate;
            job_->join();
            last_ = job_->result;
            publication_ = std::move(job_->publication);
            if (last_ == ProfileSave::Saved) {
                committed(job_->loaded);
            } else {
                if (pending_.empty()) retry_ = 16;
                job_->changes.merge(std::move(pending_));
                pending_ = std::move(job_->changes);
            }
            job_.reset();
            if (last_ == ProfileSave::Conflict) {
                report_conflict();
                return last_;
            }
        }
        if (pending_.empty() && !publication_.active()) return last_;
        if (exiting) {
            // Bypass timer backoff. A rename with an unconfirmed barrier is
            // still outstanding, even when there are no more UI edits.
            for (int attempt = 0; attempt < 3; ++attempt) {
                Session::Profile published;
                last_ = pending_.save(publication_, published);
                if (last_ == ProfileSave::Saved) {
                    committed(published);
                    break;
                }
                if (last_ == ProfileSave::Conflict) {
                    report_conflict();
                    break;
                }
                if (pending_.empty() && !publication_.active()) break;
            }
            return last_;
        }
        if (retry_) { --retry_; return last_; }
        job_ = std::make_unique<Session::Job>();
        job_->changes = std::move(pending_);
        job_->publication = std::move(publication_);
        pending_ = {};
        publication_ = {};
        job_->start();
        return ProfileSave::Indeterminate;
    }

    Application &app_;
    TimerId timer_{}, close_timer_{};
    Session::Profile profile_;
    Session::Changes pending_;
    Session::Publication publication_;
    ProfileSave last_{ProfileSave::Saved};
    std::unique_ptr<Session::Job> job_;
    bool changed_{}, owns_session_{};
    unsigned retry_{};
    size_t open_windows_{};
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
