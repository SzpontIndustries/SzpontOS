#include "Config.hpp"
#include <SzpontUI/Theme/Theme.hpp>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>

namespace SzpontDesktop {

static void trim(std::string &s) {
    size_t start = s.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) {
        s.clear();
        return;
    }
    size_t end = s.find_last_not_of(" \t\r\n");
    s = s.substr(start, end - start + 1);
}

static std::vector<std::string> split_csv(const std::string &s) {
    std::vector<std::string> res;
    std::string cur;
    for (char c : s) {
        if (c == ',') {
            trim(cur);
            if (!cur.empty()) res.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    trim(cur);
    if (!cur.empty()) res.push_back(cur);
    return res;
}

void DesktopConfig::apply(const SzpontUI::Appearance &appearance) {
    if (!appearance.wallpaper.empty()) wallpaper = appearance.wallpaper;
    if (appearance.taskbar_align == "center" || appearance.taskbar_align == "left")
        taskbar_align = appearance.taskbar_align;
    if (appearance.has_pinned_apps) pinned_apps = split_csv(appearance.pinned_apps);
    if (appearance.panel_height >= 28 && appearance.panel_height <= 64)
        panel_height = appearance.panel_height;
    if (appearance.window_radius >= 0 && appearance.window_radius <= 24)
        window_radius = appearance.window_radius;
    if (appearance.border_width >= 0 && appearance.border_width <= 4)
        border_width = appearance.border_width;
}

DesktopConfig DesktopConfig::load(const std::string &path) {
    DesktopConfig cfg;
    FILE *f = fopen(path.c_str(), "r");
    if (!f) {
        // Fallback to ~/.config/szpontdesktop.conf
        const char *home = getenv("HOME");
        if (home) {
            std::string user_cfg = std::string(home) + "/.config/szpontdesktop.conf";
            f = fopen(user_cfg.c_str(), "r");
        }
    }
    if (!f) return cfg;

    char line[512];
    while (fgets(line, sizeof(line), f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '#' || *p == ';' || *p == '[' || *p == '\n' || *p == '\r' || *p == '\0') {
            continue;
        }

        char *eq = strchr(p, '=');
        if (!eq) continue;

        *eq = '\0';
        std::string key = p;
        std::string val = eq + 1;
        trim(key);
        trim(val);

        if (key == "wallpaper") {
            if (!val.empty()) cfg.wallpaper = val;
        } else if (key == "terminal") {
            if (!val.empty()) cfg.terminal = val;
        } else if (key == "taskbar_align") {
            if (val == "center" || val == "left") cfg.taskbar_align = val;
        } else if (key == "panel_height") {
            cfg.panel_height = atoi(val.c_str());
            if (cfg.panel_height < 28) cfg.panel_height = 28;
            if (cfg.panel_height > 64) cfg.panel_height = 64;
        } else if (key == "pinned_apps" || key == "dock_pinned") {
            cfg.pinned_apps = split_csv(val);
        } else if (key == "autostart") {
            cfg.autostart = split_csv(val);
        } else if (key == "window_radius") {
            cfg.window_radius = atoi(val.c_str());
            if (cfg.window_radius < 0) cfg.window_radius = 0;
            if (cfg.window_radius > 24) cfg.window_radius = 24;
        } else if (key == "border_width") {
            cfg.border_width = atoi(val.c_str());
            if (cfg.border_width < 0) cfg.border_width = 0;
            if (cfg.border_width > 4) cfg.border_width = 4;
        }
    }

    fclose(f);
    return cfg;
}

} // namespace SzpontDesktop
