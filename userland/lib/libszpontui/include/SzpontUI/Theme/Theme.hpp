#pragma once

#include <SzpontUI/Core/Color.hpp>
#include <SzpontUI/Font/Font.hpp>
#include <memory>
#include <functional>
#include <vector>
#include <SzpontUI/Core/Signal.hpp>

namespace SzpontUI {

class Theme {
public:
    virtual ~Theme() = default;

    virtual Color background() const = 0;
    virtual Color surface() const = 0;
    virtual Color surface_hover() const = 0;
    virtual Color surface_active() const = 0;
    virtual Color surface_border() const = 0;

    virtual Color accent() const = 0;
    virtual Color accent_hover() const = 0;
    virtual Color accent_active() const = 0;
    virtual Color accent_text() const = 0;

    virtual Color text_primary() const = 0;
    virtual Color text_secondary() const = 0;
    virtual Color text_muted() const = 0;

    virtual Color control_bg() const = 0;
    virtual Color control_border() const = 0;
    virtual Color control_hover() const = 0;

    virtual Color success() const = 0;
    virtual Color warning() const = 0;
    virtual Color danger() const = 0;

    virtual int corner_radius_card() const = 0;
    virtual int corner_radius_button() const = 0;
    virtual int corner_radius_input() const = 0;

    virtual Font default_font() const = 0;
    virtual Font title_font() const = 0;
    virtual Font caption_font() const = 0;
    virtual Font mono_font() const = 0;
};

struct Appearance {
    std::string theme{"dark"};
    int scale{100};
    std::string wallpaper;
    std::string taskbar_align{"center"};
    std::string pinned_apps;
    bool has_pinned_apps{false};
    std::string accent{"auto"};
    int panel_height{0};
    int window_radius{-1};
    int border_width{-1};
};

bool operator==(const Appearance &a, const Appearance &b);

enum class ProfileRead { Missing, Loaded, Unreadable, Conflict };
// Indeterminate: preserve recovery data and inspect the profile before retrying.
enum class ProfileSave { Failed, Conflict, PublishedUnsynced, Saved, Indeterminate };

using BeforePublish = std::function<bool(const std::string &, int)>;

struct PinIntent {
    std::string id;
    bool pin;
    // An unpin with a replacement transfers the original slot atomically.
    std::string replacement{};
    static bool valid_id(const std::string &id);
    bool valid() const {
        return valid_id(id) && (replacement.empty() || (!pin && replacement != id && valid_id(replacement)));
    }
};

class AppearanceMerge {
public:
    struct Conflict {
        std::string field, local, external;
        bool keep_local{};
    };
    Conflict conflict;
    void resolve(bool keep_local);
    bool merge(const Appearance &base, const Appearance &draft, const Appearance &disk, Appearance &out);

private:
    std::vector<Conflict> choices_;
};

struct ThemeInfo {
    std::string id;
    std::string name;
};

struct RegionalSettings {
    uint64_t revision{1};
    std::string language, messages, timezone, keyboard_layout;
};

class ThemeManager {
public:
    static ThemeManager &instance();

    Theme &current() { return *theme_; }
    void set_theme(std::shared_ptr<Theme> theme);
    bool select(const std::string &id, int scale = 100, bool system_only = false);
    std::vector<ThemeInfo> themes(bool system_only = false) const;

    const Appearance &appearance() const { return appearance_; }
    const std::string &active_id() const { return active_id_; }
    bool is_dark() const { return dark_; }
    int scale(int pixels) const { return (pixels * scale_ + 50) / 100; }
    int spacing() const { return scale(spacing_); }
    int control_height() const { return scale(control_height_); }
    Signal<> changed;
    Signal<> appearance_changed;
    // Snapshots may be retained by jobs. Connect/disconnect on the GUI thread;
    // notifications run there once the complete region is active.
    using Region = std::shared_ptr<const RegionalSettings>;
    Region region() const { return std::atomic_load(&region_); }
    Signal<Region> region_changed;
    // Empty name requests a full rescan (watch reset, overflow or polling).
    Signal<const std::string &> configuration_changed;

    void enable_profile();
    int watch_fd() const { return watch_fd_; }
    bool profile_enabled() const { return profile_enabled_; }
    bool watching() const;
    void refresh_profile(bool check_file = false);
    // Optional companion library: decode off-thread, install silently on the
    // UI thread, then notify once both live profiles have been replaced.
    using ProfileInstall = std::function<bool()>;
    using ProfileStage = std::function<ProfileInstall(bool allow_recovery)>;
    void attach_profile(ProfileStage stage, std::function<void()> notify);
    Appearance read_appearance() const;
    Appearance read_appearance(ProfileRead *status) const;
    // Disk-only operations for background transactions; no signals or theme selection.
    static Appearance snapshot_appearance(ProfileRead &status);
    // Worker only. Consumes edits when transferred to the account journal.
    // An empty batch resumes interrupted publication or directory sync.
    static ProfileSave publish_pins(std::vector<PinIntent> &edits,
                                    const std::vector<std::string> &defaults, std::string &error);
    static ProfileSave publish_appearance(const Appearance &draft, const Appearance &base, AppearanceMerge &merge,
                                          std::string &error, const BeforePublish &before, Appearance &published);
    bool save_appearance(const Appearance &appearance, std::string &error);
    ProfileSave save_appearance(const Appearance &appearance, const Appearance &expected,
                                std::string &error);
    ProfileSave save_appearance(const Appearance &draft, const Appearance &base, AppearanceMerge &merge,
                                std::string &error, const BeforePublish &before);
    // Edit the displayed snapshot and merge the delta under the profile lock.
    ProfileSave update_appearance(const std::function<bool(Appearance &)> &edit, std::string &error,
                                  const BeforePublish &before = {});

private:
    friend class X11Backend;
    void reconcile_region();
    ThemeManager();
    ~ThemeManager();
    std::shared_ptr<Theme> theme_;
    Appearance appearance_;
    Region region_;
    std::string all_override_, message_override_;
    std::string active_id_{"dark"};
    int scale_{100};
    int spacing_{8};
    int control_height_{36};
    int watch_fd_{-1};
    struct ProfileMonitor;
    std::unique_ptr<ProfileMonitor> monitor_;
    void scan_profile(bool background);
    void finish_profile();
    bool dark_{true};
    bool profile_enabled_{false};
};

inline int ui_px(int value) { return ThemeManager::instance().scale(value); }

inline Theme &current_theme() {
    return ThemeManager::instance().current();
}

} // namespace SzpontUI
