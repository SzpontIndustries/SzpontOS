#pragma once

#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <X11/Xlib.h>
#include <atomic>
#include <optional>
#include <pthread.h>

namespace SzpontDesktop {

class ClipboardManager {
public:
    ClipboardManager(SzpontUI::Application &app, SzpontUI::X11Backend &backend)
        : app_(app), backend_(backend), display_(backend.display()) {}
    ~ClipboardManager() { shutdown(); }
    void initialize();
    bool handle_event(const XEvent &event);
    void shutdown();
    bool available() const { return window_ != None; }
    bool collecting() const { return decision_.value_or(loaded_.value_or(false)); }
    enum class Preference { Ready, Saving, ReadError, SaveError, Indeterminate, PublishedUnsynced };
    Preference preference() const { return preference_; }
    void set_collecting(bool enabled);
    void retry_preference();
    const std::vector<std::string> &history() const { return history_; }
    void clear_history();
    void remove(size_t index);
    bool publish(size_t index, void *panel_handle);
    std::function<void()> on_history_changed;

private:
    void request(const XSelectionRequestEvent &event);
    void reply(const XSelectionRequestEvent &event, Atom property);
    void cancel();
    void read_generation();
    void reset_history_watch();
    void cancel_history();
    void remember(const std::string &text);
    void load_preference();
    struct Transaction {
        Preference state{Preference::SaveError};
        std::optional<bool> published;
    };
    Transaction save_preference(bool enabled, bool verify_only) const;
    bool pending_sync() const;
    void queue_preference();
    void join_preference();
    void poll_preference();
    void finish_preference();

    SzpontUI::Application &app_;
    SzpontUI::X11Backend &backend_;
    Display *display_;
    Window window_{}, source_{};
    Atom manager_{}, clipboard_{}, save_{}, targets_{}, owner_property_{};
    XSelectionRequestEvent pending_{};
    SzpontUI::TimerId timeout_{};
    SzpontUI::TimerId monitor_{};
    SzpontUI::X11Backend::ClipboardWatch watch_{};
    uint64_t reading_{};
    Window publisher_{};
    std::optional<bool> loaded_, decision_;
    Transaction transaction_, worker_result_;
    Preference preference_{Preference::Ready};
    std::string profile_, directory_;
    SzpontUI::TimerId save_timer_{};
    pthread_t writer_{};
    bool writing_{}, saving_value_{}, verify_only_{};
    std::atomic<bool> done_{};
    std::vector<Atom> text_targets_;
    std::vector<std::string> history_;
};

} // namespace SzpontDesktop
