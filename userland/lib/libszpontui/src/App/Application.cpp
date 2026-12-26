#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Font/FontDatabase.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <poll.h>
#include <SzpontUI/Theme/Theme.hpp>
#include <algorithm>

namespace SzpontUI {

Application *Application::instance_ = nullptr;

Application::Application(int &argc, char **argv) : Application(argc, argv, true) {}

Application::Application(int &, char **, bool user_appearance) {
    instance_ = this;
    backend_ = std::unique_ptr<IPlatformBackend>(&X11Backend::instance());
    FontDatabase::instance().initialize();
    auto &theme = ThemeManager::instance();
    if (user_appearance) theme.enable_profile();
}

Application::~Application() {
    backend_.release();
    FontDatabase::instance().shutdown();
    if (instance_ == this) {
        instance_ = nullptr;
    }
}

void Application::register_window(Window *win) {
    if (!win) return;
    if (std::find(windows_.begin(), windows_.end(), win) == windows_.end()) {
        windows_.push_back(win);
    }
}

void Application::unregister_window(Window *win) {
    auto it = std::find(windows_.begin(), windows_.end(), win);
    if (it != windows_.end()) {
        windows_.erase(it);
    }
    if (windows_.empty() && running_) {
        quit(0);
    }
}

TimerId Application::set_timeout(int ms, std::function<void()> callback) {
    TimerId id = ++next_timer_id_;
    auto now = std::chrono::steady_clock::now();
    timers_.push_back({id, ms, true, now + std::chrono::milliseconds(ms), std::move(callback)});
    return id;
}

TimerId Application::set_interval(int ms, std::function<void()> callback) {
    TimerId id = ++next_timer_id_;
    auto now = std::chrono::steady_clock::now();
    timers_.push_back({id, ms, false, now + std::chrono::milliseconds(ms), std::move(callback)});
    return id;
}

void Application::cancel_timer(TimerId id) {
    for (auto it = timers_.begin(); it != timers_.end(); ++it) {
        if (it->id == id) {
            timers_.erase(it);
            break;
        }
    }
}

void Application::watch_fd(int fd, std::function<void()> callback) {
    if (fd < 0) return;
    for (auto &entry : watched_fds_) {
        if (entry.fd == fd) {
            entry.callback = std::move(callback);
            return;
        }
    }
    watched_fds_.push_back({fd, std::move(callback)});
}

void Application::unwatch_fd(int fd) {
    watched_fds_.erase(
        std::remove_if(watched_fds_.begin(), watched_fds_.end(),
                       [fd](const WatchedFd &entry) { return entry.fd == fd; }),
        watched_fds_.end());
}

void Application::watch_writable(int fd, bool enabled) {
    for (auto &entry : watched_fds_)
        if (entry.fd == fd) entry.writable = enabled;
}

void Application::quit(int return_code) {
    running_ = false;
    exit_code_ = return_code;
}

int Application::exec() {
    running_ = true;
    exit_code_ = 0;

    int fd = backend_->connection_fd();
    if (fd < 0) return 1;
    auto &theme = ThemeManager::instance();
    auto next_profile_check = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    auto connection = theme.changed.connect([this]() {
        auto windows = windows_;
        for (auto *window : windows) window->refresh_style();
    });

    while (running_) {
        // 1. Process pending backend events first
        backend_->pump_events();
        X11Backend::instance().clipboard_timeout();

        if (!running_ || windows_.empty()) {
            break;
        }

        // 2. Check timers and calculate next timeout
        auto now = std::chrono::steady_clock::now();

        std::vector<TimerId> due;
        for (const auto &timer : timers_) {
            if (now >= timer.next_fire) due.push_back(timer.id);
        }
        for (auto id : due) {
            auto timer = std::find_if(timers_.begin(), timers_.end(),
                                      [id](const ActiveTimer &entry) { return entry.id == id; });
            if (timer == timers_.end()) continue;
            auto callback = timer->callback;
            if (timer->single_shot) timers_.erase(timer);
            else timer->next_fire = now + std::chrono::milliseconds(timer->interval_ms);
            if (callback) callback();
            if (!running_) break;
        }
        // A timer may have closed a publisher or initiated a paste.
        int timeout_ms = X11Backend::instance().clipboard_timeout();
        if (!running_) break;
        for (const auto &timer : timers_) {
            auto remaining = timer.next_fire - std::chrono::steady_clock::now();
            int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count());
            ms = std::max(0, ms + 1);
            if (timeout_ms < 0 || ms < timeout_ms) timeout_ms = ms;
        }

        // 3. Render and present all windows that need redraw
        for (auto *win : windows_) {
            if (win && win->needs_redraw()) {
                win->render_and_present();
            }
        }

        if (windows_.empty()) {
            break;
        }

        // 4. Wait for X11 events, watched FDs, or timer expiration via poll()
        const bool fallback_poll = theme.profile_enabled() && !theme.watching();
        if (fallback_poll) {
            auto remaining = next_profile_check - std::chrono::steady_clock::now();
            int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(remaining).count());
            ms = std::max(0, ms + 1);
            if (timeout_ms < 0 || ms < timeout_ms) timeout_ms = ms;
        }
        std::vector<struct pollfd> fds;
        fds.push_back({fd, POLLIN, 0});
        const int theme_idx = theme.watch_fd() >= 0 ? static_cast<int>(fds.size()) : -1;
        if (theme_idx >= 0) fds.push_back({theme.watch_fd(), POLLIN, 0});
        const size_t user_start = fds.size();
        std::vector<int> user_fds;
        user_fds.reserve(watched_fds_.size());
        for (const auto &entry : watched_fds_) {
            short events = POLLIN | POLLHUP | POLLERR;
            if (entry.writable) events |= POLLOUT;
            fds.push_back({entry.fd, events, 0});
            user_fds.push_back(entry.fd);
        }
        poll(fds.data(), static_cast<nfds_t>(fds.size()), timeout_ms);
        now = std::chrono::steady_clock::now();
        if (fallback_poll && now >= next_profile_check) {
            theme.refresh_profile(true);
            next_profile_check = now + std::chrono::seconds(1);
        } else if (theme_idx >= 0 && (fds[theme_idx].revents & POLLIN)) {
            theme.refresh_profile();
        }
        for (size_t i = 0; i < user_fds.size(); ++i) {
            if (fds[user_start + i].revents & (POLLIN | POLLOUT | POLLHUP | POLLERR)) {
                int target_fd = user_fds[i];
                auto it = std::find_if(watched_fds_.begin(), watched_fds_.end(),
                                       [target_fd](const WatchedFd &entry) { return entry.fd == target_fd; });
                if (it != watched_fds_.end() && it->callback) {
                    auto cb = it->callback;
                    cb();
                }
            }
        }
        if (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)) break;
    }

    theme.changed.disconnect(connection);
    // The last Window can still be alive on the caller's stack. Keep serving
    // selection requests, but never run timers or callbacks for closed UI.
    auto &x11 = X11Backend::instance();
    x11.save_clipboard();
    while (x11.saving_clipboard()) {
        int timeout = x11.clipboard_timeout();
        if (!x11.saving_clipboard()) break;
        pollfd connection_fd{fd, POLLIN, 0};
        poll(&connection_fd, 1, timeout);
        if (connection_fd.revents & (POLLERR | POLLHUP | POLLNVAL)) break;
        x11.pump_clipboard();
    }
    return exit_code_;
}

} // namespace SzpontUI
