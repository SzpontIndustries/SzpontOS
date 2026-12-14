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
    static DesktopConfig load(const std::string &path = "/etc/szpontdesktop.conf");
};

} // namespace SzpontDesktop
