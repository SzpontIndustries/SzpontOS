#pragma once

#include "settings_preset_journal.hpp"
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

struct Draft {
    session_settings_t session{};
    SzpontUI::Appearance look;
    SzpontTerminal::TerminalProfile term;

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
        std::string bytes = "SzpontPreset/1\n";
        for (const auto &f : fields()) bytes += f.value + '\n';
        return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
    }

    const char *decode(const std::string &bytes) {
        using SzpontUI::ProfileIO::integer;
        std::vector<std::string> lines;
        if (!parse_fields(bytes, lines)) return invalid;
        if (!session_setting(&session, "TZ", lines[3].c_str())) return "Time zone unavailable";
        std::string record = "LANG=" + lines[1] + "\nXKB_DEFAULT_LAYOUT=" + lines[2] + "\nTZ=" + lines[3] +
            "\nKEYBOARD_REPEAT=" + lines[4] + "\nKEYBOARD_DELAY_MS=" + lines[5] + "\nKEYBOARD_RATE_HZ=" + lines[6] +
            "\nPOINTER_ACCEL=" + lines[7] + "\nPOINTER_THRESHOLD=" + lines[8] + "\nDPMS_OFF_MINUTES=" + lines[9];
        if (record.size() >= 255 || session_parse_profile(record.data(), &session)) return invalid;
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
        if (!SzpontTerminal::shell_available(term.shell)) return "Unavailable. Choose an executable program.";
        return nullptr;
    }
};
} // namespace SettingsPresets
