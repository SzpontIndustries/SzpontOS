#pragma once

#include "settings_preset_journal.hpp"
#include "settings_display_transfer.hpp"
#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <string_view>

namespace SettingsPresets {
enum Section { Language, Layout, Zone, Input, Look, Terminal, Count };
inline constexpr const char *sections[] = {"Language", "Keyboard layout", "Time zone", "Keyboard & Pointer",
                                          "Appearance", "Terminal"};
inline constexpr const char *invalid = "Invalid or unsupported preset.";
inline constexpr const char *io_error = "Preset changed or inaccessible. Refresh and retry.";

struct Field {
    Section section;
    const char *label;
    std::string value;
};

// Named presets are local to this account. Unlike a portable backup, require
// the exact connector, monitor, routing and timing, never a similar mode.
struct PresetDisplay {
    SettingsTransfer::Screen::Mode mode;
    std::string monitor, topology, key;

    static PresetDisplay capture(const SzpontUI::DisplayMode &m) {
        return {{m.name, m.width, m.height, m.millihertz}, m.monitor_id, m.topology_id, m.key};
    }

    const SzpontUI::DisplayMode *match(const std::vector<SzpontUI::DisplayMode> &modes) const {
        auto active = mode.current(modes);
        if (!active || active->name != mode.connector || active->monitor_id != monitor ||
            active->topology_id != topology) return nullptr;
        for (const auto &m : modes)
            if (m.output == active->output && m.key == key && m.monitor_id == monitor && m.topology_id == topology &&
                m.width == mode.width && m.height == mode.height && m.millihertz == mode.millihertz) return &m;
        return nullptr;
    }

    bool decode(const std::vector<std::string> &lines) {
        using SzpontUI::ProfileIO::integer;
        mode.connector = lines[29];
        monitor = lines[33];
        topology = lines[34];
        key = lines[35];
        auto decimal = [](std::string_view n) {
            return !n.empty() && n.size() <= 20 && n.find_first_not_of("0123456789") == n.npos;
        };
        if (mode.connector.empty() || mode.connector.size() > 96 ||
            !integer(lines[30], 1, 65535, mode.width) || !integer(lines[31], 1, 65535, mode.height) ||
            !integer(lines[32], 0, 10000000, mode.millihertz) || monitor.empty() ||
            (monitor[0] != 'E' && monitor[0] != 'F') || !decimal(std::string_view(monitor).substr(1)) ||
            !decimal(topology)) return false;
        auto prefix = mode.connector + " " + lines[30] + " " + lines[31] + " ";
        if (key.rfind(prefix, 0)) return false;
        // Remaining RandR timing fields: dot clock through mode flags.
        std::string_view rest(key);
        rest.remove_prefix(prefix.size());
        for (int i = 0; i < 8; ++i) {
            auto end = rest.find(' ');
            if (end == rest.npos || !decimal(rest.substr(0, end))) return false;
            rest.remove_prefix(end + 1);
        }
        return decimal(rest);
    }
};

struct Draft {
    session_settings_t session{};
    SzpontUI::Appearance look;
    SzpontTerminal::TerminalProfile term;
    std::optional<PresetDisplay> display{};
    SettingsTransfer::Mime::Registry::Choices mime{};
    SettingsTransfer::Bindings::Section shortcuts{};
    SettingsTransfer::Editor::Section editor{};
    SettingsTransfer::Viewer::Section viewer{};

    // The ordered v1 schema also drives the preview. No system settings,
    // environment blocks or application commands are copied from disk.
    std::vector<Field> fields() const {
        using std::to_string;
        const auto &in = session.input;
        return {
            {Language, "Language", session.lang + 5}, {Layout, "Keyboard layout", session_layout(&session)},
            {Zone, "Time zone", session.zone + 3}, {Input, "Key repeat", to_string(in.repeat)},
            {Input, "Repeat delay", to_string(in.delay_ms)}, {Input, "Repeat rate", to_string(in.rate_hz)},
            {Input, "Pointer speed", to_string(in.acceleration)}, {Input, "Pointer threshold", to_string(in.threshold)},
            {Input, "Screen power", to_string(session.dpms_minutes)},
            {Look, "Theme", look.theme}, {Look, "Scale", to_string(look.scale)}, {Look, "Accent", look.accent},
            {Look, "Wallpaper", look.wallpaper}, {Look, "Taskbar alignment", look.taskbar_align},
            {Look, "Panel height", to_string(look.panel_height)}, {Look, "Window radius", to_string(look.window_radius)},
            {Look, "Border width", to_string(look.border_width)}, {Look, "Custom pins", to_string(look.has_pinned_apps)},
            {Look, "Pinned applications", look.pinned_apps},
            {Terminal, "Font size (px)", to_string(term.font_size)}, {Terminal, "Cursor style", term.cursor_style},
            {Terminal, "Blinking cursor", to_string(term.cursor_blink)}, {Terminal, "Color palette", term.palette},
            {Terminal, "Scrollback lines", to_string(term.scrollback)}, {Terminal, "Tab bar", term.tab_mode},
            {Terminal, "Status bar", to_string(term.status_bar)}, {Terminal, "Inner padding", term.padding},
            {Terminal, "Shell (new tabs)", term.shell}
        };
    }

    std::string encode() const {
        // Keep the fixed v1 field indices for recovery and portable backups.
        std::string bytes = editor || viewer ? "SzpontPreset/5\n" : shortcuts ? "SzpontPreset/4\n" : !mime.empty() ? "SzpontPreset/3\n" :
                            display ? "SzpontPreset/2\n" : "SzpontPreset/1\n";
        for (const auto &f : fields()) bytes += f.value + '\n';
        if (display) {
            const auto &m = display->mode;
            bytes += m.connector + '\n' + std::to_string(m.width) + '\n' + std::to_string(m.height) + '\n' +
                     std::to_string(m.millihertz) + '\n' + display->monitor + '\n' + display->topology + '\n' + display->key + '\n';
        }
        if (editor || viewer) bytes += '\0';
        if (editor) {
            auto record = SettingsTransfer::Editor::bytes(*editor);
            if (record.empty()) return {};
            bytes += SettingsTransfer::Editor::header;
            bytes += record;
        }
        if (viewer) {
            auto record = SettingsTransfer::Viewer::bytes(*viewer);
            if (record.empty()) return {};
            bytes += SettingsTransfer::Viewer::header;
            bytes += record;
        }
        if (shortcuts) {
            auto section = SettingsTransfer::Bindings::encode(*shortcuts);
            if (section.empty()) return {};
            bytes += section;
        }
        if (!mime.empty()) {
            auto section = SettingsTransfer::Mime::encode(mime);
            if (section.empty() || section.size() > SettingsTransfer::Mime::limit) return {};
            bytes += section;
        }
        return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
    }

    // A MIME-only restore must not depend on installed themes, shells or
    // zoneinfo. Validate both checksums and leave all other fields local.
    const char *decode_associations(const std::string &bytes) {
        std::vector<std::string> lines;
        return parse_fields(bytes, lines, &mime) && !mime.empty() ? nullptr : invalid;
    }

    // Validate the complete wire record without depending on the receiving
    // account's installed time zones or executables. Activation checks both.
    const char *decode_record(const std::string &bytes) {
        using SzpontUI::ProfileIO::integer;
        std::vector<std::string> lines;
        if (!parse_fields(bytes, lines, &mime, &shortcuts, &editor, &viewer)) return invalid;
        display.reset();
        if (lines.size() == 37 && !display.emplace().decode(lines)) return invalid;
        const auto &zone = lines[3];
        if (zone != ":/etc/localtime" && (zone.empty() || zone.size() > 47 || zone.front() == '/' || zone.back() == '/' ||
            zone.find("//") != zone.npos || zone.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-/") != zone.npos)) return invalid;
        strcpy(session.zone, ("TZ=" + zone).c_str());
        auto &input = session.input;
        if (!session_setting(&session, "LANG", lines[1].c_str()) ||
            !session_setting(&session, "XKB_DEFAULT_LAYOUT", lines[2].c_str()) ||
            !integer(lines[4], 0, 1, input.repeat) || !integer(lines[5], SESSION_DELAY_MIN, SESSION_DELAY_MAX, input.delay_ms) ||
            !integer(lines[6], SESSION_RATE_MIN, SESSION_RATE_MAX, input.rate_hz) || !integer(lines[7], 1, 8, input.acceleration) ||
            !integer(lines[8], 0, 20, input.threshold) || !integer(lines[9], 0, 65535 / 60, session.dpms_minutes) ||
            session_dpms_index(session.dpms_minutes) < 0) return invalid;
        auto flag = [](const std::string &text, bool &out) {
            out = text == "1";
            return out || text == "0";
        };
        auto one_of = [](const std::string &value, std::initializer_list<std::string_view> choices) {
            return std::find(choices.begin(), choices.end(), value) != choices.end();
        };
        look.theme = lines[10];
        look.accent = lines[12];
        look.wallpaper = lines[13];
        look.taskbar_align = lines[14];
        look.pinned_apps = lines[19];
        if (!integer(lines[11], 100, 200, look.scale) || !one_of(lines[11], {"100", "125", "150", "200"}) ||
            !one_of(look.accent, {"auto", "turquoise", "emerald", "cyan", "teal"}) ||
            (look.wallpaper != "auto" && (look.wallpaper.empty() || look.wallpaper.front() != '/')) ||
            !one_of(look.taskbar_align, {"left", "center"}) || !integer(lines[15], 34, 64, look.panel_height) ||
            !integer(lines[16], 0, 24, look.window_radius) || !integer(lines[17], 0, 4, look.border_width) ||
            !flag(lines[18], look.has_pinned_apps)) return invalid;
        if (!look.pinned_apps.empty()) {
            for (size_t p = 0;;) {
                auto end = look.pinned_apps.find(',', p);
                if (!SzpontUI::PinIntent::valid_id(look.pinned_apps.substr(p, end - p))) return invalid;
                if (end == std::string::npos) break;
                p = end + 1;
            }
        }
        term.cursor_style = lines[21];
        term.palette = lines[23];
        term.tab_mode = lines[25];
        term.padding = lines[27];
        term.shell = lines[28];
        if (!integer(lines[20], 10, 28, term.font_size) || !flag(lines[22], term.cursor_blink) ||
            !integer(lines[24], 500, 20000, term.scrollback) || !flag(lines[26], term.status_bar) ||
            !one_of(term.cursor_style, {"block", "underline", "beam"}) ||
            !one_of(term.palette, {"theme", "emerald", "cyber", "contrast"}) ||
            !one_of(term.tab_mode, {"always", "multiple", "never"}) ||
            !one_of(term.padding, {"compact", "normal", "relaxed"}) || encode() != bytes) return invalid;
        return nullptr;
    }

    const char *decode(const std::string &bytes) {
        if (auto error = decode_record(bytes)) return error;
        auto zone = std::string(session.zone + 3);
        if (!session_setting(&session, "TZ", zone.c_str())) return "Time zone unavailable";
        if (!SzpontTerminal::shell_available(term.shell)) return "Unavailable. Choose an executable program.";
        return nullptr;
    }
};
} // namespace SettingsPresets
