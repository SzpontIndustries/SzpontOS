#pragma once

#include <string>
#include <vector>

namespace SzpontUI { struct Appearance; }

namespace SzpontDesktop {

struct DesktopConfig {
    std::string wallpaper{"auto"};
    std::string terminal{"/usr/bin/szponterm"};
    std::string taskbar_align{"center"};
    int panel_height{48};
    std::vector<std::string> pinned_apps{"szponter", "szponterm", "szpontview", "szpontedit", "szpontsettings"};
    std::vector<std::string> autostart;
    int window_radius{8};
    int border_width{1};

    void apply(const SzpontUI::Appearance &appearance);
    // Session defaults, before the desktop applies the live Appearance profile.
    static DesktopConfig load();
    // Read only the named file over the built-in defaults.
    static DesktopConfig load(const std::string &path);
};

} // namespace SzpontDesktop
