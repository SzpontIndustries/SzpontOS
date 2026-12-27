#pragma once

#include "settings_presets.hpp"
#include "XdgApp.hpp"

namespace SettingsTransfer {
using SettingsPresets::Draft;
inline constexpr auto header = SzpontDesktop::XdgRegistry::settings_header;
inline constexpr const char *invalid = "Invalid or unsupported settings backup.";
inline constexpr size_t limit = header.size() + SettingsPresets::limit;

inline bool artwork(const std::string &path) {
    return path == "auto" || path == "/usr/share/artwork/szpont-dark.png" ||
           path == "/usr/share/artwork/szpont-light.png" || path == "/usr/share/artwork/wallpaper.jpg";
}

// V1 wraps the checksummed, fixed-size field list of SzpontPreset/1. Reserve
// two slots instead of transferring an executable or a personal image path.
inline std::string encode(Draft draft) {
    draft.term.shell = "/bin/sh";
    if (!artwork(draft.look.wallpaper)) draft.look.wallpaper = "/-";
    return std::string(header) + draft.encode();
}

inline const char *decode(const std::string &bytes, const Draft &local, Draft &out) {
    if (bytes.size() > limit || bytes.compare(0, header.size(), header)) return invalid;
    auto payload = bytes.substr(header.size());
    std::vector<std::string> lines;
    // Check the reserved slots before the preset validator can probe a shell.
    if (!SettingsPresets::parse_fields(payload, lines) || lines[28] != "/bin/sh" ||
        (lines[13] != "/-" && !artwork(lines[13])) || !SzpontUI::PinIntent::valid_id(lines[10]))
        return invalid;
    if (auto error = out.decode(payload)) return error == SettingsPresets::invalid ? invalid : error;
    out.term.shell = local.term.shell;
    if (out.look.wallpaper == "/-") out.look.wallpaper = local.look.wallpaper;
    return nullptr;
}

inline void copy_desktop(SzpontUI::Appearance &to, const SzpontUI::Appearance &from) {
    to.taskbar_align = from.taskbar_align;
    to.panel_height = from.panel_height;
    to.has_pinned_apps = from.has_pinned_apps;
    to.pinned_apps = from.pinned_apps;
}
} // namespace SettingsTransfer
