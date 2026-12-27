/*
 * Szpont Experience graphical session
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <fcntl.h>
#include "Config.hpp"
#include "ClipboardManager.hpp"
#include "LaunchHistory.hpp"
#include "Shell.hpp"
#include "Wallpaper.hpp"
#include "WindowManager.hpp"
#include "XdgApp.hpp"
#include <SzpontSession/install_session.h>
#include <SzpontSession/login_session.h>
#include <SzpontSession/session_settings.h>
#include <X11/extensions/dpms.h>
#include <X11/keysym.h>
#include <deque>
#include <set>
#include <utility>
#include <atomic>
#include <cstring>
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

// Keep the shared lock through X11 verification: a writer may already have
// installed a new keymap while its session.conf is still being staged.
struct SessionProfile {
    int directory{-1};
    session_settings_t settings{};
    bool rejected{}, busy{};

    SessionProfile(const SessionProfile &) = delete;
    SessionProfile &operator=(const SessionProfile &) = delete;
    ~SessionProfile() { if (directory >= 0) close(directory); }

    SessionProfile() {
        if (session_system_only()) {
            settings = session_system_settings();
            return;
        }
        const char *home = getenv("HOME");
        directory = session_lock_profile(home, LOCK_SH);
        int error = errno;
        if (directory >= 0) {
            session_update_t update;
            if (!session_begin_profile(home, directory, &update, &settings)) {
                if (update.base.filesystem) return;
                error = ENOENT;
            } else error = errno;
        }
        busy = error == EAGAIN || error == EINTR || error == EBUSY;
        if (busy) return;
        rejected = error != ENOENT;
        settings = session_system_settings();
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
        if (minutes == applied_) return Result::Applied;
        if (!captured_) {
            int event, error;
            if (!DPMSQueryExtension(display, &event, &error) || !DPMSCapable(display))
                return Result::Unsupported;
            if (!original_.read(display)) return Result::Failed;
            captured_ = true;
        }
        Policy before = original_;
        if (applied_ >= 0 && !before.read(display)) return Result::Failed;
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

class DisplayProfile {
    static constexpr const char *leaf = ".szpontos-display";
    static constexpr const char *header = "SzpontDisplay 3\n";
    static constexpr const char *v2 = "SzpontDisplay 2\n";
    static constexpr size_t limit = 16;
    struct Entry { std::string id, key, topology; };
    std::vector<Entry> entries_;

    static size_t output_length(const std::string &key) {
        if (key.empty() || key.size() >= 1024 || key.find_first_of("\r\n\t\0", 0, 4) != std::string::npos) return 0;
        size_t end = key.size();
        for (int i = 0; i < 11; ++i) {
            auto space = key.rfind(' ', end - 1);
            if (!space || space == std::string::npos || space + 1 == end || end - space > 21) return 0;
            for (size_t j = space + 1; j < end; ++j) if (key[j] < '0' || key[j] > '9') return 0;
            end = space;
        }
        return end;
    }

    bool parse() {
        if (original_.empty()) return true;
        bool old = !original_.compare(0, strlen(v2), v2);
        if (!old && original_.compare(0, strlen(header), header)) {
            if (!output_length(original_)) return false;
            entries_.push_back({"legacy", original_, "-"});
            return true;
        }
        for (size_t pos = strlen(old ? v2 : header); pos < original_.size();) {
            auto end = original_.find('\n', pos), tab = original_.find('\t', pos);
            if (entries_.size() == limit || end == std::string::npos || tab >= end) return false;
            std::string topology = "-"; // Unbound v2 or single-key entry.
            if (!old) {
                topology = original_.substr(pos, tab - pos);
                if (topology != "-" && (topology.empty() || topology.size() > 20 ||
                    topology.find_first_not_of("0123456789") != std::string::npos)) return false;
                pos = tab + 1;
                tab = original_.find('\t', pos);
                if (tab >= end) return false;
            }
            Entry entry{original_.substr(pos, tab - pos), original_.substr(tab + 1, end - tab - 1), topology};
            auto &id = entry.id;
            if (id != "legacy" && (id.size() < 2 || id.size() > 21 || (id[0] != 'E' && id[0] != 'F') ||
                id.find_first_not_of("0123456789", 1) != std::string::npos)) return false;
            if ((id == "legacy" && topology != "-") || !output_length(entry.key)) return false;
            entries_.push_back(std::move(entry));
            pos = end + 1;
        }
        return !entries_.empty();
    }
    std::string home_, path_, original_;
    int dir_{-1};
    file_version_t parent_{}, before_{};

    static bool same_object(const file_version_t &a, const file_version_t &b) {
        return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode && a.generation == b.generation;
    }

    bool attached() const {
        file_version_t now{};
        struct stat st{};
        return !szpont_lversion(home_.c_str(), &now) && same_object(parent_, now) &&
               !fstat(dir_, &st) && S_ISDIR(st.st_mode) && st.st_uid == geteuid();
    }

    bool matches(const file_version_t &expected) const {
        file_version_t now{};
        if (!attached()) return false;
        if (szpont_lversion(path_.c_str(), &now)) return !expected.filesystem && errno == ENOENT;
        return same_object(now, expected) && now.changes == expected.changes;
    }

    static bool sync_fd(int fd) {
        int rc;
        do { rc = fsync(fd); } while (rc && errno == EINTR);
        return !rc;
    }

    // Only refresh the directory counter: other settings may have been saved
    // in HOME during the preview. Never refresh the expected file version.
    int publish(const std::string &from, const file_version_t &source, const file_version_t *target) const {
        for (int i = 0; i < 4; ++i) {
            auto epoch = szpont_tree_epoch();
            file_version_t current{};
            if (!attached() || fversion(dir_, &current) || !same_object(parent_, current)) return EAGAIN;
            if (!szpont_publish_sibling(from.c_str(), target ? path_.c_str() : nullptr, &source,
                    target && target->filesystem ? target : nullptr, &current, epoch)) return 0;
            int error = errno;
            if (error != EAGAIN || epoch == szpont_tree_epoch()) return error;
        }
        return EAGAIN;
    }

    int replace(const std::string &data, const file_version_t &expected, file_version_t &staged,
                const std::function<bool()> &valid) const {
        std::string name;
        int fd = -1;
        for (int i = 0; i < 16; ++i) {
            unsigned char random[12];
            if (getentropy(random, sizeof(random))) return errno;
            name = ".display-";
            for (auto b : random) name += "0123456789abcdef"[b & 15];
            fd = openat(dir_, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
            if (fd >= 0 || errno != EEXIST) break;
        }
        if (fd < 0) return errno;
        auto temp = home_ + "/" + name;
        int error = 0;
        for (size_t pos = 0; pos < data.size();) {
            auto n = write(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { error = EIO; break; }
            pos += n;
        }
        if (!error && !sync_fd(fd)) error = EIO;
        if (fversion(fd, &staged) || !staged.filesystem) error = EIO;
        if (close(fd)) error = EIO;
        if (!error && valid && !valid()) error = ECANCELED;
        if (!error) error = publish(temp, staged, &expected);
        if (error && staged.filesystem) publish(temp, staged, nullptr);
        return error;
    }

public:
    DisplayProfile() = default;
    DisplayProfile(const DisplayProfile &) = delete;
    ~DisplayProfile() { if (dir_ >= 0) close(dir_); }
    const DisplayMode *preferred(const std::vector<DisplayMode> &modes, const DisplayMode &current) const {
        // Newest confirmation wins across all outputs sharing a CRTC.
        for (auto &entry : entries_) {
            if (entry.topology != current.topology_id) continue;
            for (auto &mode : modes)
                if (mode.crtc == current.crtc && mode.monitor_id == entry.id && mode.key == entry.key) return &mode;
        }
        return nullptr;
    }
    bool unchanged() const { return matches(before_); }

    bool capture() {
        if (session_system_only()) return false;
        auto home = getenv("HOME");
        if (!home || *home != '/' || strlen(home) + sizeof("/.display-000000000000") > 256) return false;
        home_ = home;
        path_ = home_ + "/" + leaf;
        dir_ = open(home, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (dir_ < 0 || fversion(dir_, &parent_) || !attached()) return false;
        struct stat st{};
        if (lstat(path_.c_str(), &st)) return errno == ENOENT && matches(before_);
        if (!S_ISREG(st.st_mode)) return false;
        int fd = openat(dir_, leaf, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return false;
        char bytes[limit * 1070 + 32];
        bool ok = !fversion(fd, &before_) && before_.filesystem && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
                  st.st_uid == geteuid() && st.st_nlink == 1 && !(st.st_mode & 0022) &&
                  st.st_size >= 0 && st.st_size < off_t(sizeof(bytes));
        size_t used = 0;
        while (ok && used < sizeof(bytes)) {
            auto n = read(fd, bytes + used, sizeof(bytes) - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) { ok = n == 0; break; }
            used += n;
        }
        if (close(fd) || !ok || used != size_t(st.st_size) || !matches(before_)) return false;
        original_.assign(bytes, used);
        return parse();
    }

    bool migrate(const std::vector<DisplayMode> &modes, const std::function<bool()> &valid) {
        // Bind old approvals once, only on the original connector with the
        // exact timings. Preserve entries for devices that are still absent.
        bool changed = false;
        for (auto &entry : entries_) {
            if (entry.topology != "-") continue;
            for (auto &m : modes) {
                if (m.key != entry.key || (entry.id != "legacy" && entry.id != m.monitor_id)) continue;
                entry.id = m.monitor_id;
                entry.topology = m.topology_id;
                changed = true;
                break;
            }
        }
        return !changed || save(valid) == DisplayReply::Kept;
    }

    DisplayReply commit(const DisplayMode &mode, const std::vector<DisplayMode> &snapshot,
                        const std::function<bool()> &valid) {
        if (!output_length(mode.key) || mode.monitor_id.empty() || mode.topology_id.empty()) return DisplayReply::SaveFailed;
        entries_.erase(std::remove_if(entries_.begin(), entries_.end(), [&](const Entry &entry) {
            if (entry.topology != "-" && entry.topology != mode.topology_id) return false;
            return std::any_of(snapshot.begin(), snapshot.end(), [&](const DisplayMode &peer) {
                return peer.current && peer.crtc == mode.crtc && (entry.id == peer.monitor_id || entry.id == "legacy") &&
                       !entry.key.compare(0, output_length(entry.key), peer.name);
            });
        }), entries_.end());
        entries_.insert(entries_.begin(), Entry{mode.monitor_id, mode.key, mode.topology_id});
        if (entries_.size() > limit) entries_.pop_back();
        return save(valid);
    }

private:
    DisplayReply save(const std::function<bool()> &valid) {
        if (!matches(before_)) return DisplayReply::ProfileConflict;
        std::string data = header;
        for (auto &entry : entries_) data += entry.topology + "\t" + entry.id + "\t" + entry.key + "\n";
        file_version_t ours{};
        int error = replace(data, before_, ours, valid);
        if (error == ECANCELED) return DisplayReply::Rejected;
        if (error) return error == EEXIST || error == EAGAIN || !matches(before_)
            ? DisplayReply::ProfileConflict : DisplayReply::SaveFailed;

        bool synced = sync_fd(dir_);
        bool active = synced && valid();
        if (!matches(ours)) return DisplayReply::ProfileConflict;
        if (active) {
            before_ = ours;
            original_ = std::move(data);
            return DisplayReply::Kept;
        }

        // Rename succeeded. Compensate only against the exact staged version,
        // including when the original entry was absent.
        file_version_t restored{};
        error = before_.filesystem ? replace(original_, ours, restored, {}) : publish(path_, ours, nullptr);
        if (error && !matches(ours)) return DisplayReply::ProfileConflict;
        if (error) return synced ? DisplayReply::RollbackFailed : DisplayReply::SyncUncertain;
        bool undo_synced = sync_fd(dir_);
        if (!matches(restored)) return DisplayReply::ProfileConflict;
        return synced && undo_synced ? DisplayReply::Rejected : DisplayReply::SyncUncertain;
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
    int startup_notify{-1}, startup_error{};
    std::vector<XdgApp> autostart;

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
                auto apps = XdgRegistry::scan_menu([&job](const auto &path) { return job.observe(path); });
                if (!job.cancelled) job.result = std::make_shared<const std::vector<XdgApp>>(std::move(apps));
            }
            if (job.include_autostart && !job.cancelled) {
                job.startup_notify = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
                job.autostart = XdgRegistry::scan_autostart(job.startup_error,
                    [&job](const auto &path) { return job.observe_startup(path); });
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
    DesktopSession(Application &app, X11Backend &backend, const session_settings_t &baseline)
        : app_(app), active_(baseline), backend_(backend), clipboard_(app, backend), size_(backend.screen_size()),
          wm_(backend.display(), backend.screen(), backend.root_window()),
          wallpaper_(backend.display(), backend.root_window(), backend.screen()),
          panel_(wm_), launcher_(apps_), session_(clipboard_), remaining_(wm_) {}

    ~DesktopSession() {
        app_.cancel_timer(document_timer_);
        if (history_.fd >= 0) app_.unwatch_fd(history_.fd);
        clipboard_.on_history_changed = {};
        app_.cancel_timer(maintenance_);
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

    bool initialize() {
        if (!wm_.initialize()) return false;
        clipboard_.initialize();
        display_atom_ = XInternAtom(backend_.display(), X11Backend::display_atom, False);
        load_display(backend_.display_modes());
        size_ = root_size();
        if (size_.width <= 0 || size_.height <= 0) size_ = backend_.screen_size();
        backend_.on_display_change = [this] { display_changed(); };
        region_atom_ = XInternAtom(backend_.display(), X11Backend::session_settings_atom, False);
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
                session_.open(workarea_, panel_.panel_right_x());
                panel_.set_session_active(true);
            }
        };
        launcher_.on_launch = [this](const XdgApp &app) { launch(app); };
        history_.changed = [this, previous = ProfileSave::Saved](const auto &ids, ProfileSave status) mutable {
            launcher_.set_recent(ids);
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
            } else {
                fputs("[szpontdesktop] Launch history update failed; retrying.\n", stderr);
                panel_.report("History unavailable, retrying…", "Historia niedostępna, ponawiam…");
            }
        };
        if (history_.fd >= 0) app_.watch_fd(history_.fd, [this] { history_.poll(); });
        history_.refresh();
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
        launcher_.on_document = [this](const DocumentLaunch::File &file, bool open_parent) {
            panel_.set_launcher_active(false);
            if (logout_ != Logout::Idle) return;
            documents_.push_back({{file}, open_parent});
            open_next_document();
        };
        panel_.on_launch = [this](const XdgApp &app) { launch(app); };
        launcher_.on_action = panel_.on_action = [this](std::string id, std::string action) {
            launch_action(id, action);
        };
        panel_.on_pin = [this](const std::string &id, bool pin) { pin_app(id, pin); };
        session_.on_settings = [this]() { launch("szpontsettings"); };
        clipboard_.on_history_changed = [this] { session_.refresh_history(); };
        session_.on_copy = [this](size_t index) {
            panel_.set_session_active(false);
            if (!clipboard_.publish(index, panel_.backend_handle()))
                panel_.report("Could not copy clipboard entry.", "Nie udało się skopiować wpisu schowka.");
            restore_focus();
        };
        session_.on_logout = [this](SessionMenu::Action action) { logout(action); };
        wm_.on_toggle_app_menu = [this]() { toggle_launcher(); };
        wm_.on_session_exit_requested = [this]() { logout(); };
        wm_.on_quick_launch = [this](int index) {
            const char *apps[] = {"szponter", "szponterm", "szpontview", "szpontmon"};
            if (index >= 0 && index < 4) launch(apps[index]);
        };
        backend_.set_raw_event_filter([this](const void *native) {
            const auto &event = *static_cast<const XEvent *>(native);
            if (clipboard_.handle_event(event)) return true;
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == display_atom_ && event.xclient.format == 32) {
                display_request(event.xclient);
                return true;
            }
            if (trial_owner_ && ((event.type == DestroyNotify && event.xdestroywindow.window == trial_owner_) ||
                                (event.type == UnmapNotify && event.xunmap.window == trial_owner_)))
                end_trial(false);
            if (event.type == ClientMessage && event.xclient.window == backend_.root_window() &&
                event.xclient.message_type == region_atom_ && event.xclient.format == 32) {
                // The event is only an invalidation: never trust settings from another X client.
                refresh_session();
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
                if (handle && event.type == KeyPress && (event.xkey.state & Mod1Mask)) {
                    auto key = XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0);
                    if ((key == XK_F4 || key == XK_w) && picker_focused()) {
                        picker_->close();
                        return true;
                    }
                }
            }
            // The WM grabs Super on the root. Let it consume the chord first
            // so releasing Super doesn't also toggle the launcher.
            bool handled = wm_.handle_event(event);
            if (!event.xany.send_event && (event.type == KeyPress || event.type == KeyRelease) &&
                event.xkey.window == backend_.root_window()) {
                auto key = XLookupKeysym(const_cast<XKeyEvent *>(&event.xkey), 0);
                if (key == XK_Super_L || key == XK_Super_R) super_down_ = event.type == KeyPress;
                else if (handled && super_down_ && key == XK_o && event.type == KeyPress &&
                         !(event.xkey.state & (ControlMask | ShiftMask | Mod1Mask))) pick_documents();
            }
            return handled;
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
        refresh_session();
        if (!scan_timer_) start_scan();
        maintenance_ = app_.set_interval(1000, [this]() {
            // Release the X window outside the close / on_paths signal stack.
            if (picker_ && !picker_->is_visible()) picker_.reset();
            history_.poll();
            if (config_scan_ && config_scan_->done) complete_config();
            if (!config_scan_ && !config_timer_ && ++config_ticks_ >= 5) start_config();
            // A withdrawn frame or a missed RandR notification must also abort the trial.
            if (trial_owner_ || recovery_.pending || settling_ || ++display_ticks_ >= 5) display_changed();
            if (scan_ && scan_->done) complete_scan();
            if (!scan_ && !scan_timer_) {
                for (const auto &path : missing_roots_) {
                    struct stat st{};
                    if (!stat(path.c_str(), &st) && S_ISDIR(st.st_mode)) { retry_scan_ = true; break; }
                }
                if (retry_scan_ || (fallback_ticks_ && !--fallback_ticks_)) start_scan();
                else if (startup_due()) start_scan(!menu_ready_);
            }
            if (refresh_pending_) refresh_session();
            panel_.update_time();
            reap();
        });
        puts("[szpontdesktop] Szpont Experience Desktop Environment ready.");
        fflush(stdout);
        return true;
    }

    void finish() {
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
        history_.finish();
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

    void retry_startup(int error) {
        stop_startup();
        if (!startup_delay_) {
            fprintf(stderr, "[szpontdesktop] Autostart incomplete (errno %d); retrying.\n", error);
            panel_.report("Autostart incomplete, retrying…", "Niepełny autostart, ponawiam…");
        }
        startup_delay_ = std::min(30, startup_delay_ ? startup_delay_ * 2 : 1);
        startup_retry_ = std::chrono::steady_clock::now() + std::chrono::seconds(startup_delay_);
    }

    // Yield to input and logout between starts. A rescan always resolves the
    // remaining IDs afresh, never replaying a previously accepted command.
    void next_startup() {
        startup_timer_ = 0;
        if (!pending_startup_ || logout_ != Logout::Idle || refresh_pending_) return stop_startup();
        auto &job = *pending_startup_;
        if (job.startup_changed()) return retry_startup(EAGAIN);
        while (startup_index_ < job.autostart.size()) {
            const auto &app = job.autostart[startup_index_++];
            if (started_ids_.count(app.id)) continue;
            launch(app, false);
            if (!started_ids_.count(app.id) && !job.startup_error) job.startup_error = EIO;
            startup_timer_ = app_.set_timeout(10, [this] { next_startup(); });
            return;
        }
        if (job.startup_error) return retry_startup(job.startup_error);
        autostarted_ = true;
        started_ids_.clear();
        stop_startup();
    }

    void start_scan(bool include_menu = true) {
        bool startup = startup_due();
        scan_ = CatalogScan::start(include_menu, startup);
        retry_scan_ = include_menu && !scan_;
        if (!scan_ && startup) retry_startup(EAGAIN);
        if (scan_) app_.watch_fd(scan_->fd, [this] { complete_scan(); });
    }

    void complete_scan() {
        if (!scan_ || !scan_->done) return;
        if (refresh_pending_) refresh_session();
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
        if (job->cancelled) return invalidate_catalog();
        if (job->include_menu && !job->result) {
            retry_scan_ = true;
            if (job->include_autostart && startup_due()) retry_startup(ENOMEM);
            return;
        }
        if (job->result) {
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
            for (const auto &command : config_.autostart)
                if (!started_ids_.count(command)) launch(command, false);
        }
        if (job->include_autostart) {
            pending_startup_ = std::move(job);
            startup_index_ = 0;
            next_startup();
        }
    }

    bool apply_input(const session_settings_t &profile) {
        // Changing the keymap may reset both the repeat switch and XKB timings.
        const char *layout = session_layout(&profile);
        bool mapped = backend_.keyboard_layout() == layout || backend_.set_keyboard_layout(layout);
        const auto &input = profile.input;
        return backend_.set_input_controls({input.repeat != 0, input.acceleration, 1, input.threshold,
                                            input.delay_ms, session_repeat_interval(input)}) && mapped;
    }

    void refresh_session() {
        // The catalog reader uses getenv() for localized names. Finish its
        // snapshot before changing LANG, then discard it if the language changed.
        if (scan_ && !scan_->done) {
            refresh_pending_ = true;
            return;
        }
        SessionProfile candidate;
        refresh_pending_ = candidate.busy;
        if (refresh_pending_) return;
        const auto &profile = candidate.settings;
        bool input = apply_input(profile);
        bool region = input && !activate_session_settings(&profile);
        using Result = ScreenPower::Result;
        auto power = region ? power_.apply(backend_.display(), profile.dpms_minutes) : Result::Failed;
        if (power == Result::Failed || power == Result::RestoreFailed) {
            // Settings can install the candidate before notifying us. The live
            // server is therefore not a snapshot of our last committed profile.
            bool restored = apply_input(active_);
            if (input && activate_session_settings(&active_)) restored = false;
            if (!restored || power == Result::RestoreFailed)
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
            return;
        }

        bool language_changed = strcmp(active_.lang, profile.lang) != 0;
        active_ = profile;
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
            } else if (old.output == target.output) {
                if (now->key != target.key) return false;
                selected = true;
            }
        }
        return selected && count == size_t(std::count_if(after.begin(), after.end(), [](const auto &m) { return m.current; }));
    }

    bool restore_display(const DisplayMode &previous, const std::vector<DisplayMode> &before) {
        auto modes = backend_.display_modes();
        if (std::any_of(modes.begin(), modes.end(), [&](const auto &m) {
                return m.key == previous.key && same_route(m, previous);
            })) {
            if (backend_.restore_mode(previous)) return true;
            // Even a failed resize can invalidate the old RandR timestamp.
            modes = backend_.display_modes();
        }
        // Re-resolve surviving clones after hotplug. Reused XIDs alone do
        // not prove that a new panel participated in the original preview.
        auto original = [&](const DisplayMode &peer) {
            return std::any_of(before.begin(), before.end(), [&](const auto &old) {
                return old.current && old.crtc == previous.crtc && old.monitor_id == peer.monitor_id &&
                       old.key == peer.key;
            });
        };
        for (const auto &m : modes) {
            if (!original(m)) continue;
            if (m.current) return !same_route(m, previous) || root_size() == previous.framebuffer;
            bool surviving = std::all_of(m.outputs.begin(), m.outputs.end(), [&](auto id) {
                return std::any_of(modes.begin(), modes.end(), [&](const auto &peer) {
                    return peer.output == id && peer.mode == m.mode && original(peer);
                });
            });
            if (surviving) {
                DisplayMode ignored;
                return backend_.change_mode(m, ignored);
            }
        }
        return false;
    }

    static std::string topology(const std::vector<DisplayMode> &modes) {
        return modes.empty() ? std::string{} : modes.front().topology_id;
    }

    bool snapshot_valid(const std::vector<DisplayMode> &expected) const {
        auto now = backend_.display_modes();
        // Losing a rollback mode matters even if the active CRTC hasn't changed.
        return !now.empty() && std::equal(now.begin(), now.end(), expected.begin(), expected.end(),
            [](const auto &a, const auto &b) {
                return same_route(a, b) && a.mode == b.mode && a.config_time == b.config_time &&
                       a.key == b.key && a.current == b.current && a.framebuffer == b.framebuffer;
            });
    }

    void load_display(std::vector<DisplayMode> modes) {
        auto observed = topology(modes);
        auto now = std::chrono::steady_clock::now();
        // Ignore modeset timestamps, framebuffer sizes and volatile XIDs.
        // Consume each settled topology once, even if the driver rejects it.
        if (observed != topology_) {
            topology_ = std::move(observed);
            settling_ = !topology_.empty();
            settle_at_ = now + std::chrono::milliseconds(400);
            return;
        }
        if (!settling_ || now < settle_at_) return;
        settling_ = false;
        DisplayProfile profile;
        if (!profile.capture() || !profile.migrate(modes, [&] { return snapshot_valid(modes); })) return;
        std::vector<XID> handled;
        auto initial = modes;
        for (auto &output : initial) {
            if (!output.current || std::find(handled.begin(), handled.end(), output.crtc) != handled.end()) continue;
            auto *target = profile.preferred(modes, output);
            if (!target) continue;
            handled.push_back(output.crtc);
            if (target->current) continue;
            if (!profile.unchanged()) return;
            DisplayMode previous;
            if (!backend_.change_mode(*target, previous)) {
                fputs("[szpontdesktop] Saved display mode rejected\n", stderr);
                return;
            }
            auto after = backend_.display_modes();
            if (!applied(modes, *target, after) || !profile.unchanged()) {
                if (!restore_display(previous, modes)) fputs("[szpontdesktop] Failed to restore display mode\n", stderr);
                return;
            }
            modes = std::move(after);
        }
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
            if (recovered) topology_.clear();
            if (recovery_.snapshot_valid) load_display(std::move(modes));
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
        for (auto &m : modes) {
            if (m.output != uint32_t(data[2]) || m.mode != uint32_t(data[3]) ||
                m.config_time != uint32_t(data[4])) continue;
            auto profile = std::make_unique<DisplayProfile>();
            if (!profile->capture()) return reply(owner, serial, DisplayReply::SaveFailed);
            if (!backend_.change_mode(m, previous_)) break;
            previous_modes_.clear();
            for (const auto &old : modes) if (old.current) previous_modes_.push_back(old);
            trial_profile_ = std::move(profile);
            trial_owner_ = owner;
            trial_serial_ = serial;
            trial_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            trial_timer_ = app_.set_timeout(15000, [this, owner, serial] {
                if (trial_owner_ == owner && trial_serial_ == serial) end_trial(false);
            });
            trial_modes_ = backend_.display_modes();
            if (!applied(modes, m, trial_modes_) || !display_owner(owner) ||
                std::none_of(trial_modes_.begin(), trial_modes_.end(), [this](const auto &mode) {
                    return mode.key == previous_.key && same_route(mode, previous_);
                })) return end_trial(false);
            trial_mode_ = m;
            topology_ = topology(trial_modes_);
            settling_ = false;
            trial_size_ = m.framebuffer;
            refresh_geometry();
            wm_.activate_window(client);
            return reply(owner, serial, DisplayReply::Preview);
        }
        reply(owner, serial, DisplayReply::Rejected);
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
        if (keep) result = trial_valid() ? trial_profile_->commit(trial_mode_, trial_modes_, [this] { return trial_valid(); })
                                         : DisplayReply::Rejected;
        if (result != DisplayReply::Kept && !restore_display(previous_, previous_modes_)) {
            topology_.clear();
            recovery_.pending = true;
            if (result == DisplayReply::Reverted || result == DisplayReply::Rejected || result == DisplayReply::SaveFailed)
                result = DisplayReply::RestoreFailed;
            panel_.report("Previous display mode unavailable",
                          "Poprzedni tryb ekranu jest niedostępny");
        }
        refresh_geometry();
        reply(trial_owner_, trial_serial_, result);
        trial_owner_ = None;
        trial_profile_.reset();
        previous_modes_.clear();
        trial_modes_.clear();
    }

    void apply_appearance() {
        config_ = base_;
        config_.apply(ThemeManager::instance().appearance(), explicit_alignment_);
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
        if (picker_ && picker_->is_visible()) layout_picker();
        if (launcher_.is_visible()) launcher_.open(workarea_, panel_.launcher_anchor_x());
        if (session_.is_visible()) session_.open(workarea_, panel_.panel_right_x());
        if (remaining_.is_visible()) remaining_.present(workarea_, false);
    }

    void refresh_panel() {
        panel_.refresh(size_, config_, apps_);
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
        picker_->set_title(shell_text("Open document", "Otwórz dokument"));
        Size size{std::min(workarea_.width, ui_px(720)), std::min(workarea_.height, ui_px(552))};
        if (picker_->size() != size) picker_->resize(size);
        picker_->set_position({workarea_.x + (workarea_.width - size.width) / 2,
                               workarea_.y + (workarea_.height - size.height) / 2});
    }

    void pick_documents() {
        if (logout_ != Logout::Idle) return show_remaining(true);
        launcher_.dismiss();
        session_.dismiss();
        panel_.set_launcher_active(false);
        panel_.set_session_active(false);
        if (picker_ && picker_->is_visible()) return focus_popup(*picker_);
        picker_ = std::make_shared<FilePicker>(shell_text("Open document", "Otwórz dokument"), false, "");
        picker_->set_override_redirect(true);
        picker_->set_multiple(true);
        picker_->on_close.connect([this] {
            if (picker_focused()) wm_.activate_window(wm_.focused_client());
        });
        picker_->on_paths.connect([this](const std::vector<FilePicker::OpenFile> &files) {
            if (logout_ != Logout::Idle || files.empty()) return;
            DocumentRequest request;
            request.files.reserve(files.size());
            for (const auto &file : files)
                request.files.push_back({file.path, file.version, file.parent});
            documents_.push_back(std::move(request));
            open_next_document();
        });
        layout_picker();
        picker_->show();
        focus_popup(*picker_);
    }

    void stop_documents() {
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
        request.next += count;
        request.launched |= !result || result == XdgCli::PartialLaunch || result == DocumentLaunch::partial_stale_result;
        request.failed |= result != 0;
        request.stale |= result == DocumentLaunch::stale_result || result == DocumentLaunch::partial_stale_result;
        if (request.next != request.files.size()) return;

        if (request.failed) {
            if (request.files.size() == 1) panel_.report_document_error(request.files.front().path, request.stale);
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
        if (document_pid_ || logout_ != Logout::Idle) return;
        while (!documents_.empty()) {
            const auto &request = documents_.front();
            auto count = std::min(DocumentLaunch::limit, request.files.size() - request.next);
            const auto first = request.files.begin() + request.next;
            for (;;) {
                const std::vector<DocumentLaunch::File> files(first, first + count);
                std::vector<std::string> args;
                if (!DocumentLaunch::opener_arguments(files, request.parent, args)) {
                    complete_document_batch(count, DocumentLaunch::stale_result);
                    break;
                }
                auto startup = wm_.startup_context(false);
                auto pid = XdgApp::launch_command(std::move(args), {}, XdgApp::LaunchMode::Inherit, &startup);
                if (pid > 0) {
                    children_.push_back(pid);
                    document_pid_ = pid;
                    document_count_ = count;
                    if (!document_timer_) document_timer_ = app_.set_interval(50, [this] { reap(); });
                    return;
                }
                // The inherited environment also counts toward exec's budget.
                // A failed exec has not dispatched anything, so retry a prefix.
                if (errno == E2BIG && count > 1) { count /= 2; continue; }
                complete_document_batch(count, XdgCli::LaunchError);
                break;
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
            if (!autostarted_ && action.empty()) started_ids_.insert(app.id);
            if (interactive && !app.desktop_file.empty()) history_.edit(app.id, false);
            return;
        }
        const int error = errno;
        struct stat st{};
        if (!app.path.empty() && (stat(app.path.c_str(), &st) || !S_ISDIR(st.st_mode) || access(app.path.c_str(), X_OK)))
            panel_.report("Working directory unavailable: " + app.path, "Niedostępny katalog roboczy: " + app.path);
        else if (app.terminal && (stat(config_.terminal.c_str(), &st) || !S_ISREG(st.st_mode) || access(config_.terminal.c_str(), X_OK)))
            panel_.report("Terminal unavailable: " + config_.terminal, "Niedostępny terminal: " + config_.terminal);
        else if (error == ENOENT || error == EACCES)
            panel_.report("Program unavailable: " + app.name, "Niedostępny program: " + app.name);
        else panel_.report("Could not start " + app.name, "Nie udało się uruchomić: " + app.name);
    }

    void launch(const std::string &id, bool interactive = true) {
        // Resolve shortcuts pressed during startup against the first menu
        // snapshot rather than treating them as unregistered commands.
        if (interactive && !menu_ready_ && logout_ == Logout::Idle) {
            early_shortcuts_.push_back(id);
            return;
        }
        if (const auto *app = XdgRegistry::find_by_id(*apps_, id)) {
            if (id != "szponterm" || config_.terminal == XdgApp::default_terminal) {
                launch(*app, interactive);
                return;
            }
        }
        XdgApp fallback;
        fallback.id = id;
        fallback.name = id;
        fallback.exec = id == "szponterm" ? config_.terminal : id;
        launch(fallback, interactive);
    }

    void pin_app(const std::string &id, bool pin) {
        auto &theme = ThemeManager::instance();
        std::string error;
        auto result = theme.update_appearance([&](Appearance &settings) {
            auto current = base_;
            current.apply(settings);
            auto &ids = current.pinned_apps;
            if (pin && std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(id);
            if (!pin) ids.erase(std::remove(ids.begin(), ids.end(), id), ids.end());
            settings.has_pinned_apps = true;
            settings.pinned_apps.clear();
            for (const auto &entry : ids) {
                if (!settings.pinned_apps.empty()) settings.pinned_apps += ",";
                settings.pinned_apps += entry;
            }
            return true;
        }, error);
        if (result == ProfileSave::PublishedUnsynced) panel_.report(error, "Zastosowano, ale zapis na dysku nie został potwierdzony");
        else if (result != ProfileSave::Saved) panel_.report(error, "Nie udało się zapisać ustawień paska zadań");
        else panel_.report(pin ? "Pinned to taskbar" : "Unpinned from taskbar",
                           pin ? "Przypięto do paska zadań" : "Odpięto od paska zadań");
    }

    enum class Logout { Idle, Waiting, Decision };

    void logout(SessionMenu::Action action = SessionMenu::Action::Logout) {
        end_trial(false);
        if (logout_ != Logout::Idle) return show_remaining(true);
        logout_action_ = action;
        stop_startup();
        if (scan_ && scan_->include_autostart) scan_->cancelled = true;
        stop_documents();
        early_shortcuts_.clear();
        recent_launches_.clear();
        launcher_.dismiss();
        session_.dismiss();
        panel_.set_launcher_active(false);
        panel_.set_session_active(false);
        if (install_prompt_ && install_prompt_->is_visible()) install_dialog_->dismiss();
        panel_.report("Signing out… Alt+Q for options", "Wylogowywanie… Alt+Q: opcje");
        wait_for_clients();
        schedule_review();
    }

    static void report_placement_timeout() {
        fputs("[szpontdesktop] Timed out confirming window placement save on logout.\n", stderr);
    }

    void schedule_review(int delay = 0) {
        // Drain the current X event batch first: withdrawal and mapping a
        // replacement window can happen together (including a modal picker).
        if (review_timer_) return;
        review_timer_ = app_.set_timeout(delay, [this] {
            review_timer_ = 0;
            if (logout_ == Logout::Idle) return;
            reap();
            if (wm_.clients().empty()) XSync(backend_.display(), False);
            if (wm_.client_changes_pending()) return schedule_review();
            if (wm_.clients().empty()) {
                const auto now = std::chrono::steady_clock::now();
                if (!placement_deadline_) placement_deadline_ = now + std::chrono::seconds(2);
                if (!wm_.flush_placements()) {
                    if (now < *placement_deadline_) return schedule_review(25);
                    report_placement_timeout();
                }
                if (install_after_logout_) return app_.quit(INSTALL_SESSION_START);
                if (logout_action_ == SessionMenu::Action::Restart) return app_.quit(SESSION_CONFIRM_RESTART);
                if (logout_action_ == SessionMenu::Action::PowerOff) return app_.quit(SESSION_CONFIRM_POWER_OFF);
                return app_.quit();
            }
            placement_deadline_.reset();
            if (install_after_logout_) return cancel_logout();
            wm_.request_logout();
            if (logout_ == Logout::Decision) remaining_.present(workarea_, false);
        });
    }

    void wait_for_clients() {
        logout_ = Logout::Waiting;
        if (remaining_.is_visible()) remaining_.hide();
        restore_focus();
        deadline_ = app_.set_timeout(2500, [this] { show_remaining(false); });
    }

    void show_remaining(bool focus) {
        app_.cancel_timer(deadline_);
        if (logout_ != Logout::Decision) decision_revision_ = wm_.client_revision();
        logout_ = Logout::Decision;
        remaining_.present(workarea_, focus);
    }

    void cancel_logout() {
        app_.cancel_timer(deadline_);
        app_.cancel_timer(review_timer_);
        review_timer_ = 0;
        placement_deadline_.reset();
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
            if (pid == document_pid_) {
                document_pid_ = 0;
                // A logout clears the in-flight request. A later selection can
                // already be queued, so match completion using the saved count.
                if (auto count = std::exchange(document_count_, 0)) {
                    complete_document_batch(count, WIFEXITED(status) ? WEXITSTATUS(status) : XdgCli::LaunchError);
                }
                if (logout_ == Logout::Idle) open_next_document();
                else {
                    app_.cancel_timer(document_timer_);
                    document_timer_ = 0;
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
    session_settings_t active_;
    std::vector<pid_t> openers_;
    ScreenPower power_;
    Atom region_atom_{};
    bool refresh_pending_{};
    Atom display_atom_{};
    DisplayRecovery recovery_{};
    std::vector<DisplayMode> previous_modes_;
    unsigned display_ticks_{};
    Window_X11 trial_owner_{};
    unsigned trial_serial_{};
    TimerId trial_timer_{};
    std::chrono::steady_clock::time_point trial_until_{};
    DisplayMode previous_;
    std::unique_ptr<DisplayProfile> trial_profile_;
    std::vector<DisplayMode> trial_modes_;
    Size trial_size_{};
    DisplayMode trial_mode_;
    std::string topology_;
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
    bool retry_scan_{}, menu_ready_{}, autostarted_{};
    std::shared_ptr<CatalogScan> pending_startup_;
    std::set<std::string> started_ids_;
    size_t startup_index_{};
    TimerId startup_timer_{};
    int startup_delay_{};
    std::chrono::steady_clock::time_point startup_retry_{};
    std::shared_ptr<CatalogScan> scan_;
    AppCatalog apps_{std::make_shared<const std::vector<XdgApp>>()};
    WindowManager wm_;
    WallpaperManager wallpaper_;
    PanelWindow panel_;
    LauncherWindow launcher_;
    bool super_down_{};
    std::shared_ptr<FilePicker> picker_;
    struct DocumentRequest {
        std::vector<DocumentLaunch::File> files;
        bool parent{};
        size_t next{};
        bool launched{}, failed{}, stale{};
    };
    std::deque<DocumentRequest> documents_;
    pid_t document_pid_{};
    size_t document_count_{};
    TimerId document_timer_{};
    LaunchHistory history_;
    std::vector<std::string> recent_launches_, early_shortcuts_;
    SessionMenu session_;
    LogoutWindow remaining_;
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
    if (argc >= 2 && std::string(argv[1]) == "--launch-file") {
        if (argc != 3 && argc != 4) {
            fprintf(stderr, "Usage: szpontdesktop --launch-file ENTRY.desktop [DOCUMENT]\n");
            return 2;
        }
        // This entry point has no event loop to retry a concurrent save.
        for (int attempt = 0; ; ++attempt) {
            if (attempt) usleep(20000);
            SessionProfile profile;
            if (!profile.busy) {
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
    // Start from a known account-independent environment. The desktop applies
    // the account profile through refresh_session once X11 is available.
    auto baseline = session_system_settings();
    if (activate_session_settings(&baseline)) return 1;
    SzpontDesktop::set_shell_language(getenv("LANG"));
    setpgid(0, 0);
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);
    const char *display = argc > 1 ? argv[1] : getenv("DISPLAY");
    if (!display || !*display) display = ":0";
    setenv("DISPLAY", display, 1);
    setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 0);
    setenv("XDG_SESSION_TYPE", "x11", 0);

    SzpontUI::Application app(argc, argv);
    auto &backend = SzpontUI::X11Backend::instance();
    if (!backend.display()) return 1;
    DesktopSession session(app, backend, baseline);
    if (!session.initialize()) {
        fputs("[szpontdesktop] Could not claim the X11 root window.\n", stderr);
        return 1;
    }
    int result = app.exec();
    session.finish();
    return result;
}
