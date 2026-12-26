/*
 * Szpont Experience graphical session
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include "Config.hpp"
#include "ClipboardManager.hpp"
#include "Shell.hpp"
#include "Wallpaper.hpp"
#include "WindowManager.hpp"
#include "XdgApp.hpp"
#include <SzpontSession/install_session.h>
#include <SzpontSession/session_settings.h>
#include <cstdio>
#include <cerrno>
#include <cstdlib>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

namespace {

using namespace SzpontUI;
using namespace SzpontDesktop;

std::string display_profile() {
    auto home = getenv("HOME");
    return home && *home == '/' ? std::string(home) + "/.szpontos-display" : std::string{};
}

bool save_display(const std::string &key) {
    auto path = display_profile();
    if (path.empty() || key.empty() || key.size() >= 1024) return false;
    auto temp = path + ".XXXXXX";
    int fd = mkstemp(temp.data());
    if (fd < 0) return false;
    bool ok = write(fd, key.data(), key.size()) == static_cast<ssize_t>(key.size()) && fsync(fd) == 0;
    if (close(fd) || !ok || rename(temp.c_str(), path.c_str())) {
        unlink(temp.c_str());
        return false;
    }
    // Rename is the commit point: a directory sync failure cannot undo it.
    if (!sync_parent_directory(path)) perror("[szpontdesktop] display profile directory sync");
    return true;
}

class DesktopSession {
public:
    DesktopSession(Application &app, X11Backend &backend)
        : app_(app), backend_(backend), clipboard_(app, backend), size_(backend.screen_size()), defaults_(DesktopConfig::load()),
          apps_(XdgRegistry::scan_applications()),
          wm_(backend.display(), backend.screen(), backend.root_window()),
          wallpaper_(backend.display(), backend.root_window(), backend.screen()),
          panel_(apps_, wm_), launcher_(apps_), remaining_(wm_) {}

    ~DesktopSession() {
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
        load_display();
        size_ = backend_.screen_size();
        backend_.on_display_change = [this] { refresh_geometry(); };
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
                panel_.report("Window list changed. Review before forcing quit.");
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
        panel_.on_launch = [this](const XdgApp &app) { launch(app); };
        panel_.on_pin = [this](const std::string &id, bool pin) { pin_app(id, pin); };
        session_.on_settings = [this]() { launch("szpontsettings"); };
        session_.on_logout = [this]() { logout(); };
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
                refresh_geometry();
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
                launcher_.dismiss();
                session_.dismiss();
                panel_.set_launcher_active(false);
                panel_.set_session_active(false);
                restore_focus();
                return true;
            }
            return wm_.handle_event(event);
        });
        auto &theme = ThemeManager::instance();
        theme_connection_ = theme.changed.connect([this]() { apply_appearance(); });
        profile_connection_ = theme.appearance_changed.connect([this]() { apply_appearance(); });
        apply_appearance();
        panel_.show();
        refresh_panel();
        refresh_session();
        app_.set_interval(1000, [this]() {
            if (refresh_pending_) refresh_session();
            panel_.update_time();
            reap();
        });
        for (const auto &command : config_.autostart) launch(command);
        puts("[szpontdesktop] Szpont Experience Desktop Environment ready.");
        fflush(stdout);
        return true;
    }

    void finish() {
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
        if (!apply_input(session_input_defaults()))
            fputs("[szpontdesktop] Cannot reset X11 input on logout.\n", stderr);
    }

private:
    bool apply_input(session_input_t input) {
        return backend_.set_input_controls({input.repeat != 0, input.acceleration, 1, input.threshold});
    }

    void refresh_session() {
        auto profile = session_settings(1);
        const char *home = getenv("HOME");
        // Do not replay a stale notification between another window's
        // verified server change and its profile rename.
        int directory = session_lock_profile(home, LOCK_SH);
        refresh_pending_ = directory < 0 && errno == EAGAIN;
        if (refresh_pending_) return;
        // X11 controls are server-wide. Always install this account's values,
        // including defaults for an absent, invalid or region-only profile.
        if (directory < 0 || session_read_profile(home, &profile)) {
            if (errno != ENOENT) panel_.report("Cannot read profile. Using input defaults.");
        } else if (export_session_settings(&profile) || load_session_settings()) {
            panel_.report("Cannot refresh region. Sign in again.");
        } else panel_.update_time();

        auto current = backend_.keyboard_layout();
        if (current != session_layout(&profile) && !backend_.set_keyboard_layout(session_layout(&profile))) {
            if (!current.empty()) setenv("XKB_DEFAULT_LAYOUT", current.c_str(), 1);
            panel_.report("Could not apply keyboard layout. Check Region & Language.");
        }
        // Installing a new XKB map can itself reset auto-repeat.
        if (!apply_input(profile.input)) {
            panel_.report(apply_input(session_input_defaults()) ? "X11 rejected input profile. Using defaults."
                                                                : "Cannot configure X11 input. Sign in again.");
        }
        if (directory >= 0) close(directory);
    }

    void load_display() {
        auto path = display_profile();
        if (path.empty()) return;
        int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
        if (fd < 0) return;
        char data[1024];
        auto n = read(fd, data, sizeof(data));
        close(fd);
        if (n <= 0 || n >= static_cast<ssize_t>(sizeof(data))) return;
        std::string key(data, n);
        for (auto &mode : backend_.display_modes()) if (mode.key == key) {
            DisplayMode previous;
            if (!mode.current && !backend_.change_mode(mode, previous))
                fputs("[szpontdesktop] Saved display mode rejected\n", stderr);
            break;
        }
    }

    void refresh_geometry() {
        // A single transaction can queue multiple intermediate root sizes.
        XWindowAttributes attr{};
        if (!XGetWindowAttributes(backend_.display(), backend_.root_window(), &attr)) return;
        Size actual{attr.width, attr.height};
        if (actual == size_) return;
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

    void display_request(const XClientMessageEvent &msg) {
        const auto *data = msg.data.l;
        Window_X11 owner = uint32_t(data[0]);
        unsigned serial = data[1];
        if (!data[2]) {
            if (owner && owner == trial_owner_ && serial == trial_serial_) end_trial(data[3] == 1);
            return;
        }
        const auto &clients = wm_.clients();
        auto client = std::find_if(clients.begin(), clients.end(), [&](auto &c) {
            return c->client == owner && c->app_id == "szpontsettings" && !c->minimized;
        });
        if (client == clients.end()) return;
        if (trial_owner_ || logout_ != Logout::Idle || !serial) return reply(owner, serial, DisplayReply::Rejected);
        for (auto &m : backend_.display_modes()) {
            if (m.output != uint32_t(data[2]) || m.mode != uint32_t(data[3]) ||
                m.config_time != uint32_t(data[4])) continue;
            if (!backend_.change_mode(m, previous_)) break;
            trial_owner_ = owner;
            trial_serial_ = serial;
            trial_mode_ = m;
            trial_until_ = std::chrono::steady_clock::now() + std::chrono::seconds(15);
            trial_timer_ = app_.set_timeout(15000, [this] { end_trial(false); });
            refresh_geometry();
            wm_.activate_window(client->get());
            return reply(owner, serial, DisplayReply::Preview);
        }
        reply(owner, serial, DisplayReply::Rejected);
    }

    void end_trial(bool keep) {
        if (!trial_owner_) return;
        app_.cancel_timer(trial_timer_);
        DisplayReply result = DisplayReply::Reverted;
        if (keep && std::chrono::steady_clock::now() < trial_until_) {
            auto modes = backend_.display_modes();
            XWindowAttributes attr{};
            if (std::any_of(modes.begin(), modes.end(), [this](auto &m) {
                    return m.current && m.key == trial_mode_.key && m.crtc == trial_mode_.crtc &&
                           m.framebuffer == trial_mode_.framebuffer && m.outputs == trial_mode_.outputs;
                }) && XGetWindowAttributes(backend_.display(), trial_owner_, &attr) && attr.map_state == IsViewable)
                result = save_display(trial_mode_.key) ? DisplayReply::Kept : DisplayReply::SaveFailed;
        }
        if (result != DisplayReply::Kept && !backend_.restore_mode(previous_)) {
            result = DisplayReply::RestoreFailed;
            panel_.report("Previous display mode unavailable");
        }
        refresh_geometry();
        reply(trial_owner_, trial_serial_, result);
        trial_owner_ = None;
    }

    void apply_appearance() {
        config_ = defaults_;
        config_.apply(ThemeManager::instance().appearance());
        int panel_height = std::min(ui_px(std::max(34, config_.panel_height)),
                                    std::max(ui_px(34), size_.height / 5));
        int bottom_reserved = panel_height + ui_px(10) + ui_px(6);
        workarea_ = {0, 0, size_.width, std::max(ui_px(120), size_.height - bottom_reserved)};
        panel_height_ = panel_height;
        wallpaper_.apply(size_, config_.wallpaper);
        wm_.update_layout(size_, workarea_, config_);
        refresh_panel();
        if (launcher_.is_visible()) launcher_.open(workarea_, panel_.launcher_anchor_x());
        if (session_.is_visible()) session_.open(workarea_, panel_.panel_right_x());
        if (remaining_.is_visible()) remaining_.present(workarea_, false);
    }

    void refresh_panel() {
        panel_.refresh(size_, config_);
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
        wm_.activate_window(wm_.focused_client());
    }

    void request_installer() {
        // The greeter owns the privileged installer. End the live session first,
        // without closing documents or passing it any user-controlled arguments.
        if (!install_prompt_) {
            install_prompt_ = std::make_unique<SzpontUI::Window>(Size{ui_px(484), ui_px(204)}, "Install SzpontOS");
            install_prompt_->set_override_redirect(true);
            install_dialog_ = std::make_shared<DialogPanel>();
            install_prompt_->set_root_widget(install_dialog_);
            install_prompt_->set_close_guard([this] { install_dialog_->dismiss(); return false; });
            install_dialog_->on_dismissed.connect([this] {
                install_prompt_->hide();
                restore_focus();
            });
        }
        install_prompt_->set_position({(size_.width - install_prompt_->width()) / 2,
                                       (size_.height - install_prompt_->height()) / 2});
        install_dialog_->present("Open the SzpontOS installer?",
            "Sign out of the live desktop to continue.\nSave your work and close any open windows first.",
            "Sign out and continue", [this] {
                if (wm_.clients().empty()) app_.quit(INSTALL_SESSION_START);
                else panel_.report("Close open windows before starting the installer");
            });
        install_prompt_->show();
        focus_popup(*install_prompt_);
    }

    void launch(const XdgApp &app) {
        if (logout_ != Logout::Idle) return show_remaining(true);
        if (app.desktop_file == "/usr/share/applications/szpontinstall-gui.desktop" &&
            getenv("SZPONT_LIVE_INSTALLER")) return request_installer();
        auto pid = app.launch(config_.terminal);
        if (pid > 0) children_.push_back(pid);
        else panel_.report("Could not start " + app.name);
    }

    void launch(const std::string &id) {
        if (const auto *app = XdgRegistry::find_by_id(apps_, id)) {
            if (id != "szponterm" || config_.terminal == "/usr/bin/szponterm") {
                launch(*app);
                return;
            }
        }
        XdgApp fallback;
        fallback.name = id;
        fallback.exec = id == "szponterm" ? config_.terminal : id;
        launch(fallback);
    }

    void pin_app(const std::string &id, bool pin) {
        auto &theme = ThemeManager::instance();
        auto settings = theme.read_appearance();
        auto current = defaults_;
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
        std::string error;
        if (!theme.save_appearance(settings, error)) panel_.report(error);
        else panel_.report(pin ? "Pinned to taskbar" : "Unpinned from taskbar");
    }

    enum class Logout { Idle, Waiting, Decision };

    void logout() {
        end_trial(false);
        if (logout_ != Logout::Idle) return show_remaining(true);
        launcher_.dismiss();
        session_.dismiss();
        panel_.set_launcher_active(false);
        panel_.set_session_active(false);
        if (install_prompt_ && install_prompt_->is_visible()) install_dialog_->dismiss();
        panel_.report("Signing out… Alt+Q for options");
        wait_for_clients();
        schedule_review();
    }

    void schedule_review() {
        // Drain the current X event batch first: withdrawal and mapping a
        // replacement window can happen together (including a modal picker).
        if (review_timer_) return;
        review_timer_ = app_.set_timeout(0, [this] {
            review_timer_ = 0;
            if (logout_ == Logout::Idle) return;
            reap();
            if (wm_.clients().empty()) XSync(backend_.display(), False);
            if (wm_.client_changes_pending()) return schedule_review();
            if (wm_.clients().empty()) return app_.quit();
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
        logout_ = Logout::Idle;
        wm_.cancel_logout();
        remaining_.hide();
        restore_focus();
        panel_.report("Logout cancelled");
    }

    void reap() {
        int status = 0;
        pid_t pid;
        for (;;) {
            pid = waitpid(-1, &status, WNOHANG);
            if (pid < 0 && errno == EINTR) continue;
            if (pid <= 0) break;
            children_.erase(std::remove(children_.begin(), children_.end(), pid), children_.end());
            if (WIFEXITED(status) && WEXITSTATUS(status) == 127)
                panel_.report("The application could not be started");
        }
    }

    Application &app_;
    Atom region_atom_{};
    bool refresh_pending_{};
    Atom display_atom_{};
    Window_X11 trial_owner_{};
    unsigned trial_serial_{};
    TimerId trial_timer_{};
    std::chrono::steady_clock::time_point trial_until_{};
    DisplayMode previous_, trial_mode_;
    X11Backend &backend_;
    ClipboardManager clipboard_;
    Size size_;
    DesktopConfig defaults_, config_;
    std::vector<XdgApp> apps_;
    WindowManager wm_;
    WallpaperManager wallpaper_;
    PanelWindow panel_;
    LauncherWindow launcher_;
    SessionMenu session_;
    LogoutWindow remaining_;
    std::unique_ptr<SzpontUI::Window> install_prompt_;
    std::shared_ptr<DialogPanel> install_dialog_;
    Rect workarea_;
    int panel_height_{0};
    std::vector<pid_t> children_;
    ConnectionId theme_connection_{0}, profile_connection_{0};
    Logout logout_{Logout::Idle};
    uint64_t decision_revision_{};
    TimerId deadline_{0}, review_timer_{0};
};

} // namespace

int main(int argc, char **argv) {
    session_settings_t profile;
    if (!session_read_profile(getenv("HOME"), &profile) && export_session_settings(&profile)) return 1;
    if (load_session_settings()) return 1;
    if (argc >= 2 && std::string(argv[1]) == "--launch-file") {
        if (argc != 3 && argc != 4) {
            fprintf(stderr, "Usage: szpontdesktop --launch-file ENTRY.desktop [DOCUMENT]\n");
            return 2;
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
    const char *display = argc > 1 ? argv[1] : getenv("DISPLAY");
    if (!display || !*display) display = ":0";
    setenv("DISPLAY", display, 1);
    setenv("XDG_CURRENT_DESKTOP", "SzpontOS", 0);
    setenv("XDG_SESSION_TYPE", "x11", 0);

    SzpontUI::Application app(argc, argv);
    auto &backend = SzpontUI::X11Backend::instance();
    if (!backend.display()) return 1;
    DesktopSession session(app, backend);
    if (!session.initialize()) {
        fputs("[szpontdesktop] Could not claim the X11 root window.\n", stderr);
        return 1;
    }
    int result = app.exec();
    session.finish();
    return result;
}
