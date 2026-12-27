#pragma once

#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <X11/Xlib.h>
#include <atomic>
#include <cstdio>
#include <memory>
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
    bool collecting() const { return readable_ && decision_.value_or(transaction_.enabled); }
    enum class Preference { Ready, Saving, ReadError, SaveError, Indeterminate, PublishedUnsynced };
    Preference preference() const { return preference_; }
    void set_collecting(bool enabled);
    void retry_preference();
    bool preference_pending() const { return decision_.has_value(); }
    bool enabling_history() const { return decision_.value_or(false); }
    bool preference_busy() const { return job_ || preference_ == Preference::Saving; }
    bool preference_conflict() const { return conflict_; }
    void drain_preference(bool retry);
    void resume_preference() { draining_ = false; }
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
    struct Transaction {
        Preference state{Preference::ReadError};
        bool enabled{};
        file_version_t version{}; // Zero denotes a confirmed missing profile.
        bool superseded{};
        bool matches(const Transaction &other) const;
    };
    struct PreferenceJob {
        std::string profile_, directory_;
        Transaction transaction_, result, staged;
        std::optional<bool> save;
        std::atomic<bool> done{}, recovering_{};
        Transaction resolve_preference(std::optional<bool> edit);
    };
    bool start_preference(std::optional<bool> save);
    bool can_record() const { return collecting() && transaction_.enabled && (!job_ || !job_->recovering_); }
    void accept_preference();
    void poll_preference();
    void release_selection();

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
    std::optional<bool> decision_;
    Transaction transaction_, candidate_;
    Preference preference_{Preference::Saving};
    std::string profile_, directory_;
    SzpontUI::TimerId save_timer_{};
    std::shared_ptr<PreferenceJob> job_;
    unsigned poll_ticks_{};
    bool readable_{}, initial_{true}, draining_{}, conflict_{};
    std::vector<Atom> text_targets_;
    std::vector<std::string> history_;
};

} // namespace SzpontDesktop
