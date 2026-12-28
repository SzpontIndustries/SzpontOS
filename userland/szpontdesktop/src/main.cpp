/*
 * Szpont Experience graphical session
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <fcntl.h>
#include "Config.hpp"
#include "ClipboardManager.hpp"
#include "ClipboardDocumentExport.hpp"
#include <SzpontUI/Widgets/FileSelection.hpp>
#include "LaunchHistory.hpp"
#include "DisplayProfile.hpp"
#include "DisplayReview.hpp"
#include "Shell.hpp"
#include "LauncherCollectionRecovery.hpp"
#include "PlacementExitDialog.hpp"
#include "StartupReview.hpp"
#include "StartupDisable.hpp"
#include "../../szpontsettings/settings_startup_repair.hpp"
#include "AutostartSchedule.hpp"
#include "Wallpaper.hpp"
#include "WindowManager.hpp"
#include "XdgApp.hpp"
#include <SzpontSession/install_session.h>
#include <SzpontSession/desktop_ready.h>
#include <SzpontSession/login_session.h>
#include <SzpontSession/session_settings.h>
#include <SzpontSession/session_override.h>
#include <SzpontSession/active_profile.h>
#include "DisplayRecoveryStatus.hpp"
#include <X11/extensions/dpms.h>
#include <X11/extensions/randr.h>
#include <X11/keysym.h>
#include <deque>
#include <set>
#include <utility>
#include <atomic>
#include <cstring>
#include <string_view>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <pthread.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace SzpontUI;
using namespace SzpontDesktop;
using SzpontSession::SessionOverride;

// Keep the shared lock through X11 verification: a writer may already have
// installed a new keymap while its session.conf is still being staged.
struct SessionProfile {
    const bool system_only{session_system_only() != 0};
    std::string home;
    const uint64_t generation;
    int directory{-1}, fd{-1}, notify{-1};
    std::atomic<bool> done{false};
    session_settings_t settings{};
    file_version_t parent{}, version{};
    bool rejected{}, busy{}, account{};

    SessionProfile(const SessionProfile &) = delete;
    SessionProfile &operator=(const SessionProfile &) = delete;
    ~SessionProfile() {
        if (directory >= 0) close(directory);
        if (fd >= 0) close(fd);
        if (notify >= 0) close(notify);
    }

    explicit SessionProfile(uint64_t revision) : generation(revision) {
        if (!system_only) {
            if (const char *path = getenv("HOME")) home = path;
        }
    }

    void load() {
        if (system_only) {
            settings = session_system_settings();
            return;
        }
        directory = session_lock_profile(home.c_str(), LOCK_SH);
        int error = errno;
        if (directory >= 0) {
            // A crashed Settings writer drops its lock but its transaction
            // may still roll back. Only the rename to .committed is final.
            struct stat st{};
            if (!lstat((home + "/.config/szpontos/.settings.journal").c_str(), &st) || errno != ENOENT) {
                busy = true;
                return;
            }
            session_update_t update;
            int status = session_begin_profile(home.c_str(), directory, &update, &settings);
            parent = update.parent;
            version = update.base;
            if (!status) {
                account = update.base.filesystem != 0;
                if (account) {
                    return;
                }
                error = ENOENT;
            } else error = errno == ENOENT ? EAGAIN : errno;
        }
        busy = error == EAGAIN || error == EINTR || error == EBUSY;
        if (busy) return;
        rejected = error != ENOENT;
        settings = session_system_settings();
    }

    void watch() {
        if (system_only) return;
        notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        if (notify < 0) return;
        constexpr auto mask = IN_ONLYDIR | IN_DONT_FOLLOW | IN_CREATE | IN_DELETE | IN_MOVE |
                              IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
        inotify_add_watch(notify, "/etc", mask);
        // Session settings always live under HOME, independent of XDG_CONFIG_HOME.
        if (home.empty() || home.front() != '/' || home.size() > 200) return;
        std::string path = home;
        for (auto suffix : {"", "/.config", "/szpontos"}) {
            path += suffix;
            if (inotify_add_watch(notify, path.c_str(), mask) < 0) break;
        }
    }

    static bool invalidated(int watch_fd) {
        if (watch_fd < 0) return false;
        char buffer[4096];
        for (int batch = 0; batch < 4; ++batch) {
            auto n = read(watch_fd, buffer, sizeof(buffer));
            if (n <= 0) return !n || errno != EAGAIN;
            for (ssize_t pos = 0; pos < n;) {
                inotify_event event;
                if (size_t(n - pos) < sizeof(event)) return true;
                std::memcpy(&event, buffer + pos, sizeof(event));
                pos += sizeof(event);
                if (!event.len || event.len > size_t(n - pos) ||
                    (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)))
                    return true;
                std::string_view name(buffer + pos, strnlen(buffer + pos, event.len));
                if (name.empty() || name == ".config" || name == "szpontos" || name == "session.conf" ||
                    name == ".settings.journal" || name == "environment" || name == "localtime") return true;
                pos += event.len;
            }
        }
        return true;
    }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<SessionProfile>> owner(static_cast<std::shared_ptr<SessionProfile> *>(arg));
        auto &job = **owner;
        try {
            job.watch();
            job.load();
        } catch (const std::bad_alloc &) {
            job.busy = true;
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

// Xorg owns the idle clock and wakes the output on real input. Both timers
// are server-wide, so snapshot them once, before applying any account policy.
class ScreenPower {
    struct Policy {
        int timeout{}, interval{}, blanking{}, exposures{};
        CARD16 standby{}, suspend{}, off{};
        BOOL enabled{};

        bool read(Display *display) {
            CARD16 level;
            return DPMSInfo(display, &level, &enabled) &&
                   DPMSGetTimeouts(display, &standby, &suspend, &off) &&
                   XGetScreenSaver(display, &timeout, &interval, &blanking, &exposures);
        }

        bool install(Display *display) const {
            XResetScreenSaver(display);
            DPMSSetTimeouts(display, standby, suspend, off);
            if (enabled) {
                DPMSEnable(display);
                DPMSForceLevel(display, DPMSModeOn);
            } else {
                DPMSDisable(display); // Also forces On; ForceLevel requires enabled DPMS.
            }
            XSetScreenSaver(display, timeout, interval, blanking, exposures);
            // The setters queue requests; verify the actual server state.
            Policy actual;
            return actual.read(display) && actual.enabled == enabled && actual.standby == standby &&
                   actual.suspend == suspend && actual.off == off && actual.timeout == timeout &&
                   actual.interval == interval && actual.blanking == blanking && actual.exposures == exposures;
        }
    } original_;
    bool captured_{};
    int applied_{-1};

public:
    enum class Result { Applied, Unsupported, Failed, RestoreFailed };

    Result apply(Display *display, int minutes) {
        if (!captured_) {
            int event, error;
            if (!DPMSQueryExtension(display, &event, &error) || !DPMSCapable(display))
                return Result::Unsupported;
            if (!original_.read(display)) return Result::Failed;
            captured_ = true;
        }
        Policy before = original_;
        if (applied_ >= 0 && !before.read(display)) return Result::Failed;
        if (minutes == applied_ && before.enabled == (minutes != 0) && before.off == minutes * 60 &&
            !before.timeout && !before.interval && !before.standby && !before.suspend) return Result::Applied;
        Policy desired = original_;
        // Prevent the independent core saver from blanking earlier (or at
        // all for Never). Schedule only Off, without intermediate stages.
        desired.timeout = desired.interval = 0;
        desired.standby = desired.suspend = 0;
        desired.off = static_cast<CARD16>(minutes * 60);
        desired.enabled = minutes != 0;
        if (!desired.install(display)) {
            if (!before.install(display)) {
                applied_ = -1;
                return Result::RestoreFailed;
            }
            return Result::Failed;
        }
        applied_ = minutes;
        return Result::Applied;
    }

    void restore(Display *display) {
        applied_ = -1;
        if (captured_ && !original_.install(display))
            fputs("[szpontdesktop] Cannot restore X11 screen power settings.\n", stderr);
    }
};

// Each scan builds a fresh watch set alongside its snapshot, without touching X11.
template<class Job>
bool start_worker(const std::shared_ptr<Job> &job) {
    if (job->fd < 0) return false;
    pthread_attr_t attr;
    if (pthread_attr_init(&attr)) return false;
    pthread_t thread;
    auto *owner = new std::shared_ptr<Job>(job);
    int error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
    if (!error) error = pthread_create(&thread, &attr, Job::run, owner);
    pthread_attr_destroy(&attr);
    if (error) delete owner;
    return !error;
}

struct PinJob {
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    std::atomic<bool> done{false};
    std::vector<PinIntent> edits;
    std::vector<std::string> defaults;
    ProfileSave result{ProfileSave::Failed};
    std::string error;

    ~PinJob() { if (fd >= 0) close(fd); }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<PinJob>> owner(static_cast<std::shared_ptr<PinJob> *>(arg));
        auto &job = **owner;
        try {
            job.result = ThemeManager::publish_pins(job.edits, job.defaults, job.error);
        } catch (const std::bad_alloc &) {
            job.result = ProfileSave::Indeterminate;
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

struct CollectionJob {
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    LauncherCollectionRecovery model;
    bool failed{};
    std::atomic<bool> done{};
    ~CollectionJob() { if (fd >= 0) close(fd); }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<CollectionJob>> owner(static_cast<std::shared_ptr<CollectionJob> *>(arg));
        auto &job = **owner;
        try { job.model.valid = job.model.run(); }
        catch (const std::bad_alloc &) { job.model.valid = false; }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

struct ClipboardFilesJob {
    using Files = SessionMenu::ClipboardFiles;
    using Issue = Files::Issue;
    static constexpr size_t limit = 256;
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    std::atomic<bool> done{false}, cancelled{false};
    std::shared_ptr<const X11Backend::SelectionData> offer;
    Files result;
    bool confirm{};
    const char *error{}, *polish{};
    ~ClipboardFilesJob() { if (fd >= 0) close(fd); }

    static bool same_version(const file_version_t &a, const file_version_t &b) {
        return DocumentLaunch::same_object(a, b) && a.changes == b.changes;
    }

    static std::optional<Issue> inspect(Files::Item &item, const file_version_t &expected,
                                        const file_version_t &expected_parent = {}) {
        auto &file = item.file;
        const auto &path = file.path;
        auto slash = path.rfind('/');
        if (slash == path.npos || path.front() != '/' || path.back() == '/' || path.size() >= 256)
            return Issue::Unsupported;
        auto parent = path.substr(0, slash ? slash : 1);
        char resolved[PATH_MAX];
        struct stat st{};
        if (!realpath(path.c_str(), resolved) || szpont_lversion(path.c_str(), &file.version) ||
            szpont_lversion(parent.c_str(), &file.parent) || lstat(path.c_str(), &st))
            return errno == ENOENT || errno == ENOTDIR ? Issue::Missing : errno == EACCES ? Issue::Denied : Issue::Unavailable;
        if (path != resolved || (expected.filesystem && !same_version(expected, file.version)) ||
            (expected_parent.filesystem && !DocumentLaunch::same_object(expected_parent, file.parent)))
            return Issue::Changed;
        bool directory = S_ISDIR(st.st_mode);
        if (!directory && !S_ISREG(st.st_mode)) return Issue::Unsupported;
        if (access(path.c_str(), directory ? R_OK | X_OK : R_OK)) return Issue::Denied;
        // The registry probes bounded file contents with a checked read. Keep
        // its answer only if it still describes the named object and parent.
        int error = 0;
        item.mime = directory ? "inode/directory" : XdgRegistry::document_type(path.substr(slash + 1), path, error);
        file_version_t named{}, outer{};
        if (!realpath(path.c_str(), resolved) || path != resolved || szpont_lversion(path.c_str(), &named) ||
            !same_version(named, file.version) || szpont_lversion(parent.c_str(), &outer) ||
            !DocumentLaunch::same_object(outer, file.parent)) return Issue::Changed;
        if (error) return error == EAGAIN ? Issue::Changed : Issue::Unavailable;
        if (item.mime.empty()) return Issue::Unsupported;
        return {};
    }

    std::optional<FileSelection::Error> decode(FileSelection &selection) {
        if (offer->format != FileSelection::gnome && offer->format != FileSelection::uris)
            return FileSelection::decode(*offer, limit, selection);

        // A URI list can contain both local paths and foreign or malformed
        // entries. Keep the good paths; versioned native lists are atomic.
        std::string_view bytes = offer->bytes;
        if (bytes.find('\0') != bytes.npos) return FileSelection::Error::Invalid;
        auto line = [&] {
            auto end = bytes.find('\n');
            auto record = bytes.substr(0, end);
            bytes.remove_prefix(record.size() + (end != bytes.npos));
            if (!record.empty() && record.back() == '\r') record.remove_suffix(1);
            return record;
        };
        if (offer->format == FileSelection::gnome) {
            auto action = line();
            if (action != "copy" && action != "cut") return FileSelection::Error::Invalid;
            selection.cut = action == "cut";
        }
        std::set<std::string> seen;
        size_t count = 0;
        while (!bytes.empty() && !cancelled) {
            auto uri = line();
            if (offer->format == FileSelection::uris && (uri.empty() || uri.front() == '#')) continue;
            if (++count > limit) return FileSelection::Error::TooMany;
            // Some URI publishers spell directory paths with a final slash.
            auto operand = uri;
            if (!operand.empty() && operand.back() == '/') operand.remove_suffix(1);
            std::string path;
            if (FileSelection::local_uri(operand, path)) {
                if (seen.insert(path).second) selection.files.push_back({std::move(path), {}});
                else ++selection.duplicates;
            } else {
                std::string label(uri.substr(0, 120));
                for (auto &ch : label) if (static_cast<unsigned char>(ch) < 32 || static_cast<unsigned char>(ch) >= 127) ch = '?';
                if (label.size() < uri.size()) label += "…";
                result.skipped.emplace_back(std::move(label), Issue::InvalidUri);
            }
        }
        if (!count) return FileSelection::Error::Invalid;
        return {};
    }

    void check() {
        if (confirm) {
            auto ready = std::exchange(result.ready, {});
            for (auto &item : ready) {
                if (cancelled) return;
                if (!item.selected) {
                    result.ready.push_back(std::move(item));
                    continue;
                }
                auto version = item.file.version, parent = item.file.parent;
                if (auto issue = inspect(item, version, parent))
                    result.skipped.emplace_back(std::move(item.file.path), *issue);
                else result.ready.push_back(std::move(item));
            }
            return;
        }
        FileSelection selection;
        if (auto issue = decode(selection)) {
            if (*issue == FileSelection::Error::TooMany) {
                error = "Too many clipboard files (limit: 256).";
                polish = "Za dużo plików w schowku (limit: 256).";
            } else {
                error = "Invalid clipboard file list.";
                polish = "Nieprawidłowa lista plików w schowku.";
            }
            return;
        }
        result.cut = selection.cut;
        result.duplicates = selection.duplicates;
        for (size_t i = 0; i < selection.files.size() && !cancelled; ++i) {
            const auto &source = selection.files[i];
            Files::Item item{{source.path}, {}};
            auto parent = selection.parents.empty() ? file_version_t{} : selection.parents[i];
            result.sources.push_back({source.path, source.version, parent});
            if (auto issue = inspect(item, source.version, parent)) result.skipped.emplace_back(source.path, *issue);
            else result.ready.push_back(std::move(item));
        }
    }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<ClipboardFilesJob>> owner(static_cast<std::shared_ptr<ClipboardFilesJob> *>(arg));
        auto &job = **owner;
        try { job.check(); }
        catch (const std::bad_alloc &) {
            job.error = "Not enough memory to check clipboard files.";
            job.polish = "Brak pamięci do sprawdzenia plików ze schowka.";
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

struct ConfigScan {
    explicit ConfigScan(const ConfigSources &paths) : sources(paths) {}
    ConfigSources sources;
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)}, notify{-1};
    std::atomic<bool> done{false};
    DesktopConfig result;
    bool valid{}, aligned{}, superseded{};

    ~ConfigScan() {
        if (fd >= 0) close(fd);
        if (notify >= 0) close(notify);
    }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<ConfigScan>> owner(static_cast<std::shared_ptr<ConfigScan> *>(arg));
        auto &job = **owner;
        try {
            job.notify = job.sources.watch();
            job.valid = job.sources.read(job.result, &job.aligned);
        } catch (const std::bad_alloc &) {
            job.valid = false;
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }
};

struct CatalogScan {
    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    int notify{-1};
    bool partial_watch{};
    std::vector<std::string> missing;
    std::atomic<bool> cancelled{false}, done{false};
    AppCatalog result;
    bool include_menu{}, include_autostart{};
    int menu_error{};
    int startup_notify{-1}, startup_error{};
    std::vector<XdgRegistry::AutostartEntry> autostart;

    ~CatalogScan() {
        if (fd >= 0) close(fd);
        if (notify >= 0) close(notify);
        if (startup_notify >= 0) close(startup_notify);
    }

    bool observe_startup(const std::string &path) {
        if (cancelled) return false;
        // Keep this stream separate: changes invalidate pending launches, not
        // the menu. Version checks also cover filesystems without watches.
        if (startup_notify >= 0) {
            constexpr auto changes = IN_CREATE | IN_DELETE | IN_MOVE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
            if (inotify_add_watch(startup_notify, path.c_str(), IN_ONLYDIR | changes | IN_MODIFY | IN_CLOSE_WRITE) < 0 &&
                errno == ENOENT) {
                auto parent = path;
                while (parent.size() > 1) {
                    parent.resize(std::max<size_t>(1, parent.rfind('/')));
                    if (inotify_add_watch(startup_notify, parent.c_str(), IN_ONLYDIR | changes) >= 0 || errno != ENOENT)
                        break;
                }
            }
        }
        return true;
    }

    bool startup_changed() const {
        if (startup_notify < 0) return false;
        char events[1024];
        return read(startup_notify, events, sizeof(events)) >= 0 || errno != EAGAIN;
    }

    bool observe(const std::string &path) {
        if (cancelled) return false;
        if (notify < 0) return true;
        if (inotify_add_watch(notify, path.c_str(), IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE |
                IN_MODIFY | IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
            // Missing data roots are common. Probe a bounded number instead of
            // repeatedly walking the entire catalog while they don't exist.
            if ((errno == ENOENT || errno == ENOTDIR) && missing.size() < 8) missing.push_back(path);
            else partial_watch = true;
        }
        return true;
    }

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<CatalogScan>> owner(static_cast<std::shared_ptr<CatalogScan> *>(arg));
        auto &job = **owner;
        try {
            if (job.include_menu && !job.cancelled) {
                job.notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
                auto apps = XdgRegistry::scan_menu([&job](const auto &path) { return job.observe(path); }, job.menu_error);
                if (!job.cancelled && !job.menu_error)
                    job.result = std::make_shared<const std::vector<XdgApp>>(std::move(apps));
            }
            if (job.include_autostart && !job.cancelled) {
                job.startup_notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
                job.autostart = XdgRegistry::autostart_entries(job.startup_error,
                    [&job](const auto &path) { return job.observe_startup(path); });
                // A nonempty snapshot has verified directory precedence. Its
                // read errors belong to individual masked files, not the tree.
                if (!job.autostart.empty()) job.startup_error = 0;
            }
        } catch (const std::bad_alloc &) {
            job.startup_error = ENOMEM;
        }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }

    static std::shared_ptr<CatalogScan> start(bool include_menu, bool include_autostart) {
        auto job = std::make_shared<CatalogScan>();
        job->include_menu = include_menu;
        job->include_autostart = include_autostart;
        return start_worker(job) ? job : nullptr;
    }
};

class DesktopSession {
public:
    DesktopSession(Application &app, X11Backend &backend, const session_settings_t &baseline, int ready_fd,
                   SessionOverride selection)
        : app_(app), active_(baseline), selection_(selection), ready_fd_(ready_fd), backend_(backend),
          clipboard_(app, backend), size_(backend.screen_size()),
          wm_(backend.display(), backend.screen(), backend.root_window()),
          wallpaper_(backend.display(), backend.root_window(), backend.screen()),
          panel_(wm_), launcher_(apps_), session_(clipboard_), remaining_(wm_) {}

    ~DesktopSession() {
        close_activation();
        close_ready();
        cancel_clipboard_files();
        if (collection_job_) app_.unwatch_fd(collection_job_->fd);
        app_.cancel_timer(export_timer_);
        if (export_job_ && export_job_->running) pthread_join(export_job_->thread, nullptr);
        app_.cancel_timer(document_timer_);
        if (history_.fd >= 0) app_.unwatch_fd(history_.fd);
        if (pin_job_) app_.unwatch_fd(pin_job_->fd);
        if (disable_job_) app_.unwatch_fd(disable_job_->fd);
        clipboard_.on_history_changed = {};
        app_.cancel_timer(maintenance_);
        app_.cancel_timer(session_timer_);
        close_session_watch();
        if (session_job_) app_.unwatch_fd(session_job_->fd);
        app_.cancel_timer(scan_timer_);
        stop_startup();
        app_.cancel_timer(config_timer_);
        close_config_watch();
        if (config_scan_) app_.unwatch_fd(config_scan_->fd);
        close_catalog_watch();
        if (scan_) {
            scan_->cancelled = true;
            app_.unwatch_fd(scan_->fd);
        }
        backend_.on_display_change = {};
        backend_.set_raw_event_filter({});
        wm_.on_windows_changed = {};
        auto &theme = ThemeManager::instance();
        theme.changed.disconnect(theme_connection_);
        theme.appearance_changed.disconnect(profile_connection_);
    }

    bool initialize(bool safe_display, bool skip_autostart) {
        safe_display_ = safe_display;
        // Finish the automatic phase immediately. Only F8 can request a
        // startup snapshot in this session; normal menu scans stay independent.
        manual_startup_ = skip_autostart;
        autostarted_ = skip_autostart;
        if (!wm_.initialize()) return false;
        clipboard_.initialize();
        display_atom_ = XInternAtom(backend_.display(), X11Backend::display_atom, False);
        load_display(backend_.display_modes());
        size_ = root_size();
        if (size_.width <= 0 || size_.height <= 0) size_ = backend_.screen_size();
        backend_.on_display_change = [this] { display_changed(); };
        region_atom_ = XInternAtom(backend_.display(), X11Backend::session_settings_atom, False);
        open_activation();
        // Subscribe the desktop's own widgets to the same live profile as
        // clients. Starting this monitor before the nonce would follow disk.
        if (selection_ && !system_only_ && !activation_.owner) return false;
        ThemeManager::instance().enable_profile();
        recovery_atom_ = XInternAtom(backend_.display(), DisplayRecoveryStatus::name, False);
        confirm_atom_ = XInternAtom(backend_.display(), DisplayRecoveryStatus::confirm, False);
        publish_recovery(backend_.display_modes());
        wm_.on_windows_changed = [this]() {
            refresh_panel();
            if (logout_ != Logout::Idle) schedule_review();
        };
        remaining_.on_wait = [this] { wait_for_clients(); };
        remaining_.on_cancel = [this] { cancel_logout(); };
        remaining_.on_force = [this] {
            if (logout_ != Logout::Decision) return;
            if (review_timer_ || !wm_.force_logout(decision_revision_)) {
                decision_revision_ = wm_.client_revision();
                schedule_review();
                panel_.report("Window list changed. Review before forcing quit.",
                              "Lista okien uległa zmianie. Sprawdź ją przed zamknięciem.");
                return;
            }
            wait_for_clients();
        };
        panel_.on_launcher = [this]() { toggle_launcher(); };
        panel_.on_session = [this]() {
            if (logout_ != Logout::Idle) return show_remaining(true);
            launcher_.dismiss();
            panel_.set_launcher_active(false);
            if (session_.is_visible()) {
                session_.dismiss();
                panel_.set_session_active(false);
                restore_focus();
            } else {
                if (publication_session_current() && retry_recovery_) recover_export();
                session_.open(workarea_, panel_.panel_right_x());
                panel_.set_session_active(true);
                if (manual_startup_ && autostarted_)
                    panel_.report("F8: Review skipped apps", "F8: Pominięte aplikacje");
                else if (autostarted_ && !startup_failures_.empty())
                    panel_.report("F8: Startup problems", "F8: Problemy z autostartem");
            }
        };
        launcher_.on_launch = [this](const XdgApp &app) { launch(app); };
        history_.changed = [this, previous = ProfileSave::Saved, generation = uint64_t{}]
            (const auto &ids, bool ready, bool enabled, bool pending, ProfileSave status) mutable {
            using HistoryStatus = LauncherWindow::HistoryStatus;
            if (!enabled || generation != history_.generation()) recent_launches_.clear();
            generation = history_.generation();
            launcher_.set_recent(ids, enabled, !ready ? HistoryStatus::Unavailable :
                status != ProfileSave::Saved ? HistoryStatus::Retrying : pending ? HistoryStatus::Saving : HistoryStatus::Ready);
            if (logout_ == Logout::HistoryDecision) {
                if (history_.unresolved()) show_save_dialog(false);
                else {
                    pin_prompt_->hide();
                    logout_ = Logout::Saving;
                    schedule_review();
                }
            }
            if (pending && status == ProfileSave::Saved) return;
            if (previous == status) return;
            previous = status;
            if (status == ProfileSave::Saved) {
                fputs("[szpontdesktop] Launch history recovered.\n", stderr);
            } else if (status == ProfileSave::PublishedUnsynced) {
                fputs("[szpontdesktop] Launch history published; retrying directory sync.\n", stderr);
                panel_.report("History updated, retrying disk sync", "Historia zaktualizowana, ponawiam synchronizację");
            } else if (status == ProfileSave::Indeterminate) {
                fputs("[szpontdesktop] Launch history publication uncertain; checking profile again.\n", stderr);
                panel_.report("Checking history update…", "Sprawdzam zapis historii…");
            } else if (status == ProfileSave::Conflict) {
                panel_.report("History changed elsewhere, refreshing…", "Historia zmieniona w innej sesji, odświeżam…");
            } else {
                fputs("[szpontdesktop] Launch history update failed; retrying.\n", stderr);
                panel_.report("History unavailable, retrying…", "Historia niedostępna, ponawiam…");
            }
        };
        if (history_.fd >= 0) app_.watch_fd(history_.fd, [this] { history_.poll(); });
        history_.refresh();
        launcher_.on_search_status = [this] {
            if (logout_ == Logout::SearchDecision) {
                if (launcher_.launcher_pending()) return show_save_dialog(false);
                pin_prompt_->hide();
                logout_ = Logout::Saving;
                schedule_review();
            } else if (logout_ == Logout::Idle && launcher_.launcher_pending()) {
                if (launcher_.pin_export_pending())
                    return panel_.report("Resume pin export (Ctrl+P)", "Wznów eksport przypięć (Ctrl+P)");
                panel_.report("Check saved searches in Files (F11)", "Sprawdź zapisane wyszukiwania w Plikach (F11)");
            }
        };
        if (!system_only_) {
            launcher_.recover_searches();
            launcher_.recover_pin_export();
        }
        launcher_.on_history_enabled = [this](bool enabled) { history_.set_enabled(enabled); };
        launcher_.on_recent = [this] {
            history_.refresh();
            invalidate_catalog(); // TryExec and previously missing roots may have changed.
        };
        launcher_.on_remove_recent = [this](std::string id) {
            if (id.empty()) recent_launches_.clear();
            else recent_launches_.erase(std::remove(recent_launches_.begin(), recent_launches_.end(), id),
                                        recent_launches_.end());
            history_.edit(id, true);
        };
        launcher_.on_launch_recent = [this](std::string id) {
            panel_.set_launcher_active(false);
            // Recheck precedence as well as the file: a new Hidden override can
            // mask a still-valid system entry before inotify has been drained.
            recent_launches_.push_back(std::move(id));
            invalidate_catalog();
        };
        launcher_.on_stale_document = [this] {
            panel_.set_launcher_active(false);
            report_stale_result();
        };
        launcher_.on_directory = [this](const DocumentLaunch::File &folder, bool open_parent) {
            panel_.set_launcher_active(false);
            if (logout_ != Logout::Idle) return;
            std::vector<std::string> args{DocumentLaunch::file_manager,
                                          open_parent ? DocumentLaunch::directory_location : DocumentLaunch::directory,
                                          folder.path};
            if (!DocumentLaunch::attach(args, {folder})) return report_stale_result();
            auto startup = wm_.startup_context(true);
            auto pid = XdgApp::launch_command(std::move(args), {},
                                              XdgApp::LaunchMode::Inherit, &startup);
            if (pid <= 0) return panel_.report("Cannot open folder", "Nie można otworzyć katalogu");
            children_.push_back(pid);
            openers_.push_back(pid);
            wm_.expect_launch(startup, pid, "szponter");
        };
        launcher_.on_pick_documents = [this] { pick_documents(); };
        if (!system_only_) {
            launcher_.on_collection_reports = [this] {
                launcher_.dismiss();
                panel_.set_launcher_active(false);
                show_collection({});
            };
            Collection saved;
            if (saved.account()) show_collection(std::move(saved), true);
        }
        launcher_.on_documents = [this](DocumentSearch::Selection selection, bool open_parent,
                                        std::optional<LauncherWindow::SearchCriteria> search) {
            panel_.set_launcher_active(false);
            if (logout_ != Logout::Idle || selection.files.empty()) return;
            // Keep one request across opener batches so partial stale results
            // are reported once, including conflicts on earlier pages.
            documents_.push_back({std::move(selection), open_parent, std::move(search)});
            open_next_document();
        };
        panel_.on_launch = [this](const XdgApp &app) { launch(app); };
        launcher_.on_action = panel_.on_action = [this](std::string id, std::string action) {
            launch_action(id, action);
        };
        panel_.on_pin = [this](const std::string &id, bool pin, const std::string &replacement) {
            pin_app(id, pin, replacement);
        };
        panel_.on_rescan = [this] {
            if (logout_ == Logout::Idle) invalidate_catalog();
        };
        session_.on_settings = [this]() { launch(resolve_command("szpontsettings")); };
        session_.on_read_files = [this] { read_clipboard_files(); };
        session_.on_cancel_files = [this] { cancel_clipboard_files(); };
        session_.on_confirm_files = [this](SessionMenu::ClipboardFiles files) {
            read_clipboard_files(std::move(files));
        };
        session_.on_save_document = [this](std::string text) { save_clipboard_document(std::move(text)); };
        session_.on_save_image = [this](size_t id) { save_clipboard_document({}, id); };
        session_.on_save_action = [this](size_t id, SessionMenu::SaveAction action) {
            using Action = SessionMenu::SaveAction;
            panel_.set_session_active(false);
            restore_focus();
            if (logout_ != Logout::Idle || !publication_session_current() || !export_job_ || export_job_->id != id) return;
            if (export_job_->running) {
                if (action == Action::Cancel) export_job_->cancel = true;
                return;
            }
            if (action == Action::Discard) return discard_export();
            if (action == Action::Choose) return save_clipboard_document({}, 0, id);
            if (action == Action::Retry) start_export();
        };
        session_.on_publication = [this](SessionMenu::Publication result, SessionMenu::PublicationAction action) {
            panel_.set_session_active(false);
            restore_focus();
            if (logout_ != Logout::Idle || !publication_session_current()) return;
            const auto &file = result.file;
            auto slash = file.path.rfind('/');
            auto folder = file.path.substr(0, slash ? slash : 1);
            file_version_t now{};
            // Sibling saves change the directory counter, not its identity.
            if (szpont_lversion(folder.c_str(), &now) || !DocumentLaunch::same_object(now, file.parent))
                return panel_.report("Save folder replaced or unavailable", "Folder zapisu podmieniony lub niedostępny");
            char resolved[PATH_MAX];
            if (!realpath(file.path.c_str(), resolved) || file.path != resolved || access(resolved, R_OK) ||
                szpont_lversion(resolved, &now) || !ClipboardFilesJob::same_version(now, file.version) ||
                szpont_lversion(folder.c_str(), &now) || !DocumentLaunch::same_object(now, file.parent))
                return panel_.report("Saved file changed or unavailable", "Zapisany plik zmieniony lub niedostępny");
            if (action == SessionMenu::PublicationAction::CopyPath) {
                if (!backend_.copy_text(panel_.backend_handle(), file.path))
                    return panel_.report("Cannot copy file path", "Nie można skopiować ścieżki pliku");
                return panel_.report("File path copied", "Skopiowano ścieżkę pliku");
            }
            if (action == SessionMenu::PublicationAction::Reveal) {
                DocumentRequest request;
                request.selection.files.push_back(file);
                request.parent = true;
                documents_.push_back(std::move(request));
                return open_next_document();
            }
            std::vector<std::string> args{result.png ? "/usr/bin/szpontview" : "/usr/bin/szpontedit"};
            if (!result.png) args.push_back(DocumentLaunch::document_separator);
            args.push_back(file.path);
            if (!DocumentLaunch::attach(args, {file})) return report_stale_result();
            auto startup = wm_.startup_context(true);
            auto pid = XdgApp::launch_command(std::move(args), {}, XdgApp::LaunchMode::Inherit, &startup);
            if (pid <= 0) return panel_.report("Cannot open document", "Nie można otworzyć dokumentu");
            children_.push_back(pid);
            openers_.push_back(pid);
            wm_.expect_launch(startup, pid, result.png ? "szpontview" : "szpontedit");
        };
        clipboard_.on_history_changed = [this] {
            session_.refresh_history();
            if (logout_ != Logout::ClipboardDecision) return;
            if (clipboard_.preference_pending()) return show_save_dialog(false);
            pin_prompt_->hide();
            logout_ = Logout::Saving;
            schedule_review();
        };
        session_.on_copy = [this](size_t index) {
            panel_.set_session_active(false);
            if (!clipboard_.publish(index, panel_.backend_handle()))
                panel_.report("Could not copy clipboard entry.", "Nie udało się skopiować wpisu schowka.");
            restore_focus();
        };
        session_.on_logout = [this](SessionMenu::Action action) { logout(action); };
        wm_.on_toggle_app_menu = [this]() { toggle_launcher(); };
        wm_.on_session_exit_requested = [this]() { logout(); };
        wm_.on_quick_launch = [this](const std::string &id) { launch(id); };
        wm_.on_pick_documents = [this] { pick_documents(); };
        wm_.on_close_popup = [this] {
            if (!picker_ || !picker_->is_visible() || !picker_focused()) return false;
            picker_->close();
            return true;
        };
        backend_.set_raw_event_filter([this](const void *native) {
            const auto &event = *static_cast<const XEvent *>(native);
            if (clipboard_.handle_event(event)) return true;
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == confirm_atom_ && event.xclient.format == 32) {
                confirm_layout(event.xclient);
                return true;
            }
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == display_atom_ && event.xclient.format == 32) {
                display_request(event.xclient);
                return true;
            }
            if (trial_owner_ && ((event.type == DestroyNotify && event.xdestroywindow.window == trial_owner_) ||
                                (event.type == UnmapNotify && event.xunmap.window == trial_owner_)))
                end_trial(false);
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == retry_atom_ && activation_.requested(event.xclient)) {
                retry_sequence_ = activation_.sequence;
                invalidate_session();
                return true;
            }
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == region_atom_ && event.xclient.format == 32) {
                // The event is only an invalidation: never trust settings from another X client.
                if (!system_only_) invalidate_session();
                return true;
            }
            if (event.type == ConfigureNotify && event.xconfigure.window == backend_.root_window()) {
                display_changed();
                return true;
            }
            // Mapping a popup under the pointer then giving it keyboard focus
            // drops implicit pointer focus, even though it remains the target.
            if (event.type == FocusOut && event.xfocus.detail != NotifyPointer) {
                if (auto *handle = static_cast<X11WindowData *>(launcher_.backend_handle());
                    handle && event.xfocus.window == handle->x_win && event.xfocus.mode == NotifyNormal) {
                    launcher_.dismiss();
                    panel_.set_launcher_active(false);
                }
                if (auto *handle = static_cast<X11WindowData *>(session_.backend_handle());
                    handle && event.xfocus.window == handle->x_win && event.xfocus.mode == NotifyNormal) {
                    session_.dismiss();
                    panel_.set_session_active(false);
                }
            }
            if (event.type == KeyPress && session_.is_visible() && autostarted_ && (manual_startup_ || !startup_failures_.empty()) &&
                XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0) == XK_F8) {
                session_.dismiss();
                panel_.set_session_active(false);
                if (manual_startup_ && !disable_job_) {
                    restore_focus();
                    startup_failures_.clear();
                    request_startup({});
                } else show_startup_review();
                return true;
            }
            if (event.type == KeyPress && XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0) == 0xff1b &&
                (launcher_.is_visible() || session_.is_visible())) {
                if (launcher_.is_visible() && launcher_.back()) return true;
                if (session_.is_visible() && session_.back()) return true;
                launcher_.dismiss();
                session_.dismiss();
                panel_.set_launcher_active(false);
                panel_.set_session_active(false);
                restore_focus();
                return true;
            }
            if (picker_ && picker_->is_visible()) {
                auto *handle = static_cast<X11WindowData *>(picker_->backend_handle());
                if (handle && event.type == ButtonPress && event.xbutton.window == handle->x_win)
                    focus_popup(*picker_);
            }
            return wm_.handle_event(event);
        });
        // Establish the login snapshot before the event loop and autostart.
        install_config_watch(sources_.watch());
        if (!sources_.read(base_, &explicit_alignment_)) base_ = DesktopConfig::load();
        auto &theme = ThemeManager::instance();
        theme_connection_ = theme.changed.connect([this]() { apply_appearance(); });
        profile_connection_ = theme.appearance_changed.connect([this]() { apply_appearance(); });
        apply_appearance();
        panel_.show();
        refresh_panel();
        if (manual_startup_) panel_.report("Startup skipped · Session menu: F8", "Pominięto autostart · Menu sesji: F8");
        if (!session_system_only()) {
            pins_pending_ = true;
            poll_pins(); // Resume the account journal even without a new click.
            recover_export();
        }
        refresh_pending_ = true;
        // The observer never writes. Hangup cancels a timed-out handshake.
        if (ready_fd_ >= 0) app_.watch_fd(ready_fd_, [this] { close_ready(); });
        refresh_session();
        maintenance_ = app_.set_interval(1000, [this]() {
            // Release the X window outside the close / on_paths signal stack.
            if (picker_ && !picker_->is_visible()) picker_.reset();
            if (export_job_ && !publication_invalid_ && !publication_session_current() &&
                logout_ == Logout::ExportDecision) cancel_logout();
            history_.poll();
            poll_pins();
            if (session_job_ && session_job_->done) complete_session();
            if (!system_only_ && session_ticks_ < 5) ++session_ticks_;
            if (!scan_) poll_session();
            if (config_scan_ && config_scan_->done) complete_config();
            if (!config_scan_ && !config_timer_ && ++config_ticks_ >= 5) start_config();
            // A withdrawn frame or a missed RandR notification must also abort the trial.
            if (trial_owner_ || rejected_profile_ || recovery_.pending || settling_ || ++display_ticks_ >= 5) display_changed();
            if (scan_ && scan_->done) complete_scan();
            if (disable_job_ && disable_job_->done) complete_disable();
            if (pending_startup_ && pending_startup_->startup_changed()) invalidate_catalog();
            if (!scan_ && !scan_timer_) {
                for (const auto &path : missing_roots_) {
                    struct stat st{};
                    if (!stat(path.c_str(), &st) && S_ISDIR(st.st_mode)) { retry_scan_ = true; break; }
                }
                if (retry_scan_ || (fallback_ticks_ && !--fallback_ticks_)) start_scan();
                else if (startup_due()) start_scan(!menu_ready_);
            }
            panel_.update_time();
            reap();
        });
        puts("[szpontdesktop] Szpont Experience Desktop Environment ready.");
        fflush(stdout);
        return true;
    }

    void finish() {
        close_ready();
        stop_startup();
        if (startup_prompt_) startup_prompt_->hide();
        // The backend can also leave exec() without a logout negotiation.
        if (!placement_deadline_) {
            const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (!wm_.flush_placements()) {
                if (std::chrono::steady_clock::now() >= until) {
                    report_placement_timeout();
                    break;
                }
                usleep(25000);
            }
        }
        stop_documents();
        // Only an unexpected backend exit needs a fallback. Never restart a
        // publication the user explicitly chose to leave unconfirmed.
        if (!leave_pins_ && pins_pending_) {
            const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
            pin_retry_ = {};
            while (pins_pending_ && std::chrono::steady_clock::now() < deadline) {
                poll_pins(true);
                if (pins_pending_) usleep(10000);
            }
            if (pins_pending_) fputs("[szpontdesktop] Taskbar changes unconfirmed at exit.\n", stderr);
        }
        history_.finish();
        if (clipboard_.preference_pending())
            fputs("[szpontdesktop] Clipboard history preference unconfirmed at exit.\n", stderr);
        session_.clear_publications();
        clipboard_.shutdown();
        end_trial(false);
        reap();
        // Give clients that withdrew their last window time to exit normally.
        auto drain = [this](int attempts) {
            while (!children_.empty() && attempts-- > 0) {
                usleep(10000);
                reap();
            }
        };
        drain(10);
        for (int sig : {SIGTERM, SIGKILL}) {
            for (pid_t pid : children_) {
                if (pid <= 1) continue;
                // Only target a group still led by our unreaped child.
                const auto sid = getsid(0);
                bool group = sid > 0 && getpgid(pid) == pid && pid != getpgrp() && getsid(pid) == sid;
                kill(group ? -pid : pid, sig);
            }
            drain(30);
        }
        close_activation();
        if (!apply_input(session_system_settings()))
            fputs("[szpontdesktop] Cannot reset X11 input on logout.\n", stderr);
        power_.restore(backend_.display());
    }

private:
    void close_config_watch() {
        if (config_fd_ < 0) return;
        app_.unwatch_fd(config_fd_);
        close(config_fd_);
        config_fd_ = -1;
    }

    void install_config_watch(int fd) {
        close_config_watch();
        config_fd_ = fd;
        if (fd >= 0) app_.watch_fd(fd, [this] {
            if (ConfigSources::invalidated(config_fd_)) invalidate_config();
        });
    }

    void invalidate_config() {
        close_config_watch();
        if (config_scan_) config_scan_->superseded = true;
        else if (!config_timer_) config_timer_ = app_.set_timeout(150, [this] {
            config_timer_ = 0;
            start_config();
        });
    }

    void start_config() {
        config_ticks_ = 0;
        auto job = std::make_shared<ConfigScan>(sources_);
        if (!start_worker(job)) return;
        config_scan_ = std::move(job);
        app_.watch_fd(config_scan_->fd, [this] { complete_config(); });
    }

    void complete_config() {
        if (!config_scan_ || !config_scan_->done) return;
        auto job = std::move(config_scan_);
        app_.unwatch_fd(job->fd);
        // Both watches may be ready in the same poll turn as the worker.
        if (job->superseded || ConfigSources::invalidated(config_fd_) || ConfigSources::invalidated(job->notify))
            return invalidate_config();
        install_config_watch(job->notify);
        job->notify = -1;
        if (!job->valid || (base_ == job->result && explicit_alignment_ == job->aligned)) return;
        base_ = std::move(job->result);
        explicit_alignment_ = job->aligned;
        apply_appearance();
    }

    void close_catalog_watch() {
        if (notify_fd_ < 0) return;
        app_.unwatch_fd(notify_fd_);
        close(notify_fd_);
        notify_fd_ = -1;
    }

    void catalog_events() {
        // Bound each turn of the GUI loop. poll will wake us again for any backlog.
        char buffer[8192];
        ssize_t n = read(notify_fd_, buffer, sizeof(buffer));
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return;
        bool lost = n <= 0, changed = false;
        for (ssize_t pos = 0; pos < n;) {
            // SzpontOS packs variable-length names without alignment padding.
            inotify_event event;
            if (size_t(n - pos) < sizeof(event)) { lost = true; break; }
            std::memcpy(&event, buffer + pos, sizeof(event));
            pos += sizeof(event);
            if (event.len > size_t(n - pos) || (event.mask & (IN_Q_OVERFLOW | IN_IGNORED |
                IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF))) { lost = true; break; }
            const char *name = buffer + pos;
            size_t len = strnlen(name, event.len);
            if (!len || (event.mask & IN_ISDIR) ||
                (len > 8 && !std::memcmp(name + len - 8, ".desktop", 8))) changed = true;
            pos += event.len;
        }
        if (lost) close_catalog_watch();
        if (lost || changed) invalidate_catalog();
    }

    void invalidate_catalog() {
        // At most one scan plus one coalesced follow-up, even during bulk installs.
        if (catalog_ready_) {
            catalog_ready_ = false;
            refresh_panel();
        }
        stop_startup();
        if (scan_) scan_->cancelled = true;
        else if (!scan_timer_) scan_timer_ = app_.set_timeout(150, [this] {
            scan_timer_ = 0;
            start_scan();
        });
    }

    bool startup_due() const {
        return !autostarted_ && !pending_startup_ && logout_ == Logout::Idle && !refresh_pending_ &&
               std::chrono::steady_clock::now() >= startup_retry_;
    }

    void stop_startup() {
        if (startup_timer_) app_.cancel_timer(startup_timer_);
        startup_timer_ = 0;
        pending_startup_.reset();
    }

    void complete_disable() {
        if (!disable_job_ || !disable_job_->done) return;
        app_.unwatch_fd(disable_job_->fd);
        auto job = std::move(disable_job_);
        for (auto &[id, result] : job->rows) startup_failures_[id] = std::move(result);
        if (startup_prompt_->is_visible()) show_startup_review();
        else panel_.report("F8: Startup save results", "F8: Wyniki zapisu autostartu");
    }

    void request_startup(std::set<std::string> ids) {
        requested_ids_ = std::move(ids);
        autostarted_ = false;
        startup_retry_ = {};
        invalidate_catalog();
    }

    void show_startup_review() {
        if (logout_ != Logout::Idle || !autostarted_ || startup_failures_.empty()) return;
        Size size{std::min(workarea_.width, ui_px(820)), std::min(workarea_.height, ui_px(360))};
        if (!startup_prompt_) {
            startup_prompt_ = std::make_unique<SzpontUI::Window>(size, "Startup");
            startup_prompt_->set_visible(false);
            startup_prompt_->set_override_redirect(true);
            startup_dialog_ = std::make_shared<StartupReview>();
            startup_prompt_->set_root_widget(startup_dialog_);
            startup_prompt_->set_close_guard([this] {
                startup_prompt_->hide();
                restore_focus();
                return false;
            });
            startup_dialog_->choose = [this](StartupReview::Choice choice, std::set<std::string> ids) {
                using Choice = StartupReview::Choice;
                if (logout_ != Logout::Idle || !autostarted_) return;
                if (disable_job_ && choice != Choice::Later) return;
                if (choice == Choice::Repair) {
                    if (ids.size() != 1 || !AutostartProfile::valid_id(*ids.begin())) return;
                    auto it = startup_failures_.find(*ids.begin());
                    if (it == startup_failures_.end()) return;
                    const auto &failure = it->second;
                    auto reason = failure.reason();
                    if (failure.error) reason += " · errno " + std::to_string(failure.error);
                    auto startup = wm_.startup_context(true);
                    auto pid = XdgApp::launch_command({"/usr/bin/szpontsettings", StartupRepair::option,
                        it->first + ".desktop", reason, failure.reviewed ? StartupRepair::signature(*failure.reviewed) : ""},
                        {}, XdgApp::LaunchMode::Inherit, &startup);
                    if (pid <= 0) return panel_.report("Cannot open Settings", "Nie można otworzyć Ustawień");
                    children_.push_back(pid);
                    wm_.expect_launch(startup, pid, "szpontsettings");
                    startup_prompt_->hide();
                    return restore_focus();
                }
                if (choice == Choice::Disable) {
                    auto job = std::make_shared<StartupDisable>();
                    for (const auto &id : ids) {
                        auto it = startup_failures_.find(id);
                        if (!id.empty() && it != startup_failures_.end()) job->rows.emplace(*it);
                    }
                    if (job->rows.empty()) return show_startup_review();
                    if (start_worker(job)) {
                        disable_job_ = job;
                        app_.watch_fd(job->fd, [this] { complete_disable(); });
                    } else {
                        for (auto &[id, row] : job->rows) {
                            row.kind = StartupFailure::WorkerFailed;
                            row.error = 0;
                            startup_failures_[id] = std::move(row);
                        }
                    }
                    return show_startup_review();
                }
                for (auto it = startup_failures_.begin(); it != startup_failures_.end();) {
                    if (it->second.kind == StartupFailure::Disabled) it = startup_failures_.erase(it);
                    else ++it;
                }
                if (choice == Choice::Skip) {
                    for (const auto &id : ids) {
                        skipped_ids_.insert(id);
                        startup_failures_.erase(id);
                    }
                    if (!startup_failures_.empty()) return show_startup_review();
                }
                startup_prompt_->hide();
                restore_focus();
                if (choice == Choice::Retry) request_startup(std::move(ids));
            };
        }
        startup_prompt_->set_title(StartupReview::title(manual_startup_));
        if (startup_prompt_->size() != size) startup_prompt_->resize(size);
        startup_prompt_->set_position({workarea_.x + (workarea_.width - size.width) / 2,
                                       workarea_.y + (workarea_.height - size.height) / 2});
        startup_dialog_->present(startup_failures_, !!disable_job_, manual_startup_);
        if (!startup_prompt_->is_visible()) startup_prompt_->show();
        startup_dialog_->focus_list();
        focus_popup(*startup_prompt_);
    }

    void retry_startup(int error) {
        stop_startup();
        // The empty key represents discovery itself. Retrying it must not
        // implicitly retry other applications already awaiting a decision.
        if (error) {
            if (manual_startup_ || (discover_pending_ && !skipped_ids_.count("")))
                startup_failures_[""] = {StartupFailure::Catalog, {}, error};
            // A failed manual rescan belongs to the selected rows. It never
            // grants a later retry permission to launch unrelated new IDs.
            for (const auto &id : requested_ids_) {
                auto it = startup_failures_.find(id);
                if (it == startup_failures_.end() || attempted_ids_.count(id)) continue;
                it->second.kind = StartupFailure::Catalog;
                it->second.error = error;
            }
        } else {
            discover_pending_ = false;
            startup_failures_.erase("");
        }
        attempted_ids_.clear();
        if (!manual_startup_ && !startup_failures_.empty() && requested_ids_.empty() && startup_retries_ < 2) {
            startup_retry_ = std::chrono::steady_clock::now() + std::chrono::seconds(1 << startup_retries_++);
            panel_.report("Autostart incomplete, retrying…", "Niepełny autostart, ponawiam…");
            return;
        }
        requested_ids_.clear();
        autostarted_ = true;
        if (manual_startup_ && startup_failures_.empty())
            return panel_.report("No pending startup apps", "Brak oczekujących aplikacji autostartu");
        show_startup_review();
    }

    // Yield to input and logout between starts. A rescan always resolves the
    // remaining IDs afresh, never replaying a previously accepted command.
    void arm_startup(int milliseconds) {
        startup_timer_ = app_.set_timeout(milliseconds, [this] { dispatch_startup(); });
    }

    void dispatch_startup() {
        startup_timer_ = 0;
        if (!pending_startup_ || logout_ != Logout::Idle || refresh_pending_) return stop_startup();
        auto &job = *pending_startup_;
        if (job.startup_changed()) return invalidate_catalog();
        while (timeline_.cursor < job.autostart.size()) {
            const auto &entry = job.autostart[timeline_.cursor++];
            const auto &app = entry.app;
            if (started_ids_.count(app.id) || skipped_ids_.count(app.id)) continue;
            if (attempted_ids_.count(app.id)) continue;
            if (app.hidden || entry.skip_reason == "Excluded by OnlyShowIn / NotShowIn") {
                startup_failures_.erase(app.id);
                continue;
            }
            if (!manual_startup_ && !requested_ids_.empty() && !requested_ids_.count(app.id) &&
                !(discover_pending_ && requested_ids_.count("") && !startup_failures_.count(app.id))) continue;
            if (!entry.active()) {
                attempted_ids_.insert(app.id);
                bool missing = entry.skip_reason == "TryExec unavailable" ||
                               (entry.skip_reason == "Invalid or unavailable Exec" && !app.exec.empty());
                startup_failures_[app.id] = {missing ? StartupFailure::Missing : StartupFailure::Invalid, app.name,
                                             0, std::make_shared<XdgRegistry::AutostartEntry>(entry)};
                continue;
            }
            if (manual_startup_) {
                // Discovery (including a catalog retry) never authorizes exec.
                // A selected ID must still describe the command shown to the user.
                auto &row = startup_failures_[app.id];
                const auto *shown = row.reviewed.get();
                bool selected = !app.id.empty() && requested_ids_.count(app.id);
                if (!selected || !shown || !shown->active() || shown->app.exec != app.exec ||
                    shown->app.desktop_file != app.desktop_file || shown->app.path != app.path ||
                    shown->app.name != app.name || shown->app.icon != app.icon ||
                    shown->app.try_exec != app.try_exec || shown->app.terminal != app.terminal ||
                    !(shown->schedule == entry.schedule)) {
                    if (selected) attempted_ids_.insert(app.id);
                    row = {selected ? StartupFailure::Revised : StartupFailure::Deferred, app.name,
                           0, std::make_shared<XdgRegistry::AutostartEntry>(entry)};
                    continue;
                }
            }
            // Delays are minimum offsets, not cumulative sleeps. Keep the
            // original epoch across directory rescans and F8 retries.
            if (int wait = manual_startup_ ? 0 : timeline_.remaining(entry.schedule)) {
                --timeline_.cursor;
                return arm_startup(wait);
            }
            attempted_ids_.insert(app.id);
            launch(app, false);
            auto failed = startup_failures_.find(app.id);
            if (failed != startup_failures_.end())
                failed->second.reviewed = std::make_shared<XdgRegistry::AutostartEntry>(entry);
            return arm_startup(1);
        }
        retry_startup(job.startup_error);
    }

    void start_scan(bool include_menu = true) {
        // The catalog reads getenv() while resolving localized names. Never
        // change the process environment during that snapshot.
        if (session_job_) {
            retry_scan_ |= include_menu;
            return;
        }
        bool startup = startup_due();
        if (startup && !config_.autostart.empty()) include_menu = true;
        scan_ = CatalogScan::start(include_menu, startup);
        retry_scan_ = include_menu && !scan_;
        if (!scan_ && startup) retry_startup(EAGAIN);
        if (scan_) app_.watch_fd(scan_->fd, [this] { complete_scan(); });
    }

    void complete_scan() {
        if (!scan_ || !scan_->done) return;
        if (scan_->result && !scan_->cancelled) {
            close_catalog_watch();
            notify_fd_ = scan_->notify;
            scan_->notify = -1;
            missing_roots_ = std::move(scan_->missing);
            fallback_ticks_ = notify_fd_ < 0 || scan_->partial_watch ? 5 : 0;
            if (notify_fd_ >= 0) {
                app_.watch_fd(notify_fd_, [this] { catalog_events(); });
                // Discard a snapshot invalidated while its tree was being read.
                catalog_events();
            }
        }
        auto job = std::move(scan_);
        app_.unwatch_fd(job->fd);
        poll_session();
        if (job->cancelled) {
            if (logout_ == Logout::Idle) invalidate_catalog();
            else retry_scan_ |= job->include_menu;
            return;
        }
        if (job->include_menu && !job->result) {
            retry_scan_ = true;
            catalog_ready_ = false;
            if (!apps_->empty()) {
                apps_ = std::make_shared<const std::vector<XdgApp>>();
                launcher_.set_apps(apps_);
            }
            refresh_panel();
            if (job->include_autostart && startup_due()) retry_startup(job->menu_error ? job->menu_error : ENOMEM);
            return;
        }
        if (job->result) {
            catalog_ready_ = true;
            apps_ = std::move(job->result);
            launcher_.set_apps(apps_);
            refresh_panel();
            if (logout_ == Logout::Idle) {
                for (const auto &id : recent_launches_) {
                    auto app = std::find_if(apps_->begin(), apps_->end(), [&](const auto &item) { return item.id == id; });
                    if (app != apps_->end()) launch(*app);
                    else panel_.report("Application no longer available", "Aplikacja nie jest już dostępna");
                }
            }
            recent_launches_.clear();
        }
        if (refresh_pending_ || logout_ != Logout::Idle) return;
        if (!menu_ready_) {
            menu_ready_ = true;
            for (const auto &id : early_shortcuts_) launch(id);
            early_shortcuts_.clear();
        }
        if (job->include_autostart) {
            // A failed scan cannot prove that a command isn't masked by XDG.
            if (job->startup_error) return retry_startup(job->startup_error);
            timeline_.restart();
            std::sort(job->autostart.begin(), job->autostart.end(), [](const auto &a, const auto &b) {
                return AutostartTimeline::earlier(a.schedule, a.app.id, b.schedule, b.app.id);
            });
            std::set<std::string> xdg_ids;
            for (const auto &entry : job->autostart) xdg_ids.insert(entry.app.id);
            std::vector<XdgRegistry::AutostartEntry> commands;
            for (const auto &command : config_.autostart) {
                auto app = resolve_command(command);
                if (xdg_ids.insert(app.id).second) commands.emplace_back().app = std::move(app);
            }
            // Legacy commands occupy one ordered block before XDG rank 50.
            // Even a disabled XDG entry wins over a matching command ID.
            auto slot = std::find_if(job->autostart.begin(), job->autostart.end(), [](const auto &entry) {
                return entry.schedule.order >= StartupSchedule{}.order;
            });
            job->autostart.insert(slot, std::make_move_iterator(commands.begin()),
                                 std::make_move_iterator(commands.end()));
            {
                std::set<std::string> current;
                for (const auto &entry : job->autostart) current.insert(entry.app.id);
                for (auto it = startup_failures_.begin(); it != startup_failures_.end();) {
                    if (!it->first.empty() && !current.count(it->first)) it = startup_failures_.erase(it);
                    else ++it;
                }
            }
            pending_startup_ = std::move(job);
            arm_startup(1);
        }
    }

    bool apply_input(const session_settings_t &profile) {
        // Changing the keymap may reset both the repeat switch and XKB timings.
        const char *layout = session_layout(&profile);
        if (backend_.keyboard_layout() != layout && !backend_.set_keyboard_layout(layout)) return false;
        const auto &input = profile.input;
        return backend_.set_input_controls({input.repeat != 0, input.acceleration, 1, input.threshold,
                                            input.delay_ms, session_repeat_interval(input)});
    }

    void close_ready() {
        if (ready_fd_ < 0) return;
        app_.unwatch_fd(ready_fd_);
        close(std::exchange(ready_fd_, -1));
    }

    void close_session_watch() {
        if (session_fd_ < 0) return;
        app_.unwatch_fd(session_fd_);
        close(session_fd_);
        session_fd_ = -1;
    }

    void invalidate_session() {
        stop_startup();
        ++session_generation_;
        refresh_pending_ = true;
        close_session_watch();
        if (session_job_ || session_timer_) return;
        session_timer_ = app_.set_timeout(150, [this] {
            session_timer_ = 0;
            if (!scan_) refresh_session();
        });
    }

    void poll_session() {
        if (!session_job_ && !session_timer_ && (refresh_pending_ || session_ticks_ >= 5)) refresh_session();
    }

    void refresh_session() {
        session_ticks_ = 0;
        auto job = std::make_shared<SessionProfile>(session_generation_);
        job->fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (!start_worker(job)) return;
        session_job_ = std::move(job);
        app_.watch_fd(session_job_->fd, [this] { complete_session(); });
    }

    using Activation = SzpontSession::Activation;

    void open_activation() {
        unsetenv(SzpontSession::activation_env);
        if (system_only_) return;
        auto &a = activation_;
        if (getrandom(&a.session, sizeof(a.session), 0) != sizeof(a.session) || !a.session) return;
        char id[24];
        snprintf(id, sizeof(id), "%lu", (unsigned long)a.session);
        if (setenv(SzpontSession::activation_env, id, 1)) return;
        auto *d = backend_.display();
        activation_atom_ = XInternAtom(d, SzpontSession::activation_atom, False);
        retry_atom_ = XInternAtom(d, SzpontSession::retry_atom, False);
        a.uid = geteuid();
        a.owner = XCreateSimpleWindow(d, backend_.root_window(), 0, 0, 1, 1, 0, 0, 0);
        XSetSelectionOwner(d, activation_atom_, a.owner, CurrentTime);
    }

    void close_activation() {
        if (!activation_.owner) return;
        auto *d = backend_.display();
        if (XGetSelectionOwner(d, activation_atom_) == activation_.owner) {
            XDeleteProperty(d, backend_.root_window(), activation_atom_);
            XDeleteProperty(d, backend_.root_window(), recovery_atom_);
        }
        XDestroyWindow(d, std::exchange(activation_.owner, 0));
    }

    void publish_activation(const SessionProfile &job, Activation result) {
        auto &a = activation_;
        a.parent = job.parent;
        a.attempted = job.version;
        a.result = result;
        if (a.applied()) a.active = job.version;
        a.known = result != Activation::RestoreFailed && active_known_;
        a.values = a.known ? active_ : session_settings_t{};
        if (!++a.sequence) ++a.sequence;
        auto *d = backend_.display();
        if (!a.owner || logout_ != Logout::Idle || XGetSelectionOwner(d, activation_atom_) != a.owner) return;
        XChangeProperty(d, backend_.root_window(), activation_atom_, activation_atom_, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&a), sizeof(a));
        XFlush(d);
    }

    void complete_session() {
        if (!session_job_ || !session_job_->done) return;
        auto job = std::move(session_job_);
        app_.unwatch_fd(job->fd);
        // A watch and the worker can become readable in the same poll turn.
        if (job->generation != session_generation_ || SessionProfile::invalidated(session_fd_) ||
            SessionProfile::invalidated(job->notify)) return invalidate_session();
        close_session_watch();
        session_fd_ = std::exchange(job->notify, -1);
        if (session_fd_ >= 0) app_.watch_fd(session_fd_, [this] {
            if (SessionProfile::invalidated(session_fd_)) invalidate_session();
        });
        refresh_pending_ = job->busy;
        if (refresh_pending_) return;
        // A missing account record is not a committed reset. At login the
        // baseline environment still needs its first X11 activation.
        bool same = activation_.sequence && (activation_.matches(job->parent, job->version) ||
            (!job->parent.filesystem && !activation_.parent.filesystem && !job->account));
        bool retry = std::exchange(retry_sequence_, 0) == activation_.sequence && same && job->account;
        bool rejected = job->rejected || (!job->account && account_active_);
        // Periodic scans must not silently retry a failed transaction or turn
        // a rollback into success just because its values happen to match.
        if (rejected && session_applied_) {
            if (!same || activation_.result != Activation::Rejected) publish_activation(*job, Activation::Rejected);
        } else if (retry || !same || (!rejected && activation_.result == Activation::Rejected) ||
                   (!job->account && activation_.applied() && session_difference(&saved_, &job->settings))) {
            // A notification also accompanies unrelated input and startup
            // changes. Compare committed values, never the overlaid snapshot.
            bool replace = selection_ && session_applied_ && job->account &&
                (retry || (session_difference(&saved_, &job->settings) &
                           (SESSION_LANG | SESSION_LAYOUT | (selection_.zone.empty() ? 0 : SESSION_ZONE))));
            auto effective = replace ? job->settings : selection_.effective(job->settings);
            auto result = apply_session(*job, effective);
            if (selection_ && !session_applied_) {
                close_ready();
                return app_.quit(1);
            }
            if (replace && (result == Activation::Applied || result == Activation::NoDPMS)) selection_ = {};
            publish_activation(*job, result);
        }
        // Only this event-loop callback can acknowledge the initial activation.
        // Release LOCK_SH explicitly: the worker may still own its shared_ptr
        // when the observer tries to take LOCK_EX for the checkpoint.
        if (ready_fd_ >= 0) {
            if (job->directory >= 0) close(std::exchange(job->directory, -1));
            if (logout_ == Logout::Idle && session_applied_ && account_active_ && job->account &&
                !job->rejected && !system_only_ && !selection_ && activation_.applied() &&
                !session_difference(&active_, &job->settings)) {
                desktop_ready_t message{getpid(), geteuid(), job->parent, job->version};
                while (send(ready_fd_, &message, sizeof(message), MSG_DONTWAIT | MSG_NOSIGNAL) < 0 && errno == EINTR) {}
            }
            close_ready();
        }
        job.reset();
        if (!scan_timer_ && (!menu_ready_ || retry_scan_)) start_scan();
    }

    Activation apply_session(const SessionProfile &candidate, const session_settings_t &profile) {
        stop_startup();
        bool input = apply_input(profile);
        bool region = input && !activate_session_settings(&profile);
        using Result = ScreenPower::Result;
        auto power = region ? power_.apply(backend_.display(), profile.dpms_minutes) : Result::Failed;
        if (power == Result::Failed || power == Result::RestoreFailed) {
            // Settings can install the candidate before notifying us. The live
            // server is therefore not a snapshot of our last committed profile.
            bool restored = apply_input(active_);
            if (activate_session_settings(&active_)) restored = false;
            active_known_ = active_known_ && restored && power != Result::RestoreFailed;
            if (!active_known_)
                panel_.report("Cannot restore session settings. Sign in again.",
                              "Nie udało się przywrócić ustawień sesji. Zaloguj się ponownie.");
            else if (!input)
                panel_.report("X11 input failed. Previous session settings restored.",
                              "Błąd wejścia X11. Przywrócono poprzednie ustawienia sesji.");
            else if (!region)
                panel_.report("Region change failed. Previous session settings restored.",
                              "Błąd zmiany regionu. Przywrócono poprzednie ustawienia sesji.");
            else
                panel_.report("X11 power change failed. Previous session settings restored.",
                              "Błąd zasilania ekranu X11. Przywrócono poprzednie ustawienia sesji.");
            return active_known_ ? Activation::Restored : Activation::RestoreFailed;
        }

        bool language_changed = strcmp(active_.lang, profile.lang) != 0;
        saved_ = candidate.settings;
        active_ = profile;
        active_known_ = true;
        session_applied_ = true;
        account_active_ = candidate.account;
        if (set_shell_language(getenv("LANG"))) {
            panel_.translate();
            refresh_shell();
            if (install_prompt_ && install_prompt_->is_visible()) request_installer();
        }
        if (language_changed) invalidate_catalog();
        panel_.update_time();
        if (candidate.rejected)
            panel_.report("Account profile rejected. Using system settings.",
                          "Odrzucono profil konta. Zastosowano ustawienia systemowe.");
        else if (power == Result::Unsupported)
            panel_.report("Screen power control unavailable: X11 lacks DPMS support.",
                          "Brak obsługi DPMS w X11. Sterowanie zasilaniem ekranu niedostępne.");
        if (candidate.rejected) return Activation::Rejected;
        return power == Result::Unsupported ? Activation::NoDPMS : Activation::Applied;
    }

    Size root_size() const {
        XWindowAttributes attr{};
        if (!XGetWindowAttributes(backend_.display(), backend_.root_window(), &attr)) return {0, 0};
        return {attr.width, attr.height};
    }

    static bool same_route(const DisplayMode &a, const DisplayMode &b) {
        return a.topology_id == b.topology_id && a.monitor_id == b.monitor_id &&
               a.output == b.output && a.name == b.name && a.crtc == b.crtc &&
               a.outputs == b.outputs && a.origin == b.origin && a.rotation == b.rotation;
    }

    using Modes = std::vector<DisplayMode>;
    struct DisplayChange {
        DisplayMode previous, target;
        Modes before;
    };

    static Modes active_modes(const Modes &modes) {
        Modes active;
        for (const auto &m : modes) if (m.current) active.push_back(m);
        return active;
    }

    // The connector prefix differs between members of a clone group.
    static bool same_timings(const DisplayMode &a, const DisplayMode &b) {
        return !a.key.compare(a.name.size(), std::string::npos, b.key, b.name.size(), std::string::npos);
    }

    static const DisplayMode *resolve(const Modes &modes, const DisplayMode &wanted) {
        for (const auto &m : modes)
            if (same_route(m, wanted) && m.key == wanted.key) return &m;
        return nullptr;
    }

    // A resize may regenerate XIDs. Match timings and routing instead, including
    // every clone and every CRTC that was supposed to stay untouched.
    bool applied(const std::vector<DisplayMode> &before, const DisplayMode &target,
                 const std::vector<DisplayMode> &after) const {
        if (after.empty() || root_size() != target.framebuffer) return false;
        size_t count = 0;
        bool selected = false;
        for (const auto &old : before) {
            if (!old.current) continue;
            ++count;
            auto now = std::find_if(after.begin(), after.end(), [&](const auto &m) {
                return m.current && same_route(old, m);
            });
            if (now == after.end() || now->framebuffer != target.framebuffer) return false;
            if (old.crtc != target.crtc) {
                if (now->key != old.key) return false;
            } else {
                if (!same_timings(*now, target)) return false;
                if (same_route(*now, target)) selected = true;
            }
        }
        return selected && count == size_t(std::count_if(after.begin(), after.end(), [](const auto &m) { return m.current; }));
    }

    // Close the gap between comparing the active routes and the backend's
    // modeset. Its own server ungrab ends exclusion, so always verify anew.
    struct DisplayGuard {
        Display *display;
        explicit DisplayGuard(Display *d) : display(d) { XGrabServer(display); }
        ~DisplayGuard() { XUngrabServer(display); XFlush(display); }
    };

    bool restore_display(const DisplayChange &change) {
        const auto &[previous, target, before] = change;
        DisplayGuard guard(backend_.display());
        auto modes = backend_.display_modes();
        // A rejected request may already have been undone by the backend.
        if (applied(before, previous, modes)) return true;
        if (applied(before, target, modes) && resolve(modes, previous)) {
            backend_.restore_mode(previous);
            return applied(before, previous, backend_.display_modes());
        }

        // Another route changed or a clone disappeared. Never force the old
        // root size here. Only touch a surviving group still showing our mode.
        const DisplayMode *undo = nullptr;
        for (const auto &peer : modes) {
            if (!peer.current || peer.crtc != target.crtc) continue;
            auto old = std::find_if(before.begin(), before.end(), [&](const auto &m) {
                return m.crtc == peer.crtc && m.name == peer.name && m.monitor_id == peer.monitor_id &&
                       m.origin == peer.origin && m.rotation == peer.rotation;
            });
            if (old == before.end() || !same_timings(peer, target)) return false;
            auto candidate = std::find_if(modes.begin(), modes.end(), [&](const auto &m) {
                return same_route(m, peer) && m.key == old->key;
            });
            if (candidate == modes.end() || (undo && undo->mode != candidate->mode)) return false;
            undo = &*candidate;
        }
        if (!undo) return false;
        DisplayMode ignored;
        if (!undo->current && !backend_.change_mode(*undo, ignored)) return false;
        auto after = backend_.display_modes();
        return applied(modes, *undo, after) && applied(before, previous, after);
    }

    static std::string topology(const std::vector<DisplayMode> &modes) {
        return modes.empty() ? std::string{} : modes.front().topology_id;
    }

    static bool same_snapshot(const Modes &now, const Modes &expected) {
        // Losing a rollback mode matters even if the active CRTC hasn't changed.
        return !now.empty() && std::equal(now.begin(), now.end(), expected.begin(), expected.end(),
            [](const auto &a, const auto &b) {
                return same_route(a, b) && a.mode == b.mode && a.config_time == b.config_time &&
                       a.key == b.key && a.current == b.current && a.framebuffer == b.framebuffer;
            });
    }

    bool snapshot_valid(const Modes &expected) const {
        return same_snapshot(backend_.display_modes(), expected);
    }

    void retry_profile() {
        if (profile_retries_ >= 3) return;
        ++profile_retries_;
        settling_ = true;
    }

    void recover_screen() {
        // Keep the consumed topology: notifications from rescue must not
        // start the same failed transaction again.
        settling_ = false;
        recovery_.pending = true;
        backend_.recover_display(recovery_);
        fputs("[szpontdesktop] Display rollback incomplete; checked for a working screen\n", stderr);
    }

    void load_display(Modes modes) {
        // Keep Xorg's working modes across hotplug, without blocking emergency
        // output recovery, geometry updates or explicit Settings previews.
        if (safe_display_ || trial_owner_ || logout_ != Logout::Idle) return;
        auto observed = topology(modes);
        auto now = std::chrono::steady_clock::now();
        // Only a different layout renews the budget. While settling, require
        // two matching observations including mode availability and timestamps.
        if (observed != topology_) {
            topology_ = std::move(observed);
            settling_ = !topology_.empty();
            profile_retries_ = 0;
            settling_modes_.clear();
        }
        if (!settling_) return;
        if (!same_snapshot(modes, settling_modes_)) {
            settling_modes_ = std::move(modes);
            settle_at_ = now + std::chrono::milliseconds(400 + 100 * profile_retries_);
            return;
        }
        if (now < settle_at_) return;
        settling_ = false;
        settling_modes_.clear();
        auto profile = std::make_unique<DisplayProfile>();
        auto captured = profile->capture();
        if (captured != DisplayReply::Kept) {
            if (captured != DisplayReply::SaveFailed) retry_profile();
            return;
        }
        if (!snapshot_valid(modes) || !profile->migrate(modes, [&] { return snapshot_valid(modes); }))
            return retry_profile();
        if (reviewed_.count(profile->revision(topology_))) return;
        auto result = apply_display(*profile, std::move(modes));
        if (result == LayoutResult::Unstable && profile_retries_ < 3) return retry_profile();
        if (result != LayoutResult::Applied) review_display(std::move(profile), false);
    }

    enum class LayoutResult { Applied, Unstable, Rejected };

    LayoutResult apply_display(DisplayProfile &profile, Modes modes) {
        // Freeze preferences before the first write. The preferred key may
        // belong to a different member of the same clone group.
        auto initial = active_modes(modes);
        std::vector<DisplayChange> plan;
        for (const auto &output : initial) {
            if (output.outputs.empty() || output.output != output.outputs.front()) continue;
            std::string missing;
            auto target = profile.preferred(modes, output, &missing);
            if (!missing.empty()) return LayoutResult::Rejected;
            if (!target || target->current) continue;
            auto old = std::find_if(initial.begin(), initial.end(), [&](const auto &m) {
                return same_route(m, *target);
            });
            if (old == initial.end()) return LayoutResult::Unstable;
            plan.push_back({*old, *target, {}});
        }

        return apply_plan(profile, modes, plan);
    }

    LayoutResult apply_plan(DisplayProfile &profile, Modes &modes, std::vector<DisplayChange> &plan) {
        if (plan.empty()) return LayoutResult::Applied;
        auto initial = active_modes(modes);
        size_t attempted = 0;
        bool retry = false;
        for (auto &step : plan) {
            // Framebuffer extents, mode XIDs and config timestamps depend on
            // earlier steps. Rebind only the planned route and exact timings.
            auto target = resolve(modes, step.target);
            auto old = resolve(modes, step.previous);
            if (!target || !old || !old->current || target->current) {
                retry = true;
                break;
            }
            step.before = active_modes(modes);
            step.target = *target;
            step.previous = *old;
            if (!profile.unchanged()) {
                retry = true;
                break;
            }
            bool changed;
            {
                DisplayGuard guard(backend_.display());
                auto fresh = backend_.display_modes();
                if (!same_snapshot(fresh, modes)) {
                    // Retry timestamp churn, but respect a client's new mode.
                    retry = fresh.empty() || applied(modes, *old, fresh);
                    break;
                }
                DisplayMode previous;
                changed = backend_.change_mode(step.target, previous);
                // The backend records the prior mode immediately before its
                // first write, even when a subsequent resize fails.
                if (previous.current) {
                    step.previous = std::move(previous);
                    ++attempted;
                }
            }
            auto after = backend_.display_modes();
            bool current = profile.unchanged();
            bool verified = applied(modes, step.target, after) &&
                std::all_of(initial.begin(), initial.end(), [&](const auto &m) { return resolve(after, m); });
            if (!changed || !verified || !current) {
                retry = !current || after.empty();
                break;
            }
            modes = std::move(after);
            if (attempted == plan.size()) return LayoutResult::Applied;
        }
        bool restored = true;
        while (attempted) {
            if (!restore_display(plan[--attempted])) restored = false;
        }
        if (!restored) {
            recover_screen();
            return LayoutResult::Rejected;
        }
        return retry ? LayoutResult::Unstable : LayoutResult::Rejected;
    }

    bool same_active(const Modes &fresh) const {
        // A rescan can add timings or regenerate mode IDs. Only retry may
        // use that new inventory; permanent consent pins the entire snapshot.
        auto active = active_modes(rejected_snapshot_);
        return !active.empty() && applied(active, active.front(), fresh);
    }

    void close_display_review() {
        if (!display_prompt_ || !display_prompt_->is_visible()) return;
        auto *handle = static_cast<X11WindowData *>(display_prompt_->backend_handle());
        Window_X11 focus{};
        int revert{};
        XGetInputFocus(backend_.display(), &focus, &revert);
        bool focused = handle && focus == handle->x_win;
        display_prompt_->hide();
        rejected_profile_.reset();
        rejected_snapshot_.clear();
        if (focused) restore_focus();
    }

    void stale_review() {
        close_display_review();
        panel_.report("Displays or profile changed. Review cancelled.", "Zmieniono ekrany lub profil. Anulowano decyzję.");
    }

    void layout_display_review() {
        // Center on a live output, not in a gap between monitors.
        auto active = active_modes(rejected_snapshot_);
        if (active.empty()) return;
        const auto &m = active.front();
        bool sideways = m.rotation & (RR_Rotate_90 | RR_Rotate_270);
        int w = sideways ? m.height : m.width;
        int h = sideways ? m.width : m.height;
        Size size{std::min(w, ui_px(680)), std::min(h, ui_px(340))};
        display_prompt_->set_title(shell_text("Display recovery", "Odzyskiwanie ustawień ekranu"));
        if (display_prompt_->size() != size) display_prompt_->resize(size);
        display_prompt_->set_position({m.origin.x + (w - size.width) / 2, m.origin.y + (h - size.height) / 2});
    }

    static std::string describe_mode(const DisplayMode &m) {
        std::string label = m.name + "  " + std::to_string(m.width) + "×" + std::to_string(m.height);
        if (m.millihertz > 0) {
            char hz[40];
            snprintf(hz, sizeof(hz), "  %d.%03d Hz", m.millihertz / 1000, m.millihertz % 1000);
            label += hz;
        }
        return label;
    }

    void review_display(std::unique_ptr<DisplayProfile> profile, bool retried) {
        auto fresh = backend_.display_modes();
        auto active = active_modes(fresh);
        if (active.empty() || topology(fresh) != topology_ || !profile->unchanged() ||
            root_size() != active.front().framebuffer) return stale_review();
        std::vector<ListEntry> rows;
        for (const auto &m : active) {
            std::string missing, detail;
            auto wanted = profile->preferred(fresh, m, &missing);
            if (!missing.empty()) detail = shell_text("Unavailable: ", "Niedostępny: ") + missing;
            else if (wanted && !wanted->current) detail = shell_text("Rejected: ", "Odrzucony: ") + describe_mode(*wanted);
            rows.push_back({shell_text("Active: ", "Aktywny: ") + describe_mode(m) + "  (" +
                            std::to_string(m.origin.x) + ", " + std::to_string(m.origin.y) + ")", detail, {}});
        }
        reviewed_.insert(profile->revision(topology_));
        rejected_profile_ = std::move(profile);
        rejected_snapshot_ = std::move(fresh);
        if (!display_prompt_) {
            display_prompt_ = std::make_unique<SzpontUI::Window>(Size{1, 1}, "Display recovery");
            display_prompt_->set_visible(false);
            display_prompt_->set_override_redirect(true);
            display_review_ = std::make_shared<DisplayReview>();
            display_prompt_->set_root_widget(display_review_);
            display_prompt_->set_close_guard([this] { close_display_review(); return false; });
            display_review_->choose = [this](DisplayReview::Choice choice) { decide_display(choice); };
        }
        layout_display_review();
        display_review_->present(std::move(rows), retried);
        if (!display_prompt_->is_visible()) display_prompt_->show();
        display_review_->focus_default();
        focus_popup(*display_prompt_);
    }

    void decide_display(DisplayReview::Choice choice) {
        if (!rejected_profile_ || trial_owner_ || logout_ != Logout::Idle) return;
        if (choice == DisplayReview::Choice::Session) return close_display_review();
        if (choice == DisplayReview::Choice::Retry) {
            auto fresh = backend_.display_modes();
            if (!same_active(fresh) || !rejected_profile_->unchanged()) return stale_review();
            auto profile = std::move(rejected_profile_);
            auto result = apply_display(*profile, std::move(fresh));
            refresh_geometry();
            if (result != LayoutResult::Applied) return review_display(std::move(profile), true);
            close_display_review();
            return panel_.report("Saved display modes applied", "Zastosowano zapisane tryby ekranów");
        }
        DisplayReply result = DisplayReply::Rejected;
        {
            DisplayGuard guard(backend_.display());
            auto valid = [this] { return snapshot_valid(rejected_snapshot_) && same_active(rejected_snapshot_); };
            if (valid()) result = rejected_profile_->commit_layout(rejected_snapshot_, valid);
        }
        if (result == DisplayReply::Rejected || result == DisplayReply::ProfileConflict) return stale_review();
        close_display_review();
        if (result == DisplayReply::Kept)
            panel_.report("Active modes saved for future logins", "Zapisano aktywne tryby na kolejne logowania");
        else if (result == DisplayReply::SaveFailed)
            panel_.report("Could not save display modes", "Nie udało się zapisać trybów ekranów");
        else panel_.report("Display profile save unconfirmed", "Nie potwierdzono zapisu profilu ekranów");
    }

    void display_changed() {
        display_ticks_ = 0;
        if (trial_owner_ && !trial_valid()) end_trial(false);
        // Finish any preview (including its rollback) before selecting a
        // temporary route. Recovery never participates in profile commits.
        bool recovered = false;
        if (!trial_owner_ && logout_ == Logout::Idle) {
            std::vector<DisplayMode> modes;
            recovered = backend_.recover_display(recovery_, &modes);
            publish_recovery(modes);
            if (rejected_profile_ && (!same_active(modes) || !rejected_profile_->unchanged())) stale_review();
            if (recovery_.snapshot_valid && !recovery_.pending) load_display(std::move(modes));
            else settling_modes_.clear();
        }
        refresh_geometry(recovered);
    }

    void refresh_geometry(bool force = false) {
        // A single transaction can queue multiple intermediate root sizes.
        Size actual = root_size();
        if (actual.width <= 0 || actual.height <= 0 || (!force && actual == size_)) return;
        size_ = actual;
        apply_appearance();
    }

    void reply(Window_X11 owner, unsigned serial, DisplayReply result) {
        XEvent ev{};
        ev.xclient.type = ClientMessage;
        ev.xclient.window = owner;
        ev.xclient.message_type = display_atom_;
        ev.xclient.format = 32;
        ev.xclient.data.l[0] = serial;
        ev.xclient.data.l[1] = static_cast<long>(result);
        XSendEvent(backend_.display(), owner, False, NoEventMask, &ev);
        XFlush(backend_.display());
    }

    ClientWindow *display_owner(Window_X11 owner) const {
        for (const auto &client : wm_.clients()) {
            if (client->client != owner || client->app_id != "szpontsettings" || client->minimized) continue;
            XWindowAttributes attr{};
            if (XGetWindowAttributes(backend_.display(), owner, &attr) && attr.map_state == IsViewable)
                return client.get();
        }
        return nullptr;
    }

    void publish_recovery(const Modes &modes) {
        if (!activation_.owner || logout_ != Logout::Idle) return;
        auto layout = DisplayRecoveryStatus::fingerprint(modes);
        bool busy = trial_owner_ || recovery_.pending;
        auto &s = recovery_status_;
        if (s.sequence && s.layout == layout && s.safe == safe_display_ && s.busy == busy) return;
        auto *d = backend_.display();
        if (XGetSelectionOwner(d, activation_atom_) != activation_.owner) return;
        s.uid = activation_.uid;
        s.owner = activation_.owner;
        s.session = activation_.session;
        s.layout = layout;
        s.safe = safe_display_;
        s.busy = busy;
        if (!++s.sequence) ++s.sequence;
        XChangeProperty(d, backend_.root_window(), recovery_atom_, recovery_atom_, 8, PropModeReplace,
                        reinterpret_cast<const unsigned char *>(&s), sizeof(s));
        XFlush(d);
    }

    DisplayReply repair_layout(DisplayProfile &profile, const Modes &modes, const std::function<bool()> &valid) {
        if (!valid()) return DisplayReply::Rejected;
        auto result = profile.commit_layout(modes, valid);
        if (result != DisplayReply::Kept) return result;
        if (!valid()) return DisplayReply::Rejected;
        if (!profile.unchanged()) return DisplayReply::ProfileConflict;
        topology_ = topology(modes);
        safe_display_ = false;
        return DisplayReply::Kept;
    }

    void confirm_layout(const XClientMessageEvent &msg) {
        Window_X11 owner = uint32_t(msg.data.l[0]);
        unsigned serial = uint32_t(msg.data.l[1]);
        if (!serial || !display_owner(owner) || (owner == trial_owner_ && serial == trial_serial_)) return;
        auto modes = backend_.display_modes();
        auto &s = recovery_status_;
        auto result = [&]() -> DisplayReply {
            if (!safe_display_ || trial_owner_ || recovery_.pending || logout_ != Logout::Idle ||
                !s.safe || s.busy || !s.layout || s.layout != DisplayRecoveryStatus::fingerprint(modes) ||
                uint32_t(msg.data.l[2]) != s.sequence || uint32_t(msg.data.l[3]) != uint32_t(s.session) ||
                uint32_t(msg.data.l[4]) != uint32_t(s.session >> 32)) return DisplayReply::Rejected;
            LayoutApproval request{};
            if (!DisplayRecoveryStatus::read(backend_.display(), owner, confirm_atom_, request) ||
                request.serial != serial || memcmp(&request.reviewed, &s, sizeof(s))) return DisplayReply::Rejected;
            DisplayProfile profile;
            auto captured = profile.capture();
            if (captured != DisplayReply::Kept) return captured;
            if (!session_same_object(&profile.directory(), &request.directory) ||
                !session_same_version(&profile.version(), &request.profile)) return DisplayReply::ProfileConflict;
            auto active = active_modes(modes);
            if (active.empty()) return DisplayReply::Rejected;
            auto valid = [&] {
                LayoutApproval live{};
                return safe_display_ && logout_ == Logout::Idle && !trial_owner_ && s.current(backend_) &&
                       snapshot_valid(modes) && root_size() == active.front().framebuffer && display_owner(owner) &&
                       DisplayRecoveryStatus::read(backend_.display(), owner, confirm_atom_, live) &&
                       !memcmp(&request, &live, sizeof(live));
            };
            return repair_layout(profile, modes, valid);
        }();
        publish_recovery(backend_.display_modes());
        if (display_owner(owner)) reply(owner, serial, result);
    }

    void display_request(const XClientMessageEvent &msg) {
        const auto *data = msg.data.l;
        Window_X11 owner = uint32_t(data[0]);
        unsigned serial = data[1];
        if (!data[2]) {
            if (owner && owner == trial_owner_ && serial == trial_serial_) end_trial(data[3] == 1 && !data[4]);
            return;
        }
        auto *client = display_owner(owner);
        if (!client) return;
        if (owner == trial_owner_ && serial == trial_serial_) return;
        if (trial_owner_ || logout_ != Logout::Idle || !serial) return reply(owner, serial, DisplayReply::Rejected);
        auto modes = backend_.display_modes();
        Modes targets;
        bool group = uint32_t(data[2]) == DisplayGroupRequest::marker;
        if (group) {
            DisplayGroupRequest request{};
            auto atom = XInternAtom(backend_.display(), DisplayGroupRequest::property, False);
            if (!DisplayRecoveryStatus::read(backend_.display(), owner, atom, request) || request.serial != serial ||
                !request.count || request.count > std::size(request.selections) || !request.fingerprint ||
                request.fingerprint != DisplayRecoveryStatus::fingerprint(modes)) return reply(owner, serial, DisplayReply::Rejected);
            for (unsigned i = 0; i < request.count; ++i) {
                const auto &item = request.selections[i];
                auto target = std::find_if(modes.begin(), modes.end(), [&](const auto &m) {
                    return m.output == item.output && m.mode == item.mode;
                });
                if (target == modes.end() || std::any_of(targets.begin(), targets.end(), [&](const auto &m) {
                    return m.crtc == target->crtc;
                })) return reply(owner, serial, DisplayReply::Rejected);
                targets.push_back(*target);
            }
        } else for (auto &m : modes) {
            if (m.output == uint32_t(data[2]) && m.mode == uint32_t(data[3]) &&
                m.config_time == uint32_t(data[4])) targets.push_back(m);
        }
        if (targets.empty()) return reply(owner, serial, DisplayReply::Rejected);
        auto profile = std::make_unique<DisplayProfile>();
        auto captured = profile->capture();
        if (captured != DisplayReply::Kept) return reply(owner, serial, captured);
        if (!profile->unchanged() || !display_owner(owner) || !snapshot_valid(modes))
            return reply(owner, serial, DisplayReply::Rejected);
        std::vector<DisplayChange> plan;
        for (auto &target : targets) {
            auto old = std::find_if(modes.begin(), modes.end(), [&](auto &m) { return m.current && same_route(m, target); });
            if (old == modes.end()) return reply(owner, serial, DisplayReply::Rejected);
            if (!target.current) plan.push_back({*old, target, {}});
        }
        close_display_review();
        if (apply_plan(*profile, modes, plan) != LayoutResult::Applied) {
            refresh_geometry();
            return reply(owner, serial, DisplayReply::Rejected);
        }
        trial_changes_ = std::move(plan);
        trial_targets_ = std::move(targets);
        trial_group_ = group;
        trial_profile_ = std::move(profile);
        trial_owner_ = owner;
        trial_serial_ = serial;
        trial_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
        trial_timer_ = app_.set_timeout(15000, [this, owner, serial] {
            if (trial_owner_ == owner && trial_serial_ == serial) end_trial(false);
        });
        trial_modes_ = std::move(modes);
        trial_size_ = active_modes(trial_modes_).front().framebuffer;
        if (!trial_valid() || !trial_profile_->unchanged()) return end_trial(false);
        settling_modes_.clear();
        refresh_geometry();
        wm_.activate_window(client);
        publish_recovery(trial_modes_);
        reply(owner, serial, DisplayReply::Preview);
    }

    bool trial_valid() const {
        if (!trial_owner_ || logout_ != Logout::Idle || std::chrono::steady_clock::now() >= trial_until_) return false;
        return snapshot_valid(trial_modes_) && root_size() == trial_size_ && display_owner(trial_owner_) &&
            std::chrono::steady_clock::now() < trial_until_;
    }

    void end_trial(bool keep) {
        if (!trial_owner_) return;
        app_.cancel_timer(trial_timer_);
        DisplayReply result = DisplayReply::Reverted;
        if (keep) {
            auto valid = [this] { return trial_valid(); };
            if (!valid()) result = DisplayReply::Rejected;
            else if (safe_display_ && !trial_group_) {
                // Replace stale routes for this topology together. Other docks
                // retain their profiles; only a durable save ends safe mode.
                result = repair_layout(*trial_profile_, trial_modes_, valid);
            } else result = trial_profile_->commit_group(trial_targets_, trial_modes_, valid);
        }
        bool restored = true;
        if (result != DisplayReply::Kept) for (auto it = trial_changes_.rbegin(); it != trial_changes_.rend(); ++it)
            if (!restore_display(*it)) restored = false;
        if (!restored) {
            recover_screen();
            if (result == DisplayReply::Reverted || result == DisplayReply::Rejected || result == DisplayReply::SaveFailed)
                result = DisplayReply::RestoreFailed;
            panel_.report("Previous display mode unavailable",
                          "Poprzedni tryb ekranu jest niedostępny");
        }
        refresh_geometry();
        auto owner = std::exchange(trial_owner_, None);
        publish_recovery(backend_.display_modes());
        reply(owner, trial_serial_, result);
        trial_profile_.reset();
        trial_changes_.clear();
        trial_targets_.clear();
        trial_modes_.clear();
    }

    void apply_appearance() {
        // Inotify can observe rename before the worker confirms durability.
        if (pending_startup_ && (config_.autostart != base_.autostart || config_.terminal != base_.terminal))
            stop_startup();
        auto confirmed = std::move(config_.pinned_apps);
        config_ = base_;
        config_.apply(ThemeManager::instance().appearance(), explicit_alignment_);
        if (pins_pending_) config_.pinned_apps = std::move(confirmed);
        int panel_height = std::min(ui_px(std::max(34, config_.panel_height)),
                                    std::max(ui_px(34), size_.height / 5));
        int bottom_reserved = panel_height + ui_px(10) + ui_px(6);
        workarea_ = {0, 0, size_.width, std::max(ui_px(120), size_.height - bottom_reserved)};
        panel_height_ = panel_height;
        wallpaper_.apply(size_, config_.wallpaper);
        wm_.update_layout(size_, workarea_, config_);
        refresh_shell();
    }

    void refresh_shell() {
        refresh_panel();
        if (rejected_profile_) layout_display_review();
        if (startup_prompt_ && startup_prompt_->is_visible()) show_startup_review();
        if (picker_ && picker_->is_visible()) layout_picker();
        if (collection_ && collection_->is_visible()) collection_->present(workarea_);
        if (launcher_.is_visible()) launcher_.open(workarea_, panel_.launcher_anchor_x());
        if (session_.is_visible()) session_.open(workarea_, panel_.panel_right_x());
        if (remaining_.is_visible()) remaining_.present(workarea_, false);
        if (save_decision()) show_save_dialog(false);
        if (logout_ == Logout::PlacementDecision) show_placement_dialog(false);
    }

    void refresh_panel() {
        panel_.refresh(size_, config_, apps_, catalog_ready_);
    }

    void report_stale_result() {
        panel_.report("File or folder changed or unavailable. Search again.",
                      "Plik lub folder zmieniony albo niedostępny. Wyszukaj ponownie.");
    }

    void toggle_launcher() {
        if (logout_ != Logout::Idle) return show_remaining(true);
        session_.dismiss();
        panel_.set_session_active(false);
        if (launcher_.is_visible()) {
            launcher_.dismiss();
            panel_.set_launcher_active(false);
            restore_focus();
        } else {
            launcher_.open(workarea_, panel_.launcher_anchor_x());
            panel_.set_launcher_active(true);
        }
    }

    void restore_focus() {
        if (picker_ && picker_->is_visible()) return focus_popup(*picker_);
        wm_.activate_window(wm_.focused_client());
    }

    bool picker_focused() const {
        auto *handle = static_cast<X11WindowData *>(picker_->backend_handle());
        Window_X11 focus{};
        int revert{};
        XGetInputFocus(backend_.display(), &focus, &revert);
        return handle && focus == handle->x_win;
    }

    void layout_picker() {
        if (export_image_) picker_->set_title(std::string(shell_text("Save PNG", "Zapisz PNG")) +
                                              " · " + std::to_string(export_bytes_) + " B");
        else if (export_bytes_) picker_->set_title(std::string(shell_text("Save as document", "Zapisz jako dokument")) +
                                              " · " + std::to_string(export_bytes_) + " B · UTF-8");
        else picker_->set_title(shell_text("Open document", "Otwórz dokument"));
        Size size{std::min(workarea_.width, ui_px(720)), std::min(workarea_.height, ui_px(552))};
        if (picker_->size() != size) picker_->resize(size);
        picker_->set_position({workarea_.x + (workarea_.width - size.width) / 2,
                               workarea_.y + (workarea_.height - size.height) / 2});
    }

    bool publication_session_current() {
        const char *home = getenv("HOME");
        if (!publication_invalid_ && geteuid() == publication_uid_ && getsid(0) == publication_sid_ &&
            publication_home_ == (home ? home : "")) return true;
        publication_invalid_ = true;
        if (export_job_ && export_job_->running) export_job_->cancel = true;
        else export_job_.reset();
        session_.clear_publications();
        panel_.report("Session changed. Sign in again.", "Sesja zmieniona. Zaloguj się ponownie.");
        return false;
    }

    void recover_export() {
        if (export_job_ || !publication_session_current()) return;
        export_job_ = ClipboardDocumentExport::recover(retry_recovery_);
        if (retry_recovery_) return panel_.report("Cannot read clipboard save journal", "Nie można odczytać dziennika zapisu schowka");
        if (!export_job_) return;
        export_serial_ = export_job_->id;
        export_status();
        panel_.report("Recovered clipboard save — review in Session", "Odzyskano zapis schowka — sprawdź w menu Sesja");
    }

    void discard_export() {
        if (!publication_session_current() || !export_job_) return;
        if (!export_job_->discard()) {
            if (logout_ != Logout::Idle) cancel_logout();
            return panel_.report("Cannot remove recovery copy", "Nie można usunąć kopii odzyskiwania");
        }
        export_job_.reset();
        session_.document_status({}, {});
    }

    void save_clipboard_document(std::string text, size_t image_id = 0, size_t retry_id = 0) {
        panel_.set_session_active(false);
        if (logout_ != Logout::Idle || !publication_session_current()) return;
        if (retry_id ? (!export_job_ || export_job_->id != retry_id || export_job_->running) : bool(export_job_)) return;
        if (picker_ && picker_->is_visible()) return focus_popup(*picker_);
        auto *image = clipboard_.image(image_id);
        if (image_id && !image) return;
        export_image_ = retry_id ? export_job_->png : image_id != 0;
        export_bytes_ = retry_id ? export_job_->bytes.size() : image ? image->png.size() : text.size();
        picker_ = std::make_shared<FilePicker>(export_image_ ? shell_text("Save PNG", "Zapisz PNG") :
            shell_text("Save as document", "Zapisz jako dokument"), true,
            export_image_ ? shell_text("Clipboard.png", "Schowek.png") : shell_text("Clipboard.txt", "Schowek.txt"));
        picker_->set_override_redirect(true);
        picker_->set_save_extension(export_image_ ? ".png" : ".txt");
        picker_->set_save_requirements({export_bytes_});
        picker_->on_close.connect([this] {
            if (picker_focused()) wm_.activate_window(wm_.focused_client());
        });
        // Signal copies callbacks during emission. Move the bytes only once,
        // leaving the picker with no clipboard data after approval.
        auto snapshot = std::make_shared<std::string>(std::move(text));
        picker_->on_save().connect([this, snapshot, image_id, retry_id](const FilePicker::SaveTarget &target) {
            if (logout_ != Logout::Idle || !publication_session_current()) return;
            if (retry_id) {
                if (!export_job_ || export_job_->id != retry_id || export_job_->running) return;
                if (export_job_->committed && target.path == export_job_->target.path)
                    return panel_.report("Already published — retry sync", "Już zapisano — ponów synchronizację");
                export_job_->target = target;
                export_job_->committed = false;
                export_job_->journal.durable = false;
                export_job_->result = ClipboardDocumentExport::Result::Failed;
                return start_export();
            }
            if (export_job_ || (!image_id && snapshot->empty())) return;
            // The picker holds only a session ID. Clearing history or evicting
            // the image while it is open invalidates the pending operation.
            if (image_id) {
                auto *current = clipboard_.image(image_id);
                if (!current || !clipboard_.collecting())
                    return panel_.report("Clipboard image expired", "Obraz zniknął ze schowka");
                *snapshot = current->png;
            }
            export_job_ = std::make_unique<ClipboardDocumentExport>(++export_serial_, std::move(*snapshot), image_id != 0);
            export_job_->target = target;
            start_export();
        });
        layout_picker();
        picker_->show();
        focus_popup(*picker_);
    }

    void export_status(SessionMenu::Publication published = {}) {
        auto &job = *export_job_;
        std::string detail = std::string(job.png ? "PNG" : "UTF-8") + " · " + std::to_string(job.bytes.size()) +
                             " B · " + job.target.path;
        if (!job.running) {
            using Result = ClipboardDocumentExport::Result;
            if (job.recovered) detail.insert(0, shell_text("Recovered · ", "Odzyskano · "));
            if (!job.journal.durable)
                detail.insert(0, shell_text("In memory only · ", "Tylko w pamięci · "));
            else if (job.result == Result::JournalFailed)
                detail.insert(0, shell_text("Journal error · ", "Błąd dziennika · "));
            if (job.result == Result::NoSpace) detail.insert(0, shell_text("Disk full · ", "Brak miejsca · "));
            if (job.result == Result::Denied) detail.insert(0, shell_text("Access denied · ", "Odmowa dostępu · "));
            if (job.result == Result::Conflict) detail.insert(0, shell_text("Changed · ", "Cel zmieniony · "));
        }
        session_.document_status({job.id, std::move(detail), job.running,
            !job.running && job.result == ClipboardDocumentExport::Result::Conflict,
            !job.running && job.committed}, std::move(published));
    }

    void start_export() {
        if (!publication_session_current()) {
            if (logout_ != Logout::Idle) cancel_logout();
            return;
        }
        if (!export_job_ || export_job_->running ||
            export_job_->result == ClipboardDocumentExport::Result::Conflict) return;
        bool started = export_job_->start();
        export_status();
        if (started) export_timer_ = app_.set_interval(40, [this] { poll_clipboard_document(); });
        else {
            if (logout_ != Logout::Idle) return review_export();
            panel_.report("Cannot start save — retry in Session", "Nie można rozpocząć zapisu — ponów w menu Sesja");
        }
    }

    void poll_clipboard_document() {
        if (!export_job_ || !export_job_->running || !export_job_->done) return;
        app_.cancel_timer(export_timer_);
        export_timer_ = 0;
        auto *job = export_job_.get();
        pthread_join(job->thread, nullptr);
        job->running = false;
        using Result = ClipboardDocumentExport::Result;
        if (!publication_session_current()) {
            if (logout_ != Logout::Idle) cancel_logout();
            return;
        }
        SessionMenu::Publication published{};
        if (job->committed)
            published = {{job->target.path, job->published, job->parent}, job->png, job->result == Result::Unsynced};
        auto result = job->result;
        bool png = job->png;
        if (result == Result::Saved) {
            export_job_.reset();
            session_.document_status({}, std::move(published));
        } else export_status(std::move(published));
        if (logout_ != Logout::Idle) {
            if (export_job_) return review_export();
            wait_for_clients();
            return schedule_review();
        }
        switch (result) {
        case Result::Saved:
            if (png) return panel_.report("PNG saved — open from Session", "Zapisano PNG — otwórz z menu Sesja");
            return panel_.report("Document saved — open from Session", "Zapisano dokument — otwórz z menu Sesja");
        case Result::Unsynced:
            if (png) return panel_.report("PNG published; sync unconfirmed", "Zapisano PNG bez potwierdzenia synchronizacji");
            return panel_.report("Document published; sync unconfirmed", "Zapisano dokument bez potwierdzenia synchronizacji");
        case Result::Cancelled: return panel_.report("Save stopped — copy kept in Session", "Zapis przerwany — kopia w menu Sesja");
        case Result::Conflict: return panel_.report("Destination changed; save again", "Cel zmieniony — zapisz ponownie");
        case Result::NoSpace: return panel_.report("Document not saved: disk full", "Nie zapisano dokumentu: brak miejsca");
        case Result::JournalFailed:
            if (job->committed) return panel_.report("Published — retry journal cleanup", "Zapisano — ponów usuwanie dziennika");
            return panel_.report("Save journal unavailable — check HOME and disk space",
                                 "Dziennik niedostępny — sprawdź HOME i miejsce na dysku");
        case Result::Denied: return panel_.report("Document not saved: access denied", "Nie zapisano dokumentu: odmowa dostępu");
        case Result::CleanupFailed: return panel_.report("Check temporary file in destination", "Sprawdź plik tymczasowy w katalogu docelowym");
        case Result::Failed: return panel_.report("Document save failed", "Błąd zapisu dokumentu");
        }
    }

    void pick_documents() {
        if (logout_ != Logout::Idle) return show_remaining(true);
        launcher_.dismiss();
        session_.dismiss();
        panel_.set_launcher_active(false);
        panel_.set_session_active(false);
        if (picker_ && picker_->is_visible()) return focus_popup(*picker_);
        export_bytes_ = 0;
        export_image_ = 0;
        picker_ = std::make_shared<FilePicker>(shell_text("Open document", "Otwórz dokument"), false, "");
        picker_->set_override_redirect(true);
        picker_->set_multiple(true);
        picker_->on_close.connect([this] {
            if (picker_focused()) wm_.activate_window(wm_.focused_client());
        });
        picker_->on_paths.connect([this](const std::vector<FilePicker::OpenFile> &files) {
            if (logout_ != Logout::Idle || files.empty()) return;
            DocumentRequest request;
            request.selection.files.reserve(files.size());
            for (const auto &file : files)
                request.selection.files.push_back({file.path, file.version, file.parent});
            documents_.push_back(std::move(request));
            open_next_document();
        });
        layout_picker();
        picker_->show();
        focus_popup(*picker_);
    }

    void cancel_clipboard_files() {
        ++clipboard_files_serial_;
        backend_.cancel_pastes(&session_);
        clipboard_files_offer_.reset();
        if (auto job = std::move(clipboard_files_job_)) {
            job->cancelled = true;
            app_.unwatch_fd(job->fd);
        }
    }

    void read_clipboard_files(std::optional<SessionMenu::ClipboardFiles> preview = {}) try {
        if (logout_ != Logout::Idle) return;
        auto serial = ++clipboard_files_serial_;
        backend_.paste_data(session_.backend_handle(),
            {FileSelection::search_cut, FileSelection::native, FileSelection::gnome, FileSelection::uris},
            [this, serial, preview = std::move(preview)](std::optional<X11Backend::SelectionData> data) mutable {
                if (serial != clipboard_files_serial_ || logout_ != Logout::Idle || !session_.is_visible()) return;
                auto previous = clipboard_files_offer_;
                if (!data || !backend_.selection_current(data->owner) ||
                    (preview && (!previous || previous->owner != data->owner || previous->format != data->format ||
                                 previous->bytes != data->bytes))) {
                    clipboard_files_offer_.reset();
                    if (preview) session_.files_error(shell_text("Opening cancelled: clipboard changed.",
                                                               "Anulowano otwieranie: schowek się zmienił."));
                    else session_.files_error(shell_text("No clipboard file list available.",
                                                         "Brak dostępnej listy plików w schowku."));
                    return;
                }
                try {
                    auto job = std::make_shared<ClipboardFilesJob>();
                    job->confirm = bool(preview);
                    if (preview) job->result = std::move(*preview);
                    job->offer = preview ? std::move(previous) :
                        std::make_shared<const X11Backend::SelectionData>(std::move(*data));
                    if (start_worker(job)) {
                        clipboard_files_job_ = job;
                        app_.watch_fd(job->fd, [this] { complete_clipboard_files(); });
                        return;
                    }
                } catch (const std::bad_alloc &) {
                    cancel_clipboard_files();
                }
                session_.files_error(shell_text("Could not check clipboard files.", "Nie można sprawdzić plików ze schowka."));
            }, &session_);
    } catch (const std::bad_alloc &) {
        cancel_clipboard_files();
        session_.files_error(shell_text("Could not read the clipboard.", "Nie można odczytać schowka."));
    }

    using Collection = LauncherCollectionRecovery;
    void show_collection(Collection model, bool restore = false) {
        if (logout_ != Logout::Idle) return;
        if (!collection_) {
            collection_ = std::make_unique<CollectionWindow>();
            collection_->on_submit = [this](Collection request) { run_collection(std::move(request)); };
            collection_->on_dismiss = [this] { collection_->hide(); restore_focus(); };
        }
        if (!restore) collection_->present(workarea_);
        if (!collection_job_ && !collection_pid_) run_collection(std::move(model));
    }

    void run_collection(Collection model, bool failed = false) {
        if (logout_ != Logout::Idle || collection_job_ || collection_pid_) return;
        collection_->busy();
        auto job = std::make_shared<CollectionJob>();
        job->model = std::move(model);
        job->failed = failed;
        if (!start_worker(job)) return collection_->receive({});
        collection_job_ = job;
        app_.watch_fd(job->fd, [this] {
            if (!collection_job_ || !collection_job_->done) return;
            auto done = std::move(collection_job_);
            app_.unwatch_fd(done->fd);
            if (logout_ != Logout::Idle) return;
            auto &result = done->model;
            if (!result.account()) {
                collection_->receive({});
                return panel_.report("Collection profile unavailable", "Profil kolekcji niedostępny");
            }
            if (!result.valid) {
                result.valid = false;
                collection_->receive(std::move(result));
                return panel_.report("Check collection report (F12)", "Sprawdź raport kolekcji (F12)");
            }
            if (result.action == Collection::Action::Forget) return run_collection({});
            if (!result.command.empty()) {
                auto startup = wm_.startup_context(false);
                auto pid = XdgApp::launch_command(std::move(result.command), {}, XdgApp::LaunchMode::Inherit, &startup);
                if (pid > 0) {
                    children_.push_back(pid);
                    collection_pid_ = pid;
                    collection_path_ = result.name;
                    return;
                }
                done->failed = true;
            }
            if (result.action == Collection::Action::Create || result.action == Collection::Action::Apply) {
                Collection reload;
                reload.name = result.name;
                return run_collection(std::move(reload), done->failed);
            }
            if (result.pending && !collection_->is_visible())
                panel_.report("Unopened documents: Launcher → F12", "Nieotwarte dokumenty: Menu → F12");
            collection_->receive(std::move(result), done->failed);
        });
    }

    void complete_clipboard_files() {
        if (!clipboard_files_job_ || !clipboard_files_job_->done) return;
        auto job = std::move(clipboard_files_job_);
        app_.unwatch_fd(job->fd);
        if (!session_.is_visible() || logout_ != Logout::Idle) return;
        if (!backend_.selection_current(job->offer->owner)) {
            clipboard_files_offer_.reset();
            return session_.files_error(shell_text("Clipboard changed. Read the file list again.",
                                                   "Schowek się zmienił. Odczytaj listę ponownie."));
        }
        if (job->error) return session_.files_error(shell_text(job->error, job->polish));
        clipboard_files_offer_ = std::move(job->offer);
        if (!job->confirm) return session_.preview_files(std::move(job->result));

        if (!system_only_) {
            if (collection_job_ || collection_pid_) {
                panel_.report("Collection in progress. Try again shortly.", "Trwa obsługa kolekcji. Spróbuj za chwilę.");
                return session_.preview_files(std::move(job->result));
            }
            Collection model;
            model.action = Collection::Action::Create;
            model.files = std::move(job->result);
            session_.dismiss();
            panel_.set_session_active(false);
            return show_collection(std::move(model));
        }

        DocumentRequest request;
        request.clipboard = true;
        request.skipped = job->result.skipped.size() + job->result.duplicates;
        auto &ready = job->result.ready;
        for (auto &item : ready) if (item.selected) request.selection.files.push_back(std::move(item.file));
        if (request.selection.files.empty()) return session_.preview_files(std::move(job->result));
        ready.erase(std::remove_if(ready.begin(), ready.end(), [](const auto &item) { return item.selected; }), ready.end());
        if (!ready.empty() || request.skipped) session_.preview_files(std::move(job->result));
        else {
            session_.dismiss();
            panel_.set_session_active(false);
            restore_focus();
        }
        documents_.push_back(std::move(request));
        open_next_document();
    }

    void stop_documents() {
        if (collection_) collection_->hide();
        if (collection_pid_ > 0) kill(collection_pid_, SIGTERM);
        if (auto job = std::move(collection_job_)) app_.unwatch_fd(job->fd);
        documents_.clear();
        document_count_ = 0;
        // Cancel dispatch as well as queued work. Keep tracking the child
        // until waitpid, even if the user cancels logout in the meantime.
        if (document_pid_ > 0) kill(document_pid_, SIGTERM);
        if (picker_ && picker_->is_visible()) picker_->close();
        picker_.reset();
    }

    void complete_document_batch(size_t count, int result) {
        auto &request = documents_.front();
        auto &selection = request.selection;
        bool stale = result == DocumentLaunch::stale_result || result == DocumentLaunch::partial_stale_result;
        if (request.search) {
            using State = DocumentSearch::HitState;
            std::fill_n(selection.states.begin() + request.next, count,
                        stale ? State::Stale : result ? State::Unopened : State::Opened);
        }
        request.next += count;
        request.launched |= !result || result == XdgCli::PartialLaunch || result == DocumentLaunch::partial_stale_result;
        request.failed |= result != 0;
        request.stale |= stale;
        if (request.clipboard && result) {
            ++request.clipboard_failures;
            if (stale) ++request.clipboard_conflicts;
        }
        if (request.next != selection.files.size()) return;

        if (request.clipboard) {
            auto opened = std::to_string(selection.files.size() - request.clipboard_failures);
            auto failed = std::to_string(request.clipboard_failures);
            auto skipped = std::to_string(request.skipped);
            auto changed = std::to_string(request.clipboard_conflicts);
            panel_.report("Clipboard: opened " + opened + " · failed " + failed + " · skipped " + skipped +
                              (request.stale ? " · changed or unavailable " + changed : ""),
                          "Schowek: otwarto " + opened + " · nie otwarto " + failed + " · pominięto " + skipped +
                              (request.stale ? " · zmienione lub niedostępne " + changed : ""));
        } else if (request.failed) {
            if (request.search) {
                launcher_.report_hits(std::move(selection), std::move(*request.search));
                if (request.launched)
                    panel_.report("Some hits did not open. Launcher → Unopened", "Otwarto część trafień. Menu → Nieotwarte");
                else panel_.report("No hits opened. Launcher → Unopened", "Nie otwarto trafień. Menu → Nieotwarte");
            } else if (selection.files.size() == 1) panel_.report_document_error(selection.files.front().path, request.stale);
            else if (request.stale && request.launched)
                panel_.report("File conflict: only part of the selection opened.",
                              "Konflikt wersji: otwarto tylko część zaznaczenia.");
            else if (request.stale)
                panel_.report("File conflict: documents were not opened.",
                              "Konflikt wersji: dokumentów nie otwarto.");
            else if (request.launched)
                panel_.report("Only part of the document selection opened.",
                              "Otwarto tylko część zaznaczonych dokumentów.");
            else panel_.report("Could not open the selected documents.", "Nie można otworzyć zaznaczonych dokumentów.");
        }
        documents_.pop_front();
    }

    void open_next_document() {
        // Wait for dispatch, rather than for the receiving applications to close.
        if (document_pid_) return;
        if (!documents_.empty()) {
            if (logout_ != Logout::Idle) return;
            // Advance at most once per tick, even on synchronous exec errors or
            // when a very short-lived opener is reaped in the same waitpid loop.
            if (!document_timer_) document_timer_ = app_.set_interval(50, [this] {
                reap();
                open_next_document();
            });
            const auto &request = documents_.front();
            const auto &selection = request.selection;
            const auto first = selection.files.begin() + request.next;
            auto count = std::min(DocumentLaunch::limit, selection.files.size() - request.next);
            if (request.search && selection.states[request.next] == DocumentSearch::HitState::Stale) {
                auto begin = selection.states.begin() + request.next;
                auto end = std::find(begin, selection.states.end(), DocumentSearch::HitState::Ready);
                return complete_document_batch(end - begin, DocumentLaunch::stale_result);
            }
            // The +line:column operand is defined only for a single file.
            // A clipboard item with no handler or a late version conflict
            // must not prevent other items from dispatching. Each exit status
            // identifies one item and no attempted item is sent a second time.
            if (request.clipboard || first->line || request.parent) count = 1;
            else count = std::find_if(first, first + count, [](const auto &file) { return file.line; }) - first;
            for (;;) {
                const std::vector<DocumentLaunch::File> files(first, first + count);
                std::vector<std::string> args;
                if (!DocumentLaunch::opener_arguments(files, request.parent, args)) {
                    complete_document_batch(count, DocumentLaunch::stale_result);
                    return;
                }
                auto startup = wm_.startup_context(false);
                auto pid = XdgApp::launch_command(std::move(args), {}, XdgApp::LaunchMode::Inherit, &startup);
                if (pid > 0) {
                    children_.push_back(pid);
                    document_pid_ = pid;
                    document_count_ = count;
                    return;
                }
                // The inherited environment also counts toward exec's budget.
                // A failed exec has not dispatched anything, so retry a prefix.
                if (errno == E2BIG && count > 1) { count /= 2; continue; }
                complete_document_batch(count, XdgCli::LaunchError);
                return;
            }
        }
        app_.cancel_timer(document_timer_);
        document_timer_ = 0;
    }

    void request_installer() {
        // The greeter owns the privileged installer. End the live session first,
        // without closing documents or passing it any user-controlled arguments.
        if (!install_prompt_) {
            install_prompt_ = std::make_unique<SzpontUI::Window>(Size{ui_px(484), ui_px(204)}, "Install SzpontOS");
            install_prompt_->set_visible(false);
            install_prompt_->set_override_redirect(true);
            install_dialog_ = std::make_shared<DialogPanel>();
            install_prompt_->set_root_widget(install_dialog_);
            install_prompt_->set_close_guard([this] { install_dialog_->dismiss(); return false; });
            install_dialog_->on_dismissed.connect([this] {
                install_prompt_->hide();
                restore_focus();
            });
        }
        install_prompt_->set_title(shell_text("Install SzpontOS", "Zainstaluj SzpontOS"));
        install_prompt_->set_position({(size_.width - install_prompt_->width()) / 2,
                                       (size_.height - install_prompt_->height()) / 2});
        install_dialog_->present(shell_text("Open the SzpontOS installer?", "Otworzyć instalator SzpontOS?"),
            shell_text("Sign out of the live desktop to continue.\nSave your work and close any open windows first.",
                       "Wyloguj się z sesji live, aby kontynuować.\nNajpierw zapisz pracę i zamknij otwarte okna."),
            shell_text("Sign out and continue", "Wyloguj i kontynuuj"), [this] {
                if (disable_job_) return panel_.report("Saving startup preferences…", "Zapisywanie ustawień autostartu…");
                if (wm_.clients().empty()) {
                    install_after_logout_ = true;
                    logout();
                }
                else panel_.report("Close open windows before starting the installer",
                                   "Zamknij okna przed uruchomieniem instalatora");
            });
        if (install_prompt_->is_visible()) return;
        install_prompt_->show();
        focus_popup(*install_prompt_);
    }

    void launch_action(const std::string &id, const std::string &action_id) {
        // Only exact desktop IDs are valid here, never StartupWMClass aliases.
        for (const auto &app : *apps_) {
            if (app.id != id) continue;
            const auto *shown = app.find_action(action_id);
            if (!shown) break;
            // The entry may have changed during the catalog debounce interval.
            auto current = XdgRegistry::load_entry(app.desktop_file);
            const auto *action = current.find_action(action_id);
            if (!action || action->exec != shown->exec || action->name != shown->name ||
                action->icon != shown->icon || current.name != app.name || current.icon != app.icon ||
                current.path != app.path || current.try_exec != app.try_exec || current.exec != app.exec ||
                current.terminal != app.terminal) break;
            return launch(app, true, action_id);
        }
        invalidate_catalog();
        panel_.report("Application action changed", "Akcja aplikacji uległa zmianie");
    }

    void launch(const XdgApp &app, bool interactive = true, const std::string &action = {}) {
        if (logout_ != Logout::Idle) return show_remaining(true);
        if (app.desktop_file == "/usr/share/applications/szpontinstall-gui.desktop" &&
            getenv("SZPONT_LIVE_INSTALLER")) return request_installer();
        auto startup = wm_.startup_context(interactive);
        auto pid = app.launch_desktop(config_.terminal, action, startup);
        if (pid > 0) {
            children_.push_back(pid);
            wm_.expect_launch(startup, pid, app.id);
            if (action.empty()) {
                started_ids_.insert(app.id);
                if (startup_failures_.erase(app.id) && startup_prompt_ && startup_prompt_->is_visible()) {
                    if (startup_failures_.empty()) startup_prompt_->hide();
                    else show_startup_review();
                }
            }
            if (interactive && history_.enabled() && !app.desktop_file.empty()) history_.edit(app.id, false);
            return;
        }
        const int error = errno;
        struct stat st{};
        StartupFailure failure{StartupFailure::Exec, app.name, error};
        if (!app.path.empty() && (stat(app.path.c_str(), &st) || !S_ISDIR(st.st_mode) || access(app.path.c_str(), X_OK))) {
            failure.kind = StartupFailure::Directory;
            if (interactive) panel_.report("Working directory unavailable: " + app.path, "Niedostępny katalog roboczy: " + app.path);
        } else if (app.terminal && (stat(config_.terminal.c_str(), &st) || !S_ISREG(st.st_mode) || access(config_.terminal.c_str(), X_OK))) {
            failure.kind = StartupFailure::Terminal;
            if (interactive) panel_.report("Terminal unavailable: " + config_.terminal, "Niedostępny terminal: " + config_.terminal);
        } else if (error == ENOENT || error == EACCES) {
            failure.kind = StartupFailure::Missing;
            if (interactive) panel_.report("Program unavailable: " + app.name, "Niedostępny program: " + app.name);
        } else if (interactive) panel_.report("Could not start " + app.name, "Nie udało się uruchomić: " + app.name);
        if (!interactive) startup_failures_[app.id] = std::move(failure);
    }

    XdgApp resolve_command(const std::string &id) const {
        if (const auto *app = XdgRegistry::find_by_id(*apps_, id)) {
            if (id != "szponterm" || config_.terminal == XdgApp::default_terminal) return *app;
        }
        XdgApp fallback;
        fallback.id = fallback.name = id;
        fallback.exec = id == "szponterm" ? config_.terminal : id;
        return fallback;
    }

    void launch(const std::string &id) {
        // Resolve shortcuts pressed during startup against the first menu
        // snapshot rather than treating them as unregistered commands.
        if (!menu_ready_ && logout_ == Logout::Idle) {
            early_shortcuts_.push_back(id);
            return;
        }
        auto app = std::find_if(apps_->begin(), apps_->end(), [&](const auto &entry) { return entry.id == id; });
        if (app != apps_->end()) launch(*app);
        else panel_.report("Application unavailable", "Aplikacja niedostępna");
    }

    void pin_app(const std::string &id, bool pin, const std::string &replacement) {
        if (logout_ != Logout::Idle) return;
        if (session_system_only()) {
            panel_.report("Profile protected", "Profil jest chroniony");
            return;
        }
        PinIntent edit{id, pin, replacement};
        if (!edit.valid()) {
            panel_.report("Invalid application identifier", "Nieprawidłowy identyfikator aplikacji");
            return;
        }
        auto available = [&](const std::string &key) {
            return std::any_of(apps_->begin(), apps_->end(), [&](const auto &app) { return app.id == key; });
        };
        if (!catalog_ready_ || (pin && !available(id)) ||
            (!replacement.empty() && (available(id) || !available(replacement)))) {
            panel_.report("Check the application catalog again", "Sprawdź ponownie katalog aplikacji");
            return;
        }
        pin_edits_.push_back(std::move(edit));
        if (!pins_pending_) pin_conflict_ = false;
        last_pin_ = pin_edits_.back();
        pins_pending_ = true;
        pin_retry_ = {};
        poll_pins();
    }

    void poll_pins(bool finishing = false) {
        using Clock = std::chrono::steady_clock;
        if (!pins_pending_) return;
        const bool draining = finishing || logout_ == Logout::SavingPins;
        if (pin_job_) {
            if (!pin_job_->done) return;
            auto job = std::move(pin_job_);
            app_.unwatch_fd(job->fd);
            pin_result_ = job->result;
            const bool rejected = job->result == ProfileSave::Conflict;
            // Only unconsumed edits precede clicks queued during this job.
            // A conflict is terminal: replay could undo a newer session's edit.
            if (rejected) pin_conflict_ = true;
            if (!rejected) pin_edits_.insert(pin_edits_.begin(), job->edits.begin(), job->edits.end());
            if (job->result == ProfileSave::Saved || rejected) {
                pin_delay_ = 1;
                pin_retry_ = {};
                pins_pending_ = !pin_edits_.empty();
                if (!pins_pending_ && !finishing) {
                    ThemeManager::instance().refresh_profile(true);
                    apply_appearance();
                    if (last_pin_) {
                        const auto &ids = config_.pinned_apps;
                        bool present = std::find(ids.begin(), ids.end(), last_pin_->id) != ids.end();
                        const auto &replacement = last_pin_->replacement;
                        if (pin_conflict_ || present != last_pin_->pin ||
                            (!replacement.empty() && std::find(ids.begin(), ids.end(), replacement) == ids.end()))
                            panel_.report("Taskbar change not confirmed", "Nie potwierdzono zmiany paska zadań");
                        else if (!replacement.empty())
                            panel_.report("Taskbar pin replaced", "Zastąpiono przypięcie na pasku");
                        else panel_.report(present ? "Pinned to taskbar" : "Unpinned from taskbar",
                                           present ? "Przypięto do paska zadań" : "Odpięto od paska zadań");
                        last_pin_.reset();
                    }
                }
            } else {
                if (pin_delay_ == 1 && !finishing) {
                    fprintf(stderr, "[szpontdesktop] Taskbar update pending: %s\n", job->error.c_str());
                    panel_.report("Taskbar save unconfirmed; retrying…", "Ponawiam niepotwierdzony zapis paska…");
                }
                if (pin_edits_.empty() || !job->edits.empty())
                    pin_retry_ = Clock::now() + std::chrono::milliseconds(draining ? 250 : 1000 * pin_delay_);
                pin_delay_ = std::min(16, pin_delay_ * 2);
            }
            if (!finishing && logout_ == Logout::PinDecision) {
                if (pins_pending_ || pin_conflict_) show_save_dialog(false);
                else {
                    pin_prompt_->hide();
                    logout_ = Logout::Saving;
                    schedule_review();
                }
            }
        }
        if (!finishing && (logout_ == Logout::PinDecision || leave_pins_)) return;
        if (!pins_pending_ || Clock::now() < pin_retry_) return;
        auto job = std::make_shared<PinJob>();
        job->defaults = base_.pinned_apps;
        job->edits.swap(pin_edits_);
        if (!start_worker(job)) {
            pin_edits_.swap(job->edits);
            pin_result_ = ProfileSave::Failed;
            if (!finishing) panel_.report("Taskbar save delayed", "Zapis paska zadań opóźniony");
            pin_retry_ = Clock::now() + std::chrono::seconds(1);
            return;
        }
        pin_job_ = std::move(job);
        app_.watch_fd(pin_job_->fd, [this] { poll_pins(); });
    }

    enum class Logout { Idle, Waiting, Decision, ExportDecision, ExportCancel, SavingPins, PinDecision, PinCancel,
                        SavingClipboard, ClipboardDecision, ClipboardCancel,
                        SavingSearches, SearchDecision, SearchCancel,
                        SavingHistory, HistoryDecision, HistoryCancel,
                        Saving, PlacementDecision, LeaveUnconfirmed };

    bool save_decision() const {
        return logout_ == Logout::ExportDecision || logout_ == Logout::PinDecision || logout_ == Logout::HistoryDecision ||
               logout_ == Logout::SearchDecision || logout_ == Logout::ClipboardDecision;
    }

    void review_export() {
        logout_ = Logout::ExportDecision;
        show_save_dialog(true);
    }

    void logout(SessionMenu::Action action = SessionMenu::Action::Logout) {
        if (disable_job_) return panel_.report("Saving startup preferences — try again shortly",
                                               "Trwa zapis autostartu — spróbuj za chwilę");
        end_trial(false);
        settling_modes_.clear();
        if (logout_ != Logout::Idle) return show_remaining(true);
        logout_action_ = action;
        close_ready();
        stop_startup();
        if (startup_prompt_) startup_prompt_->hide();
        close_display_review();
        if (scan_ && scan_->include_autostart) scan_->cancelled = true;
        stop_documents();
        early_shortcuts_.clear();
        recent_launches_.clear();
        launcher_.dismiss();
        session_.dismiss();
        panel_.set_launcher_active(false);
        panel_.set_session_active(false);
        if (install_prompt_ && install_prompt_->is_visible()) install_dialog_->dismiss();
        if (export_job_) publication_session_current();
        if (export_job_) {
            if (!export_job_->running) return review_export();
            logout_ = Logout::Saving;
            return panel_.report("Waiting for document save…", "Oczekiwanie na zapis dokumentu…");
        }
        panel_.report("Signing out…", "Wylogowywanie…");
        wait_for_clients();
        schedule_review();
    }

    const char *pin_status() const {
        if (pin_job_) return shell_text("The taskbar save is still running.", "Zapis przypięć nadal trwa.");
        if (pin_conflict_ && !pins_pending_)
            return shell_text("Newer settings or the pin limit blocked edits.", "Nowsze ustawienia lub limit odrzuciły zmiany.");
        if (pin_result_ == ProfileSave::PublishedUnsynced)
            return shell_text("Disk synchronization is unconfirmed.", "Nie potwierdzono synchronizacji z dyskiem.");
        if (pin_result_ == ProfileSave::Indeterminate)
            return shell_text("Could not verify the saved pins.", "Nie udało się zweryfikować zapisu przypięć.");
        return pin_edits_.empty() ? shell_text("Could not finish the taskbar journal.", "Nie ukończono zapisu z dziennika przypięć.") :
            shell_text("Some edits are still only in memory.", "Część zmian jest tylko w pamięci.");
    }

    const char *history_status() const {
        if (history_.busy()) return shell_text("History recovery or saving is still running.", "Trwa odzyskiwanie lub zapis historii.");
        switch (history_.status()) {
        case ProfileSave::PublishedUnsynced:
            return shell_text("Disk synchronization is unconfirmed.", "Nie potwierdzono synchronizacji z dyskiem.");
        case ProfileSave::Indeterminate:
            return shell_text("Could not verify the history update.", "Nie udało się zweryfikować zapisu historii.");
        case ProfileSave::Conflict:
            return shell_text("Another session changed the history.", "Inna sesja zmieniła historię.");
        default:
            return shell_text("Could not save or recover launch history.", "Nie udało się zapisać lub odzyskać historii.");
        }
    }

    const char *clipboard_status() const {
        if (clipboard_.preference_busy())
            return shell_text("The preference save is still running.", "Trwa zapis ustawienia.");
        if (clipboard_.preference_conflict())
            return shell_text("Another session changed the preference.", "Inna sesja zmieniła ustawienie.");
        if (clipboard_.preference() == ClipboardManager::Preference::PublishedUnsynced)
            return shell_text("Disk synchronization is unconfirmed.", "Nie potwierdzono synchronizacji z dyskiem.");
        if (clipboard_.preference() == ClipboardManager::Preference::Indeterminate)
            return shell_text("Retry will verify the saved preference.", "Ponowienie zweryfikuje zapis ustawienia.");
        return shell_text("Check free space and permissions.", "Sprawdź wolne miejsce i uprawnienia.");
    }

    void show_save_dialog(bool focus) {
        const bool document = logout_ == Logout::ExportDecision;
        if (document && (!publication_session_current() || !export_job_)) return cancel_logout();
        const bool clipboard = logout_ == Logout::ClipboardDecision;
        const bool history = logout_ == Logout::HistoryDecision;
        const bool searches = logout_ == Logout::SearchDecision;
        const bool project = searches && !leave_project_ && launcher_.pin_export_pending();
        Size size{std::min(workarea_.width, ui_px(484)), std::min(workarea_.height, ui_px(204))};
        if (!pin_prompt_) {
            pin_prompt_ = std::make_unique<SzpontUI::Window>(size, "Taskbar pins");
            pin_prompt_->set_visible(false);
            pin_prompt_->set_override_redirect(true);
            pin_dialog_ = std::make_shared<DialogPanel>();
            pin_prompt_->set_root_widget(pin_dialog_);
            pin_prompt_->set_close_guard([this] {
                if (save_decision()) cancel_logout();
                return false;
            });
            // DialogPanel dismisses before invoking either action. If neither
            // runs (Cancel or Escape), the deferred review returns to desktop.
            pin_dialog_->on_dismissed.connect([this] {
                if (!save_decision()) return;
                pin_prompt_->hide();
                logout_ = logout_ == Logout::ExportDecision ? Logout::ExportCancel :
                          logout_ == Logout::ClipboardDecision ? Logout::ClipboardCancel :
                          logout_ == Logout::SearchDecision ? Logout::SearchCancel :
                          logout_ == Logout::HistoryDecision ? Logout::HistoryCancel : Logout::PinCancel;
                schedule_review();
            });
        }
        auto title = document ? shell_text("Pending clipboard save", "Oczekujący zapis schowka") :
            project ? shell_text("Pending pin project", "Oczekujący projekt przypięć") :
            clipboard ? shell_text("Clipboard history setting unconfirmed", "Nie potwierdzono ustawienia historii schowka") :
            searches ? shell_text("Saved searches not confirmed", "Nie potwierdzono zapisu wyszukiwań") :
            history ? shell_text("Launch history not confirmed", "Nie potwierdzono historii uruchomień") :
            shell_text("Taskbar pins not confirmed", "Nie potwierdzono przypięć");
        pin_prompt_->set_title(title);
        if (pin_prompt_->size() != size) pin_prompt_->resize(size);
        pin_prompt_->set_position({workarea_.x + (workarea_.width - size.width) / 2,
                                   workarea_.y + (workarea_.height - size.height) / 2});
        auto leave = install_after_logout_ ? shell_text("Install", "Instaluj") :
            logout_action_ == SessionMenu::Action::Restart ? shell_text("Restart", "Restart") :
            logout_action_ == SessionMenu::Action::PowerOff ? shell_text("Power off", "Wyłącz") :
            shell_text("Sign out", "Wyloguj");
        if (document) {
            const auto id = export_job_->id;
            const bool conflict = export_job_->result == ClipboardDocumentExport::Result::Conflict;
            const bool sync = export_job_->committed;
            const bool keep = export_job_->journal.durable;
            auto finish = [this, id, conflict] {
                if (logout_ != Logout::ExportCancel || !export_job_ || export_job_->id != id) return;
                if (conflict) {
                    cancel_logout();
                    return save_clipboard_document({}, 0, id);
                }
                logout_ = Logout::Saving;
                start_export();
            };
            auto leave = [this, id, keep] {
                if (logout_ != Logout::ExportCancel || !export_job_ || export_job_->id != id) return;
                if (keep) {
                    if (!publication_session_current() || !export_job_->journal.check()) {
                        cancel_logout();
                        return panel_.report("Cannot verify recovery copy", "Nie można sprawdzić kopii odzyskiwania");
                    }
                    retry_recovery_ = true;
                    export_job_.reset();
                    session_.document_status({}, {});
                }
                else discard_export();
                if (export_job_ || logout_ == Logout::Idle) return;
                wait_for_clients();
                schedule_review();
            };
            std::string message = export_job_->png ? "PNG · " : "UTF-8 · ";
            message += std::to_string(export_job_->bytes.size()) + " B\n";
            message += keep ? shell_text("Recover this save next time you sign in.", "Odzyskaj zapis przy następnym logowaniu.") :
                sync ? shell_text("Published, but sync is unconfirmed.", "Zapisano bez potwierdzenia synchronizacji.") :
                conflict ? shell_text("Destination changed. Choose again in the desktop.", "Cel zmieniony. Wybierz ponownie na pulpicie.") :
                shell_text("No confirmed journal. Leaving discards this copy.", "Brak potwierdzenia zapisu dziennika. Wyjście usunie kopię.");
            pin_dialog_->present(title, message, keep ? shell_text("Keep and leave", "Zachowaj i wyjdź") :
                shell_text("Discard and leave", "Odrzuć i wyjdź"), leave,
                sync ? shell_text("Sync", "Synchronizuj") : conflict ? shell_text("Choose…", "Wybierz…") :
                shell_text("Retry", "Ponów"), finish);
            if (!pin_prompt_->is_visible()) pin_prompt_->show();
            if (focus) focus_popup(*pin_prompt_);
            return;
        }
        auto retry = [this, history, searches, clipboard, project] {
            if (clipboard && logout_ == Logout::ClipboardCancel) {
                clipboard_deadline_.reset();
                logout_ = Logout::SavingClipboard;
                return;
            }
            if (searches && logout_ == Logout::SearchCancel) {
                if (project) {
                    cancel_logout();
                    launcher_.open(workarea_, panel_.launcher_anchor_x());
                    launcher_.resume_pin_export();
                    panel_.set_launcher_active(true);
                    return;
                }
                search_deadline_.reset();
                logout_ = Logout::SavingSearches;
                return;
            }
            if (history && logout_ == Logout::HistoryCancel) {
                history_deadline_.reset();
                logout_ = Logout::SavingHistory;
                return;
            }
            if (logout_ != Logout::PinCancel) return;
            pin_deadline_.reset();
            logout_ = Logout::SavingPins;
        };
        auto proceed = [this, history, searches, clipboard, project] {
            if (clipboard && logout_ == Logout::ClipboardCancel) {
                leave_clipboard_ = true;
                logout_ = Logout::Saving;
                return;
            }
            if (searches && logout_ == Logout::SearchCancel) {
                if (project) leave_project_ = true;
                else leave_searches_ = true;
                logout_ = Logout::Saving;
                return;
            }
            if (history && logout_ == Logout::HistoryCancel) {
                leave_history_ = true;
                logout_ = Logout::Saving;
                return;
            }
            if (logout_ != Logout::PinCancel) return;
            leave_pins_ = true;
            logout_ = Logout::Saving;
        };
        auto message = std::string(clipboard ? clipboard_status() : searches ? launcher_.search_status() : history ? history_status() : pin_status()) + "\n" +
            (clipboard && clipboard_.enabling_history() ? shell_text("History may stay off unless you retry.", "Bez ponowienia historia może pozostać wyłączona.") :
             clipboard ? shell_text("History may be enabled at next login.", "Po zalogowaniu historia może być włączona.") :
             project ? (launcher_.pin_export_durable() ?
                shell_text("Resume in Pinned after signing in.", "Wznów w Przypiętych po zalogowaniu.") :
                shell_text("Journal unconfirmed. Latest edits may be lost.", "Niepotwierdzony dziennik. Ostatnie zmiany mogą przepaść.")) :
             searches ? shell_text("Edits may be lost or recovered next login.", "Zmiany mogą przepaść lub wrócić po logowaniu.") :
             history ? shell_text("History may remain enabled if you leave.", "Po wyjściu historia może pozostać włączona.") :
             shell_text("Leaving may lose changes to pinned apps.", "Zakończenie grozi utratą zmian przypięć."));
        // Keep Leave in the same slot if a late conflict removes Retry.
        if (clipboard || searches || history || pins_pending_)
            pin_dialog_->present(title, message, leave, proceed, project ?
                shell_text("Review", "Przejrzyj") : shell_text("Retry", "Ponów"), retry);
        else
            pin_dialog_->present(title, message, leave, proceed);
        if (!pin_prompt_->is_visible()) pin_prompt_->show();
        if (focus) focus_popup(*pin_prompt_);
    }

    static void report_placement_timeout() {
        fputs("[szpontdesktop] Timed out confirming window placement save on logout.\n", stderr);
    }

    void show_placement_dialog(bool focus) {
        using Choice = PlacementExitDialog::Choice;
        Size size{std::min(workarea_.width, ui_px(560)), std::min(workarea_.height, ui_px(184))};
        if (!placement_prompt_) {
            placement_prompt_ = std::make_unique<SzpontUI::Window>(size, "Window layout");
            placement_prompt_->set_visible(false);
            placement_prompt_->set_override_redirect(true);
            placement_dialog_ = std::make_shared<PlacementExitDialog>();
            placement_prompt_->set_root_widget(placement_dialog_);
            placement_prompt_->set_close_guard([this] { cancel_logout(); return false; });
            placement_dialog_->choose = [this](Choice choice) {
                if (logout_ != Logout::PlacementDecision) return;
                if (choice == Choice::Return) return cancel_logout();
                placement_prompt_->hide();
                if (choice == Choice::Retry) {
                    wm_.resume_placements();
                    placement_deadline_.reset();
                    logout_ = Logout::Saving;
                } else logout_ = Logout::LeaveUnconfirmed;
                // Recheck X11 withdrawals and new clients before acting on consent.
                schedule_review();
            };
        }
        placement_prompt_->set_title(shell_text("Window layout", "Układ okien"));
        if (placement_prompt_->size() != size) placement_prompt_->resize(size);
        placement_prompt_->set_position({workarea_.x + (workarea_.width - size.width) / 2,
                                         workarea_.y + (workarea_.height - size.height) / 2});
        placement_dialog_->present(wm_.placement_status(), logout_action_, install_after_logout_);
        if (!placement_prompt_->is_visible()) {
            placement_prompt_->show();
            placement_dialog_->focus_default();
        }
        if (focus) focus_popup(*placement_prompt_);
    }

    void schedule_review(int delay = 0) {
        // Drain the current X event batch first: withdrawal and mapping a
        // replacement window can happen together (including a modal picker).
        if (review_timer_) return;
        review_timer_ = app_.set_timeout(delay, [this] {
            review_timer_ = 0;
            if (logout_ == Logout::ExportCancel) return cancel_logout();
            if (logout_ == Logout::Idle || export_job_) return;
            if (logout_ == Logout::PinCancel || logout_ == Logout::HistoryCancel ||
                logout_ == Logout::SearchCancel || logout_ == Logout::ClipboardCancel) return cancel_logout();
            reap();
            if (wm_.clients().empty()) XSync(backend_.display(), False);
            if (wm_.client_changes_pending()) return schedule_review();
            if ((logout_ == Logout::PinDecision || logout_ == Logout::SavingPins || leave_pins_ ||
                 history_deadline_ || logout_ == Logout::SavingHistory ||
                 search_deadline_ || logout_ == Logout::SavingSearches ||
                 clipboard_deadline_ || logout_ == Logout::SavingClipboard ||
                 logout_ == Logout::PlacementDecision || logout_ == Logout::LeaveUnconfirmed) &&
                (decision_revision_ != wm_.client_revision() || !wm_.clients().empty())) {
                if (pin_prompt_) pin_prompt_->hide();
                leave_pins_ = false;
                pin_deadline_.reset();
                reset_profile_review();
                if (placement_prompt_) placement_prompt_->hide();
                wm_.resume_placements();
                placement_deadline_.reset();
                logout_ = Logout::Saving;
                if (install_after_logout_) return cancel_logout();
            }
            if (wm_.clients().empty()) {
                if (save_decision() || logout_ == Logout::PlacementDecision) return;
                app_.cancel_timer(deadline_);
                if (remaining_.is_visible()) remaining_.hide();
                const auto now = std::chrono::steady_clock::now();
                // Resolve pins and history before pausing placements. Each
                // decision is valid only for this empty X11 client revision.
                if (!leave_pins_ && (pins_pending_ || pin_conflict_)) {
                    decision_revision_ = wm_.client_revision();
                    if (!pin_deadline_) {
                        pin_retry_ = {};
                        pin_deadline_ = now + std::chrono::seconds(2);
                    }
                    if (pins_pending_ && now < *pin_deadline_) {
                        logout_ = Logout::SavingPins;
                        poll_pins();
                        // A completed worker can refresh the shell and X layout.
                        return schedule_review(pins_pending_ ? 25 : 0);
                    }
                    logout_ = Logout::PinDecision;
                    return show_save_dialog(true);
                }
                if (!history_deadline_) {
                    decision_revision_ = wm_.client_revision();
                    history_deadline_ = now + std::chrono::seconds(2);
                    history_.drain();
                }
                if (!leave_history_ && history_.unresolved()) {
                    if (now < *history_deadline_) {
                        logout_ = Logout::SavingHistory;
                        history_.poll();
                        return schedule_review(25);
                    }
                    history_.pause();
                    logout_ = Logout::HistoryDecision;
                    return show_save_dialog(true);
                }
                if ((!leave_searches_ && launcher_.searches_pending()) || (!leave_project_ && launcher_.pin_export_pending())) {
                    decision_revision_ = wm_.client_revision();
                    if (!search_deadline_) {
                        search_deadline_ = now + std::chrono::seconds(2);
                        if (!launcher_.searches_busy() && launcher_.searches_pending()) launcher_.recover_searches();
                    }
                    if (launcher_.searches_busy() && (launcher_.pin_export_busy() || now < *search_deadline_)) {
                        logout_ = Logout::SavingSearches;
                        return schedule_review(25);
                    }
                    logout_ = Logout::SearchDecision;
                    return show_save_dialog(true);
                }
                if (!clipboard_deadline_) {
                    decision_revision_ = wm_.client_revision();
                    clipboard_deadline_ = now + std::chrono::seconds(2);
                    clipboard_.drain_preference(logout_ == Logout::SavingClipboard);
                }
                if (!leave_clipboard_ && clipboard_.preference_pending()) {
                    if (clipboard_.preference_busy() && now < *clipboard_deadline_) {
                        logout_ = Logout::SavingClipboard;
                        return schedule_review(25);
                    }
                    logout_ = Logout::ClipboardDecision;
                    return show_save_dialog(true);
                }
                if (!placement_deadline_) placement_deadline_ = now + std::chrono::seconds(2);
                if (logout_ == Logout::LeaveUnconfirmed) {
                    wm_.abandon_placements();
                } else if (now < *placement_deadline_) {
                    logout_ = Logout::Saving;
                    if (!wm_.flush_placements()) return schedule_review(25);
                } else if (wm_.pause_placements()) {
                    logout_ = Logout::PlacementDecision;
                    decision_revision_ = wm_.client_revision();
                    return show_placement_dialog(true);
                }
                if (install_after_logout_) return app_.quit(INSTALL_SESSION_START);
                if (logout_action_ == SessionMenu::Action::Restart) return app_.quit(SESSION_CONFIRM_RESTART);
                if (logout_action_ == SessionMenu::Action::PowerOff) return app_.quit(SESSION_CONFIRM_POWER_OFF);
                return app_.quit();
            }
            placement_deadline_.reset();
            if (install_after_logout_) return cancel_logout();
            if (logout_ == Logout::Saving || logout_ == Logout::SavingPins) wait_for_clients();
            wm_.request_logout();
            if (logout_ == Logout::Decision) remaining_.present(workarea_, false);
        });
    }

    void wait_for_clients() {
        logout_ = Logout::Waiting;
        if (remaining_.is_visible()) remaining_.hide();
        restore_focus();
        deadline_ = app_.set_timeout(2500, [this] {
            if (logout_ == Logout::Waiting) show_remaining(false);
        });
    }

    void show_remaining(bool focus) {
        if (save_decision()) return show_save_dialog(focus);
        if (logout_ == Logout::ExportCancel) return;
        if (logout_ == Logout::SavingClipboard || logout_ == Logout::ClipboardCancel) return;
        if (logout_ == Logout::SavingSearches || logout_ == Logout::SearchCancel) return;
        if (logout_ == Logout::SavingHistory || logout_ == Logout::HistoryCancel) return;
        if (logout_ == Logout::SavingPins || logout_ == Logout::PinCancel) return;
        if (logout_ == Logout::PlacementDecision) return show_placement_dialog(focus);
        if (logout_ == Logout::Saving || logout_ == Logout::LeaveUnconfirmed) return;
        app_.cancel_timer(deadline_);
        if (logout_ != Logout::Decision) decision_revision_ = wm_.client_revision();
        logout_ = Logout::Decision;
        remaining_.present(workarea_, focus);
    }

    void reset_profile_review() {
        clipboard_deadline_.reset();
        leave_clipboard_ = false;
        clipboard_.resume_preference();
        search_deadline_.reset();
        leave_searches_ = false;
        leave_project_ = false;
        history_deadline_.reset();
        leave_history_ = false;
        history_.resume();
    }

    void cancel_logout() {
        app_.cancel_timer(deadline_);
        app_.cancel_timer(review_timer_);
        review_timer_ = 0;
        pin_deadline_.reset();
        leave_pins_ = false;
        reset_profile_review();
        if (pin_prompt_ && pin_prompt_->is_visible()) pin_prompt_->hide();
        placement_deadline_.reset();
        if (placement_prompt_ && placement_prompt_->is_visible()) placement_prompt_->hide();
        wm_.resume_placements();
        install_after_logout_ = false;
        logout_ = Logout::Idle;
        logout_action_ = SessionMenu::Action::Logout;
        wm_.cancel_logout();
        if (!autostarted_) {
            startup_retry_ = {};
            invalidate_catalog();
        }
        remaining_.hide();
        restore_focus();
        panel_.report("Logout cancelled", "Anulowano wylogowanie");
        if (retry_recovery_) recover_export();
        show_startup_review();
    }

    void reap() {
        wm_.expire_launches();
        int status = 0;
        pid_t pid;
        for (;;) {
            pid = waitpid(-1, &status, WNOHANG);
            if (pid < 0 && errno == EINTR) continue;
            if (pid <= 0) break;
            wm_.expire_launches(pid);
            children_.erase(std::remove(children_.begin(), children_.end(), pid), children_.end());
            if (pid == collection_pid_) {
                collection_pid_ = 0;
                Collection reload;
                reload.name = std::move(collection_path_);
                run_collection(std::move(reload), !WIFEXITED(status) || WEXITSTATUS(status));
                continue;
            }
            if (pid == document_pid_) {
                document_pid_ = 0;
                // A logout clears the in-flight request. A later selection can
                // already be queued, so match completion using the saved count.
                if (auto count = std::exchange(document_count_, 0)) {
                    complete_document_batch(count, WIFEXITED(status) ? WEXITSTATUS(status) : XdgCli::LaunchError);
                }
                continue;
            }
            auto opener = std::find(openers_.begin(), openers_.end(), pid);
            if (opener != openers_.end()) {
                openers_.erase(opener);
                if (WIFEXITED(status) && WEXITSTATUS(status) == DocumentLaunch::stale_result)
                    report_stale_result();
                else if (!WIFEXITED(status) || WEXITSTATUS(status))
                    panel_.report("Could not open folder or document", "Nie można otworzyć folderu lub dokumentu");
                continue;
            }
            if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
                panel_.report("The application could not be started",
                              "Nie udało się uruchomić aplikacji");
        }
    }

    Application &app_;
    session_settings_t active_, saved_{};
    SessionOverride selection_;
    int ready_fd_;
    std::vector<pid_t> openers_;
    ScreenPower power_;
    Atom region_atom_{};
    Atom activation_atom_{}, retry_atom_{};
    SzpontSession::ActiveProfile activation_{};
    uint32_t retry_sequence_{};
    const bool system_only_{session_system_only() != 0};
    bool session_applied_{}, account_active_{}, active_known_{true};
    int session_fd_{-1};
    unsigned session_ticks_{};
    uint64_t session_generation_{};
    TimerId session_timer_{};
    std::shared_ptr<SessionProfile> session_job_;
    bool refresh_pending_{};
    Atom display_atom_{};
    Atom recovery_atom_{}, confirm_atom_{};
    DisplayRecoveryStatus recovery_status_{};
    DisplayRecovery recovery_{};
    std::set<decltype(std::declval<DisplayProfile>().revision({}))> reviewed_;
    std::unique_ptr<DisplayProfile> rejected_profile_;
    Modes rejected_snapshot_;
    std::unique_ptr<SzpontUI::Window> display_prompt_;
    std::shared_ptr<DisplayReview> display_review_;
    Modes settling_modes_;
    unsigned display_ticks_{};
    unsigned profile_retries_{};
    Window_X11 trial_owner_{};
    unsigned trial_serial_{};
    TimerId trial_timer_{};
    std::chrono::steady_clock::time_point trial_until_{};
    std::vector<DisplayChange> trial_changes_;
    Modes trial_targets_;
    bool trial_group_{};
    std::unique_ptr<DisplayProfile> trial_profile_;
    std::vector<DisplayMode> trial_modes_;
    Size trial_size_{};
    std::string topology_;
    bool safe_display_{};
    bool settling_{};
    std::chrono::steady_clock::time_point settle_at_{};
    X11Backend &backend_;
    ClipboardManager clipboard_;
    Size size_;
    ConfigSources sources_;
    DesktopConfig base_, config_;
    bool explicit_alignment_{true};
    int config_fd_{-1};
    unsigned config_ticks_{};
    TimerId config_timer_{};
    std::shared_ptr<ConfigScan> config_scan_;
    std::vector<std::string> missing_roots_;
    unsigned fallback_ticks_{};
    int notify_fd_{-1};
    TimerId maintenance_{}, scan_timer_{};
    bool retry_scan_{}, menu_ready_{}, catalog_ready_{}, autostarted_{}, manual_startup_{};
    std::shared_ptr<CatalogScan> pending_startup_;
    std::set<std::string> started_ids_, skipped_ids_, requested_ids_, attempted_ids_;
    bool discover_pending_{true};
    std::map<std::string, StartupFailure> startup_failures_;
    std::shared_ptr<StartupDisable> disable_job_;
    std::unique_ptr<SzpontUI::Window> startup_prompt_;
    std::shared_ptr<StartupReview> startup_dialog_;
    AutostartTimeline timeline_;
    TimerId startup_timer_{};
    unsigned startup_retries_{};
    std::chrono::steady_clock::time_point startup_retry_{};
    std::shared_ptr<CatalogScan> scan_;
    AppCatalog apps_{std::make_shared<const std::vector<XdgApp>>()};
    WindowManager wm_;
    WallpaperManager wallpaper_;
    PanelWindow panel_;
    LauncherWindow launcher_;
    std::shared_ptr<FilePicker> picker_;
    size_t export_bytes_{}, export_serial_{};
    bool export_image_{}, publication_invalid_{}, retry_recovery_{};
    std::unique_ptr<ClipboardDocumentExport> export_job_;
    TimerId export_timer_{};
    const uid_t publication_uid_{geteuid()};
    const pid_t publication_sid_{getsid(0)};
    const std::string publication_home_{getenv("HOME") ? getenv("HOME") : ""};
    struct DocumentRequest {
        DocumentSearch::Selection selection;
        bool parent{};
        std::optional<LauncherWindow::SearchCriteria> search;
        size_t next{};
        bool launched{}, failed{}, stale{};
        bool clipboard{};
        size_t skipped{}, clipboard_failures{}, clipboard_conflicts{};
    };
    std::deque<DocumentRequest> documents_;
    pid_t document_pid_{};
    size_t document_count_{};
    TimerId document_timer_{};
    uint64_t clipboard_files_serial_{};
    std::shared_ptr<const X11Backend::SelectionData> clipboard_files_offer_;
    std::shared_ptr<ClipboardFilesJob> clipboard_files_job_;
    std::unique_ptr<CollectionWindow> collection_;
    std::shared_ptr<CollectionJob> collection_job_;
    pid_t collection_pid_{};
    std::string collection_path_;
    LaunchHistory history_;
    std::optional<std::chrono::steady_clock::time_point> history_deadline_;
    bool leave_history_{};
    std::optional<std::chrono::steady_clock::time_point> search_deadline_;
    bool leave_searches_{};
    bool leave_project_{};
    std::optional<std::chrono::steady_clock::time_point> clipboard_deadline_;
    bool leave_clipboard_{};
    std::shared_ptr<PinJob> pin_job_;
    std::vector<PinIntent> pin_edits_;
    std::optional<PinIntent> last_pin_;
    bool pins_pending_{};
    bool pin_conflict_{}, leave_pins_{};
    ProfileSave pin_result_{ProfileSave::Saved};
    std::optional<std::chrono::steady_clock::time_point> pin_deadline_;
    int pin_delay_{1};
    std::chrono::steady_clock::time_point pin_retry_{};
    std::vector<std::string> recent_launches_, early_shortcuts_;
    SessionMenu session_;
    LogoutWindow remaining_;
    std::unique_ptr<SzpontUI::Window> pin_prompt_;
    std::shared_ptr<DialogPanel> pin_dialog_;
    std::unique_ptr<SzpontUI::Window> placement_prompt_;
    std::shared_ptr<PlacementExitDialog> placement_dialog_;
    std::unique_ptr<SzpontUI::Window> install_prompt_;
    std::shared_ptr<DialogPanel> install_dialog_;
    Rect workarea_;
    int panel_height_{0};
    std::vector<pid_t> children_;
    ConnectionId theme_connection_{0}, profile_connection_{0};
    Logout logout_{Logout::Idle};
    bool install_after_logout_{};
    std::optional<std::chrono::steady_clock::time_point> placement_deadline_;
    SessionMenu::Action logout_action_{SessionMenu::Action::Logout};
    uint64_t decision_revision_{};
    TimerId deadline_{0}, review_timer_{0};
};

} // namespace

int main(int argc, char **argv) {
    int ready_fd = desktop_take_ready_fd();
    if (argc >= 2 && std::string(argv[1]) == "--launch-file") {
        if (ready_fd >= 0) close(ready_fd);
        if (argc != 3 && argc != 4) {
            fprintf(stderr, "Usage: szpontdesktop --launch-file ENTRY.desktop [DOCUMENT]\n");
            return 2;
        }
        // This entry point has no event loop to retry a concurrent save.
        // XdgApp resolves a live desktop snapshot itself, including rollback.
        for (int attempt = 0; !getenv(SzpontSession::activation_env); ++attempt) {
            if (attempt) usleep(20000);
            SessionProfile profile(0);
            profile.load();
            if (!profile.busy) {
                session_apply_overrides(&profile.settings);
                if (activate_session_settings(&profile.settings)) return 1;
                break;
            }
            if (attempt == 50) {
                fputs("[szpontdesktop] Session settings are busy. Try again.\n", stderr);
                return 1;
            }
        }
        auto app = SzpontDesktop::XdgRegistry::load_entry(argv[2]);
        auto config = SzpontDesktop::DesktopConfig::load();
        if (app.launch(config.terminal, argc == 4 ? argv[3] : "") > 0) return 0;
        perror(argv[2]);
        return 1;
    }
    setpgid(0, 0);
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    // The greeter appends one-shot options after any positional X display.
    bool safe_display = false, skip_autostart = false;
    SessionOverride selection;
    while (argc > 1) {
        if (!strcmp(argv[argc - 1], "--safe-display")) safe_display = true;
        else if (!strcmp(argv[argc - 1], "--skip-autostart")) skip_autostart = true;
        else if (!strncmp(argv[argc - 1], SessionOverride::prefix, sizeof(SessionOverride::prefix) - 1)) {
            if (selection) return 2;
            selection = SessionOverride::parse(argv[argc - 1]);
            if (!selection) return 2;
        } else break;
        argv[--argc] = nullptr;
    }
    // Fixed overrides inherited by a long-lived launcher would eclipse future
    // X11 publications. Only the isolated system session needs those variables.
    if (unsetenv(SESSION_LANG_ENV) || unsetenv(SESSION_LAYOUT_ENV) || unsetenv(SESSION_ZONE_ENV)) return 1;
    auto baseline = session_system_settings();
    if (selection && session_system_only() && !selection.export_fixed()) return 1;
    // Seed widgets before construction, including accounts with no profile
    // directory to monitor. Keep the system baseline intact for rollback.
    auto initial = selection.effective(baseline);
    if (activate_session_settings(&initial)) return 1;
    SzpontDesktop::set_shell_language(getenv("LANG"));
    const char *display = argc > 1 ? argv[1] : getenv("DISPLAY");
    if (!display || !*display) display = ":0";
    setenv("DISPLAY", display, 1);
    setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 0);
    setenv("XDG_SESSION_TYPE", "x11", 0);

    SzpontUI::Application app(argc, argv, false);
    auto &backend = SzpontUI::X11Backend::instance();
    if (!backend.display()) return 1;
    DesktopSession session(app, backend, baseline, ready_fd, selection);
    if (!session.initialize(safe_display, skip_autostart)) {
        fputs("[szpontdesktop] Could not claim the X11 root window.\n", stderr);
        return 1;
    }
    int result = app.exec();
    session.finish();
    return result;
}
