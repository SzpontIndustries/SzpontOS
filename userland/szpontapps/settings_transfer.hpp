#pragma once

#include "settings_presets.hpp"
#include "settings_mime_transfer.hpp"
#include "settings_display_transfer.hpp"
#include "settings_directories_transfer.hpp"

namespace SettingsTransfer {
using SettingsPresets::Draft;
inline constexpr auto header = SzpontDesktop::XdgRegistry::settings_header;
inline constexpr const char *invalid = "Invalid or unsupported settings backup.";
inline constexpr size_t limit = header.size() + SettingsPresets::limit + Screen::limit + Directories::limit + Mime::limit;

inline bool artwork(const std::string &path) {
    return path == "auto" || path == "/usr/share/artwork/szpont-dark.png" ||
           path == "/usr/share/artwork/szpont-light.png" || path == "/usr/share/artwork/wallpaper.jpg";
}

// V1 wraps the checksummed, fixed-size field list of SzpontPreset/1. Reserve
// two slots instead of transferring an executable or a personal image path.
inline std::string encode(Draft draft, const Mime::Registry::Choices &choices = {},
                          const std::optional<Screen::Mode> &screen = {},
                          const std::optional<Directories::Locations> &dirs = {}) {
    draft.term.shell = "/bin/sh";
    if (!artwork(draft.look.wallpaper)) draft.look.wallpaper = "/-";
    auto section = Mime::encode(choices);
    if (!choices.empty() && section.empty()) return {};
    auto display = screen ? screen->encode() : std::string{};
    if (screen && display.empty()) return {};
    auto locations = dirs ? Directories::encode(*dirs) : std::string{};
    if (dirs && locations.empty()) return {};
    return std::string(header) + draft.encode() + display + locations + section;
}

inline bool unpack(const std::string &bytes, std::string &payload, Mime::Registry::Choices &choices,
                   std::optional<Screen::Mode> *screen = nullptr,
                   std::optional<Directories::Locations> *dirs = nullptr) {
    if (bytes.size() > limit || bytes.compare(0, header.size(), header)) return false;
    size_t pos = header.size();
    for (int i = 0; i < 30; ++i) {
        pos = bytes.find('\n', pos);
        if (pos == bytes.npos) return false;
        ++pos;
    }
    payload = bytes.substr(header.size(), pos - header.size());
    std::vector<std::string> lines;
    // Check the reserved slots before the preset validator can probe a shell.
    if (!SettingsPresets::parse_fields(payload, lines) || lines[28] != "/bin/sh" ||
        (lines[13] != "/-" && !artwork(lines[13])) || !SzpontUI::PinIntent::valid_id(lines[10]))
        return false;
    auto tail = std::string_view(bytes).substr(pos);
    std::optional<Screen::Mode> mode;
    std::optional<Directories::Locations> locations;
    if (!Screen::consume(tail, mode) || !Directories::consume(tail, locations) || !Mime::decode(tail, choices)) return false;
    if (dirs) *dirs = std::move(locations);
    if (screen) *screen = std::move(mode);
    return true;
}

inline const char *decode(const std::string &bytes, const Draft &local, Draft &out,
                          Mime::Registry::Choices *mime = nullptr, std::optional<Screen::Mode> *screen = nullptr,
                          std::optional<Directories::Locations> *dirs = nullptr) {
    std::string payload;
    Mime::Registry::Choices choices;
    if (!unpack(bytes, payload, choices, screen, dirs)) return invalid;
    if (auto error = out.decode(payload)) return error == SettingsPresets::invalid ? invalid : error;
    out.term.shell = local.term.shell;
    if (out.look.wallpaper == "/-") out.look.wallpaper = local.look.wallpaper;
    if (mime) *mime = std::move(choices);
    return nullptr;
}

inline void copy_desktop(SzpontUI::Appearance &to, const SzpontUI::Appearance &from) {
    to.taskbar_align = from.taskbar_align;
    to.panel_height = from.panel_height;
    to.has_pinned_apps = from.has_pinned_apps;
    to.pinned_apps = from.pinned_apps;
}
} // namespace SettingsTransfer
