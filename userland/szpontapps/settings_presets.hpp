#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <string_view>

namespace SettingsPresets {
using SzpontSession::FileSnapshot;
enum Section { Language, Layout, Zone, Input, Look, Terminal, Count };
inline constexpr const char *sections[] = {"Language", "Keyboard layout", "Time zone", "Keyboard & Pointer",
                                          "Appearance", "Terminal"};
inline constexpr size_t limit = 8192;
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
        if (bytes.size() > limit || bytes.empty() || bytes.back() != '\n') return invalid;
        std::vector<std::string> lines;
        for (size_t p = 0; p < bytes.size();) {
            auto end = bytes.find('\n', p);
            if (lines.size() >= 30 || end - p > 1024) return invalid;
            auto line = bytes.substr(p, end - p);
            for (unsigned char c : line) if (c < 32 || c == 127) return invalid;
            lines.push_back(std::move(line));
            p = end + 1;
        }
        if (lines.size() != 30 || lines.front() != "SzpontPreset/1") return invalid;
        size_t payload = bytes.size() - lines.back().size() - 1;
        if (lines.back() != std::to_string(settings_hash(bytes.data(), payload))) return invalid;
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

inline bool valid_name(const std::string &name) {
    if (name.empty() || name.size() > 64 || name.front() == '.' || name.front() == ' ' || name.back() == ' ') return false;
    for (unsigned char c : name) if (c < 32 || c == 127 || c == '/') return false;
    return true;
}

struct Store {
    std::string root;
    bool open(bool create) {
        const char *home = getenv("HOME");
        if (!home || *home != '/' || strlen(home) > 200) return false;
        struct stat st{};
        if (lstat(home, &st) || !S_ISDIR(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0022)) return false;
        root = (strcmp(home, "/") ? std::string(home) : std::string{}) + "/.config/szpontos/presets";
        return settings_config_root(home, root.c_str(), create ? SETTINGS_CREATE : SETTINGS_EXISTING) &&
               !lstat(root.c_str(), &st) && !(st.st_mode & 0077);
    }

    std::string path(const std::string &name) const { return root + "/" + name + ".preset"; }

    bool list(std::vector<std::string> &names) const {
        DIR *dir = opendir(root.c_str());
        if (!dir) return false;
        bool ok = false;
        for (;;) {
            errno = 0;
            auto *item = readdir(dir);
            if (!item) { ok = !errno; break; }
            std::string name(item->d_name);
            if (name.size() <= 7 || name.compare(name.size() - 7, 7, ".preset")) continue;
            name.resize(name.size() - 7);
            if (!valid_name(name)) continue;
            if (names.size() >= 256) break;
            names.push_back(std::move(name));
        }
        std::sort(names.begin(), names.end());
        return !closedir(dir) && ok;
    }

    bool read(const std::string &name, FileSnapshot &file) const {
        return valid_name(name) && file.capture(path(name), limit) && file.base.filesystem &&
               file.original.st_uid == geteuid() && !(file.original.st_mode & 0077) && file.original.st_nlink == 1;
    }

    bool create(const std::string &name, const std::string &bytes) const {
        file_version_t published{};
        return valid_name(name) && bytes.size() <= limit &&
               SzpontSession::replace_text(path(name), bytes, 0600, {}, published) && settings_sync_directory(root.c_str());
    }

    bool move(const FileSnapshot &source, const std::string &name, bool remove) const {
        if (!source.base.filesystem || source.path.substr(0, source.path.rfind('/')) != root ||
            (!remove && !valid_name(name))) return false;
        return !szpont_publish_file(source.path.c_str(), remove ? nullptr : path(name).c_str(),
                                    remove ? 0 : RENAME_NOREPLACE, &source.base, nullptr) && settings_sync_directory(root.c_str());
    }

    // A private import may outlive the active appearance. On a read error,
    // keep the image rather than breaking a preset we could not inspect.
    static bool retains(const std::string &image) {
        Store store;
        if (!store.open(false)) return errno != ENOENT;
        std::vector<std::string> names;
        if (!store.list(names)) return true;
        for (const auto &name : names) {
            FileSnapshot file;
            if (!store.read(name, file) || file.data.find("\n" + image + "\n") != std::string::npos) return true;
        }
        return false;
    }
};
} // namespace SettingsPresets
