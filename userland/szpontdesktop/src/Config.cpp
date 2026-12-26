#include "Config.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {
namespace {
using SzpontUI::ProfileIO::integer;
using SzpontUI::ProfileIO::trim;

bool valid_name(const std::string &name) {
    return !name.empty() && name.size() <= NAME_MAX && name != "." && name != ".." &&
           name.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") ==
               std::string::npos;
}

bool valid_path(const std::string &path) {
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX) return false;
    size_t start = 1;
    for (;;) {
        auto end = path.find('/', start);
        if (!valid_name(path.substr(start, end - start))) return false;
        if (end == std::string::npos) return true;
        start = end + 1;
    }
}

bool valid_command(const std::string &command) {
    // launch() accepts desktop IDs or an Exec-style command, not a shell line.
    auto args = command.find_first_of(" \t");
    auto program = command.substr(0, args);
    if (!valid_name(program) && !valid_path(program)) return false;
    if (args == std::string::npos) return true;
    bool quoted = false;
    for (size_t i = args; i < command.size(); ++i) {
        char c = command[i];
        if (c == '"') quoted = !quoted;
        else if (c == '\\') {
            if (++i == command.size() || command[i] == '%') return false;
        } else if (c == '%') {
            if (++i == command.size() || command[i] != '%') return false;
        } else if (!quoted && std::string_view(";|&<>`$'").find(c) != std::string_view::npos) {
            return false;
        }
    }
    return !quoted;
}

void read_list(const std::string &value, std::vector<std::string> &target,
               bool (*valid)(const std::string &)) {
    std::vector<std::string> items;
    if (!value.empty()) {
        size_t start = 0;
        for (;;) {
            auto end = value.find(',', start);
            auto item = trim(value.substr(start, end - start));
            if (!valid(item)) return;
            if (std::find(items.begin(), items.end(), item) == items.end())
                items.push_back(std::move(item));
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    target.swap(items);
}

void read_record(DesktopConfig &cfg, const std::string &line) {
    for (unsigned char c : line)
        if ((c < ' ' && c != '\t') || c == 127) return;
    auto eq = line.find('=');
    if (eq == std::string::npos) return;
    auto key = trim(line.substr(0, eq));
    auto value = trim(line.substr(eq + 1));
    if (key == "wallpaper") {
        if (value == "auto" || (!value.empty() && value.front() == '/' && value.back() != '/'))
            cfg.wallpaper = value;
    } else if (key == "terminal") {
        struct stat status {};
        if (valid_path(value) && stat(value.c_str(), &status) == 0 && S_ISREG(status.st_mode) &&
            access(value.c_str(), X_OK) == 0) cfg.terminal = value;
    } else if (key == "taskbar_align") {
        if (value == "center" || value == "left") cfg.taskbar_align = value;
    } else if (key == "panel_height") {
        integer(value, 28, 64, cfg.panel_height);
    } else if (key == "window_radius") {
        integer(value, 0, 24, cfg.window_radius);
    } else if (key == "border_width") {
        integer(value, 0, 4, cfg.border_width);
    } else if (key == "pinned_apps" || key == "dock_pinned") {
        read_list(value, cfg.pinned_apps, valid_name);
    } else if (key == "autostart") {
        read_list(value, cfg.autostart, valid_command);
    }
}

void overlay(DesktopConfig &cfg, const std::string &path) {
    constexpr off_t max_file = 32768;
    constexpr size_t max_record = 510;
    struct stat status {};
    if (path.find('\0') != std::string::npos || stat(path.c_str(), &status) != 0 ||
        !S_ISREG(status.st_mode) || status.st_size <= 0 || status.st_size > max_file) return;
    FILE *file = fopen(path.c_str(), "r");
    if (!file) return;
    std::string text(status.st_size, '\0');
    bool complete = fread(text.data(), 1, text.size(), file) == text.size() &&
                    fgetc(file) == EOF && !ferror(file);
    fclose(file);
    if (!complete) return;

    // Never interpret the tail of an oversized record as a separate setting.
    size_t start = 0;
    while (start < text.size()) {
        auto end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        auto len = end - start;
        if (len && text[end - 1] == '\r') --len;
        if (len <= max_record) read_record(cfg, text.substr(start, len));
        start = end + 1;
    }
}
} // namespace

void DesktopConfig::apply(const SzpontUI::Appearance &appearance) {
    if (!appearance.wallpaper.empty()) wallpaper = appearance.wallpaper;
    if (appearance.taskbar_align == "center" || appearance.taskbar_align == "left")
        taskbar_align = appearance.taskbar_align;
    if (appearance.has_pinned_apps) read_list(trim(appearance.pinned_apps), pinned_apps, valid_name);
    if (appearance.panel_height >= 28 && appearance.panel_height <= 64)
        panel_height = appearance.panel_height;
    if (appearance.window_radius >= 0 && appearance.window_radius <= 24)
        window_radius = appearance.window_radius;
    if (appearance.border_width >= 0 && appearance.border_width <= 4)
        border_width = appearance.border_width;
}

DesktopConfig DesktopConfig::load() {
    auto cfg = load("/etc/szpontdesktop.conf");
    if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg == '/')
        overlay(cfg, std::string(xdg) + "/szpontdesktop.conf");
    else if (const char *home = getenv("HOME"); home && *home == '/')
        overlay(cfg, std::string(home) + "/.config/szpontdesktop.conf");
    return cfg;
}

DesktopConfig DesktopConfig::load(const std::string &path) {
    DesktopConfig cfg;
    overlay(cfg, path);
    return cfg;
}

} // namespace SzpontDesktop
