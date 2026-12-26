#pragma once

#include <SzpontUI/Core/Color.hpp>
#include <SzpontUI/Font/Font.hpp>
#include <memory>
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

struct TerminalProfile {
    int font_size{14};
    std::string cursor_style{"block"};
    bool cursor_blink{true};
    std::string palette{"theme"};
    int scrollback{5000};
    std::string tab_mode{"always"};
    bool status_bar{true};
    std::string padding{"normal"};
    std::string shell{"/bin/sh"};
};

bool operator==(const Appearance &a, const Appearance &b);
bool operator==(const TerminalProfile &a, const TerminalProfile &b);

enum class ProfileSave { Failed, Conflict, PublishedUnsynced, Saved };

struct ThemeInfo {
    std::string id;
    std::string name;
};

class ThemeManager {
public:
    static ThemeManager &instance();

    Theme &current() { return *theme_; }
    void set_theme(std::shared_ptr<Theme> theme);
    bool select(const std::string &id, int scale = 100, bool system_only = false);
    std::vector<ThemeInfo> themes(bool system_only = false) const;

    const Appearance &appearance() const { return appearance_; }
    const TerminalProfile &terminal_profile() const { return terminal_profile_; }
    const std::string &active_id() const { return active_id_; }
    bool is_dark() const { return dark_; }
    int scale(int pixels) const { return (pixels * scale_ + 50) / 100; }
    int spacing() const { return scale(spacing_); }
    int control_height() const { return scale(control_height_); }
    Signal<> changed;
    Signal<> appearance_changed;
    Signal<> terminal_changed;

    void enable_profile();
    int watch_fd() const { return watch_fd_; }
    bool profile_enabled() const { return profile_enabled_; }
    bool watching() const { return watch_ >= 0; }
    void refresh_profile(bool check_file = false);
    Appearance read_appearance() const;
    bool save_appearance(const Appearance &appearance, std::string &error);
    ProfileSave save_appearance(const Appearance &appearance, const Appearance &expected,
                                std::string &error);
    TerminalProfile read_terminal_profile() const;
    ProfileSave save_terminal_profile(const TerminalProfile &profile, const TerminalProfile &expected,
                                      std::string &error);

private:
    ThemeManager();
    ~ThemeManager();
    std::shared_ptr<Theme> theme_;
    Appearance appearance_;
    TerminalProfile terminal_profile_;
    std::string active_id_{"dark"};
    int scale_{100};
    int spacing_{8};
    int control_height_{36};
    int watch_fd_{-1};
    int watch_{-1};
    bool dark_{true};
    bool profile_enabled_{false};
};

inline int ui_px(int value) { return ThemeManager::instance().scale(value); }

inline Theme &current_theme() {
    return ThemeManager::instance().current();
}

} // namespace SzpontUI
