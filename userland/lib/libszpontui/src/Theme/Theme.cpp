#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include <SzpontUI/Theme/SzpontTheme.hpp>
#include <SzpontUI/Theme/TerminalAppearance.h>
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontUI {
namespace {

using Entries = std::map<std::string, std::string>;
constexpr const char *system_themes = "/usr/share/szpontui/themes";

std::string trim(const std::string &text) {
    auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string::npos) return {};
    return text.substr(first, text.find_last_not_of(" \t\r\n") - first + 1);
}

std::string xdg_path(const char *variable, const char *suffix) {
    const char *base = getenv(variable);
    if (base && *base == '/') return base;
    const char *home = getenv("HOME");
    return home && *home == '/' ? std::string(home) + suffix : std::string{};
}

std::string profile_directory() {
    auto base = xdg_path("XDG_CONFIG_HOME", "/.config");
    return base.empty() ? base : base + "/szpontos";
}

std::string user_themes() {
    auto base = xdg_path("XDG_DATA_HOME", "/.local/share");
    return base.empty() ? base : base + "/szpontui/themes";
}

bool read_ini(const std::string &path, Entries &entries) {
    struct stat status {};
    if (stat(path.c_str(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size > 32768) return false;

    FILE *file = fopen(path.c_str(), "r");
    if (!file) return false;
    std::string section;
    char line[2048];
    bool good = true;
    while (fgets(line, sizeof(line), file)) {
        if (strlen(line) == sizeof(line) - 1) { good = false; break; }
        auto text = trim(line);
        if (text.empty() || text.front() == '#' || text.front() == ';') continue;
        if (text.front() == '[' && text.back() == ']') {
            section = trim(text.substr(1, text.size() - 2)) + ".";
            continue;
        }
        auto equal = text.find('=');
        if (equal == std::string::npos || equal == 0) { good = false; break; }
        entries[section + trim(text.substr(0, equal))] = trim(text.substr(equal + 1));
    }
    good = good && !ferror(file);
    fclose(file);
    return good;
}

bool valid_id(const std::string &id) {
    return !id.empty() && id.size() <= 48 &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789-_") ==
               std::string::npos;
}

bool valid_scale(int scale) {
    return scale == 100 || scale == 125 || scale == 150 || scale == 200;
}

bool valid_accent(const std::string &accent) {
    return accent == "auto" || accent == "turquoise" || accent == "emerald" ||
           accent == "cyan" || accent == "teal";
}

bool integer(const std::string &value, int minimum, int maximum, int &out) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
        value.size() > 6) return false;
    int number = atoi(value.c_str());
    if (number < minimum || number > maximum) return false;
    out = number;
    return true;
}

class FileTheme final : public Theme {
public:
    enum { Background, Surface, Hover, Active, Border, Accent, AccentHover, AccentActive,
           AccentText, Text, Secondary, Muted, Control, ControlBorder, ControlHover,
           Success, Warning, Danger, ColorCount };
    std::array<Color, ColorCount> colors;
    std::array<int, 3> radius;
    std::array<Font, 4> fonts;
    Color background() const override { return colors[Background]; }
    Color surface() const override { return colors[Surface]; }
    Color surface_hover() const override { return colors[Hover]; }
    Color surface_active() const override { return colors[Active]; }
    Color surface_border() const override { return colors[Border]; }
    Color accent() const override { return colors[Accent]; }
    Color accent_hover() const override { return colors[AccentHover]; }
    Color accent_active() const override { return colors[AccentActive]; }
    Color accent_text() const override { return colors[AccentText]; }
    Color text_primary() const override { return colors[Text]; }
    Color text_secondary() const override { return colors[Secondary]; }
    Color text_muted() const override { return colors[Muted]; }
    Color control_bg() const override { return colors[Control]; }
    Color control_border() const override { return colors[ControlBorder]; }
    Color control_hover() const override { return colors[ControlHover]; }
    Color success() const override { return colors[Success]; }
    Color warning() const override { return colors[Warning]; }
    Color danger() const override { return colors[Danger]; }
    int corner_radius_card() const override { return radius[0]; }
    int corner_radius_button() const override { return radius[1]; }
    int corner_radius_input() const override { return radius[2]; }
    Font default_font() const override { return fonts[0]; }
    Font title_font() const override { return fonts[1]; }
    Font caption_font() const override { return fonts[2]; }
    Font mono_font() const override { return fonts[3]; }
};

void apply_accent_override(FileTheme &theme, bool dark, const std::string &accent) {
    if (accent.empty() || accent == "auto") return;
    if (accent == "turquoise") {
        theme.colors[FileTheme::Accent]       = Color::from_hex(dark ? "#2DD4BF" : "#0D8A78");
        theme.colors[FileTheme::AccentHover]  = Color::from_hex(dark ? "#5EEAD4" : "#0A7263");
        theme.colors[FileTheme::AccentActive] = Color::from_hex(dark ? "#14B8A6" : "#085B4F");
        theme.colors[FileTheme::AccentText]   = Color::from_hex(dark ? "#05201D" : "#FFFFFF");
    } else if (accent == "emerald") {
        theme.colors[FileTheme::Accent]       = Color::from_hex(dark ? "#22E568" : "#0E8345");
        theme.colors[FileTheme::AccentHover]  = Color::from_hex(dark ? "#52F28B" : "#0B6B38");
        theme.colors[FileTheme::AccentActive] = Color::from_hex(dark ? "#16B850" : "#08552C");
        theme.colors[FileTheme::AccentText]   = Color::from_hex(dark ? "#04210E" : "#FFFFFF");
    } else if (accent == "cyan") {
        theme.colors[FileTheme::Accent]       = Color::from_hex(dark ? "#22D3EE" : "#0E7490");
        theme.colors[FileTheme::AccentHover]  = Color::from_hex(dark ? "#67E8F9" : "#0B5E75");
        theme.colors[FileTheme::AccentActive] = Color::from_hex(dark ? "#06B6D4" : "#08495C");
        theme.colors[FileTheme::AccentText]   = Color::from_hex(dark ? "#041E26" : "#FFFFFF");
    } else if (accent == "teal") {
        theme.colors[FileTheme::Accent]       = Color::from_hex(dark ? "#14B8A6" : "#0F766E");
        theme.colors[FileTheme::AccentHover]  = Color::from_hex(dark ? "#2DD4BF" : "#115E59");
        theme.colors[FileTheme::AccentActive] = Color::from_hex(dark ? "#0D9488" : "#134E4A");
        theme.colors[FileTheme::AccentText]   = Color::from_hex(dark ? "#041F1C" : "#FFFFFF");
    }
}

struct ThemeDefinition {
    std::shared_ptr<FileTheme> theme;
    std::string name;
    int spacing{8};
    int control_height{36};
    bool dark{true};
};

bool load_theme(const std::string &directory, const std::string &id, int scale, ThemeDefinition &definition) {
    if (directory.empty()) return false;
    Entries values;
    if (!read_ini(directory + "/" + id + ".ini", values) || values["Theme.Version"] != "1" ||
        values["Theme.Name"].empty() || values["Theme.Name"].size() > 96) return false;
    const auto &variant = values["Theme.Variant"];
    if (variant != "dark" && variant != "light") return false;
    auto theme = std::make_shared<FileTheme>();
    const char *colors[] = {"Background", "Surface", "SurfaceHover", "SurfaceActive",
                            "SurfaceBorder", "Accent", "AccentHover", "AccentActive",
                            "AccentText", "Text", "TextSecondary", "TextMuted", "Control",
                            "ControlBorder", "ControlHover", "Success", "Warning", "Danger"};
    static_assert(sizeof(colors) / sizeof(*colors) == FileTheme::ColorCount);
    for (size_t i = 0; i < theme->colors.size(); ++i) {
        const auto &value = values[std::string("Colors.") + colors[i]];
        if (value.size() != 7 || value.front() != '#' ||
            value.find_first_not_of("0123456789abcdefABCDEF", 1) != std::string::npos) return false;
        theme->colors[i] = Color::from_hex(value);
    }
    const char *radii[] = {"CardRadius", "ButtonRadius", "InputRadius"};
    for (size_t i = 0; i < theme->radius.size(); ++i) {
        int value;
        if (!integer(values[std::string("Metrics.") + radii[i]], 0, 32, value)) return false;
        theme->radius[i] = (value * scale + 50) / 100;
    }
    if (!integer(values["Metrics.Spacing"], 4, 24, definition.spacing) ||
        !integer(values["Metrics.ControlHeight"], 26, 56, definition.control_height)) return false;
    const char *font_sizes[] = {"TextSize", "TitleSize", "CaptionSize", "MonoSize"};
    for (size_t i = 0; i < theme->fonts.size(); ++i) {
        const auto &family = values[i == 3 ? "Typography.MonoFamily" : "Typography.Family"];
        int value;
        if (family.empty() || family.size() > 80 ||
            !integer(values[std::string("Typography.") + font_sizes[i]], 9, 32, value)) return false;
        theme->fonts[i] = Font(family, (value * scale + 50) / 100,
                               i == 1 ? FontWeight::Bold : FontWeight::Regular);
    }
    definition.name = values["Theme.Name"];
    definition.dark = variant == "dark";
    definition.theme = std::move(theme);
    return true;
}

bool make_directory(const std::string &path) {
    if (path.empty()) return false;
    struct stat status {};
    if (stat(path.c_str(), &status) == 0) return S_ISDIR(status.st_mode);
    auto slash = path.find_last_of('/');
    if (slash == std::string::npos ||
        (slash > 0 && !make_directory(path.substr(0, slash)))) return false;
    return mkdir(path.c_str(), 0700) == 0 ||
           (errno == EEXIST && stat(path.c_str(), &status) == 0 && S_ISDIR(status.st_mode));
}

} // namespace

bool operator==(const Appearance &a, const Appearance &b) {
    return a.theme == b.theme && a.scale == b.scale && a.wallpaper == b.wallpaper &&
           a.taskbar_align == b.taskbar_align && a.pinned_apps == b.pinned_apps &&
           a.has_pinned_apps == b.has_pinned_apps && a.accent == b.accent &&
           a.panel_height == b.panel_height && a.window_radius == b.window_radius &&
           a.border_width == b.border_width;
}

bool operator==(const TerminalProfile &a, const TerminalProfile &b) {
    return a.font_size == b.font_size && a.cursor_style == b.cursor_style &&
           a.cursor_blink == b.cursor_blink && a.palette == b.palette &&
           a.scrollback == b.scrollback && a.tab_mode == b.tab_mode &&
           a.status_bar == b.status_bar && a.padding == b.padding &&
           a.shell == b.shell;
}

ThemeManager &ThemeManager::instance() {
    static ThemeManager instance;
    return instance;
}

ThemeManager::ThemeManager() : theme_(std::make_shared<SzpontTheme>()) {
    select("dark", 100, true);
}

ThemeManager::~ThemeManager() {
    if (watch_fd_ >= 0) close(watch_fd_);
}

void ThemeManager::set_theme(std::shared_ptr<Theme> theme) {
    if (!theme) return;
    theme_ = std::move(theme);
    active_id_.clear();
    changed();
}

bool ThemeManager::select(const std::string &id, int scale, bool system_only) {
    if (!valid_id(id) || !valid_scale(scale)) return false;
    ThemeDefinition definition;
    const bool built_in = id == "dark" || id == "light";
    if (!load_theme(system_themes, id, scale, definition) &&
        (system_only || built_in || !load_theme(user_themes(), id, scale, definition))) return false;
    if (!system_only) {
        apply_accent_override(*definition.theme, definition.dark, appearance_.accent);
    }
    theme_ = std::move(definition.theme);
    active_id_ = id;
    scale_ = scale;
    spacing_ = definition.spacing;
    control_height_ = definition.control_height;
    dark_ = definition.dark;
    changed();
    return true;
}

std::vector<ThemeInfo> ThemeManager::themes(bool system_only) const {
    std::vector<ThemeInfo> result;
    for (const auto &directory : {std::string(system_themes), system_only ? std::string{} : user_themes()}) {
        if (directory.empty()) continue;
        DIR *dir = opendir(directory.c_str());
        if (!dir) continue;
        while (auto *entry = readdir(dir)) {
            std::string name(entry->d_name);
            if (name.size() <= 4 || name.substr(name.size() - 4) != ".ini") continue;
            auto id = name.substr(0, name.size() - 4);
            if (directory != system_themes && (id == "dark" || id == "light")) continue;
            if (!valid_id(id) || std::any_of(result.begin(), result.end(),
                                             [&](const ThemeInfo &item) { return item.id == id; })) continue;
            ThemeDefinition definition;
            if (load_theme(directory, id, 100, definition)) result.push_back({id, definition.name});
        }
        closedir(dir);
    }
    std::sort(result.begin(), result.end(),
              [](const ThemeInfo &a, const ThemeInfo &b) { return a.name < b.name; });
    return result;
}

namespace {
bool load_appearance(const std::string &path, Appearance &appearance) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return errno == ENOENT;
    Entries values;
    if (!read_ini(path, values)) return false;

    if (valid_id(values["theme"])) appearance.theme = values["theme"];
    int scale;
    if (integer(values["scale"], 100, 200, scale) && valid_scale(scale)) appearance.scale = scale;
    appearance.wallpaper = values["wallpaper"];
    if (values["taskbar_align"] == "center" || values["taskbar_align"] == "left")
        appearance.taskbar_align = values["taskbar_align"];
    if (values.count("pinned_apps")) {
        appearance.has_pinned_apps = true;
        appearance.pinned_apps = values["pinned_apps"];
    } else if (values.count("dock_pinned")) {
        appearance.has_pinned_apps = true;
        appearance.pinned_apps = values["dock_pinned"];
    }
    if (valid_accent(values["accent"])) appearance.accent = values["accent"];
    int ph = 0, wr = -1, bw = -1;
    if (integer(values["panel_height"], 28, 64, ph)) appearance.panel_height = ph;
    if (integer(values["window_radius"], 0, 24, wr)) appearance.window_radius = wr;
    if (integer(values["border_width"], 0, 4, bw)) appearance.border_width = bw;
    return true;
}

const char *terminal_error(const TerminalProfile &p) {
    if (p.font_size < 10 || p.font_size > 28) return "Font size must be 10–28 px.";
    if (p.scrollback < 500 || p.scrollback > 20000) return "History must be 500–20000 lines.";
    if ((p.cursor_style != "block" && p.cursor_style != "underline" && p.cursor_style != "beam") ||
        (p.palette != "theme" && p.palette != "emerald" && p.palette != "cyber" && p.palette != "contrast") ||
        (p.tab_mode != "always" && p.tab_mode != "multiple" && p.tab_mode != "never") ||
        (p.padding != "compact" && p.padding != "normal" && p.padding != "relaxed"))
        return "Invalid terminal appearance.";
    struct stat st {};
    if (p.shell.empty() || p.shell.size() >= 128 || p.shell.front() != '/' ||
        p.shell.find_first_of("\r\n\0", 0, 3) != std::string::npos || trim(p.shell) != p.shell ||
        stat(p.shell.c_str(), &st) != 0 || !S_ISREG(st.st_mode) || !(st.st_mode & 0111) ||
        access(p.shell.c_str(), X_OK) != 0)
        return "Choose an executable shell by absolute path.";
    return nullptr;
}

// Caller holds the profile lock. A missing file represents first-use defaults.
bool load_terminal(const std::string &path, TerminalProfile &profile) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0) return errno == ENOENT;
    Entries values;
    if (!read_ini(path, values) || values.empty()) return false;
    auto flag = [&](const char *key, bool &value) {
        if (!values.count(key)) return true;
        const auto &text = values[key];
        if (text == "true" || text == "1") value = true;
        else if (text == "false" || text == "0") value = false;
        else return false;
        return true;
    };
    if ((values.count("font_size") && !integer(values["font_size"], 10, 28, profile.font_size)) ||
        (values.count("scrollback") && !integer(values["scrollback"], 500, 20000, profile.scrollback)) ||
        !flag("cursor_blink", profile.cursor_blink) || !flag("status_bar", profile.status_bar)) return false;
    if (values.count("cursor_style")) profile.cursor_style = values["cursor_style"];
    if (values.count("palette")) profile.palette = values["palette"];
    if (values.count("tab_mode")) profile.tab_mode = values["tab_mode"];
    if (values.count("padding")) profile.padding = values["padding"];
    if (values.count("shell")) profile.shell = values["shell"];
    return !terminal_error(profile);
}
} // namespace

Appearance ThemeManager::read_appearance() const {
    auto dir = profile_directory();
    if (dir.empty()) return {};
    int lock = open((dir + "/.appearance.lock").c_str(), O_RDONLY | O_CLOEXEC);
    if (lock < 0 && errno != ENOENT) return appearance_;
    Appearance profile;
    bool ok = (lock < 0 || flock(lock, LOCK_SH) == 0) && load_appearance(dir + "/appearance.conf", profile);
    if (lock >= 0) close(lock);
    return ok ? profile : appearance_;
}

TerminalProfile ThemeManager::read_terminal_profile() const {
    auto dir = profile_directory();
    if (dir.empty()) return {};
    int lock = open((dir + "/.terminal.lock").c_str(), O_RDONLY | O_CLOEXEC);
    if (lock < 0 && errno != ENOENT) return terminal_profile_;
    TerminalProfile profile;
    bool ok = (lock < 0 || flock(lock, LOCK_SH) == 0) && load_terminal(dir + "/terminal.conf", profile);
    if (lock >= 0) close(lock);
    return ok ? profile : terminal_profile_;
}

void ThemeManager::enable_profile() {
    if (profile_enabled_) return;
    profile_enabled_ = true;
    if (profile_directory().empty()) return;
    watch_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    refresh_profile();
}

void ThemeManager::refresh_profile(bool check_file) {
    if (!profile_enabled_) return;
    auto dir = profile_directory();
    if (dir.empty()) return;
    bool update_app = check_file || watch_ < 0;
    bool update_term = check_file || watch_ < 0;
    if (watch_fd_ >= 0) {
        alignas(struct inotify_event) char buffer[2048];
        ssize_t size;
        while ((size = read(watch_fd_, buffer, sizeof(buffer))) > 0) {
            for (size_t offset = 0; offset + sizeof(struct inotify_event) <= static_cast<size_t>(size);) {
                auto *event = reinterpret_cast<const struct inotify_event *>(buffer + offset);
                if (event->mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) watch_ = -1;
                if (event->mask & IN_Q_OVERFLOW) {
                    update_app = true;
                    update_term = true;
                } else if (event->len) {
                    if (strcmp(event->name, "appearance.conf") == 0) update_app = true;
                    if (strcmp(event->name, "terminal.conf") == 0) update_term = true;
                }
                offset += sizeof(*event) + event->len;
            }
        }
        if (watch_ < 0) {
            watch_ = inotify_add_watch(watch_fd_, dir.c_str(),
                                      IN_MOVED_TO | IN_CLOSE_WRITE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF);
            update_app = true;
            update_term = true;
        }
    }
    if (update_app) {
        auto next = read_appearance();
        if (!(next == appearance_)) {
            const bool update_theme = !active_id_.empty() &&
                                      (next.theme != appearance_.theme || next.scale != appearance_.scale ||
                                       next.accent != appearance_.accent);
            appearance_ = std::move(next);
            if (update_theme) select(appearance_.theme, appearance_.scale);
            appearance_changed();
        }
    }
    if (update_term) {
        auto next_term = read_terminal_profile();
        if (!(next_term == terminal_profile_)) {
            terminal_profile_ = std::move(next_term);
            terminal_changed();
        }
    }
}

namespace {
// Compare and publish under one lock. Signal subscribers may take a shared
// lock themselves, so return the published snapshot before notifying them.
template<typename Profile, typename Load, typename Write>
ProfileSave publish_profile(const std::string &name, const Profile &expected, Profile &published,
                            Load load, Write write, std::string &error) {
    auto dir = profile_directory();
    if (!make_directory(dir)) {
        error = "The profile folder is unavailable or read-only.";
        return ProfileSave::Failed;
    }
    auto base = dir + "/." + name;
    int lock = open((base + ".lock").c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
    if (lock < 0 || flock(lock, LOCK_EX) != 0) {
        if (lock >= 0) close(lock);
        error = "The profile could not be locked for writing.";
        return ProfileSave::Failed;
    }
    const auto target = dir + "/" + name + ".conf";
    Profile current;
    if (!load(target, current)) {
        close(lock);
        error = "Cannot read a valid " + name + ".conf.";
        return ProfileSave::Failed;
    }
    if (!(current == expected)) {
        close(lock);
        error = name == "terminal" ? "Terminal changed elsewhere. Reload first."
                                   : "Appearance changed elsewhere. Revert first.";
        return ProfileSave::Conflict;
    }

    auto temp = base + "-XXXXXX";
    int fd = mkstemp(temp.data());
    bool ok = false;
    if (fd >= 0) {
        if (FILE *file = fdopen(fd, "w")) {
            ok = write(file) && fflush(file) == 0 && !ferror(file) && fsync(fd) == 0;
            ok = fclose(file) == 0 && ok;
        } else {
            close(fd);
        }
        if (ok) ok = rename(temp.c_str(), target.c_str()) == 0;
        if (!ok) unlink(temp.c_str());
    }
    if (!ok) {
        close(lock);
        error = "Could not save " + name + ".conf.";
        return ProfileSave::Failed;
    }
    if (!sync_parent_directory(target)) {
        // The rename is visible even if sync fails. Keep the validated draft
        // as a fallback if the filesystem also fails the readback.
        Profile actual;
        if (load(target, actual)) published = std::move(actual);
        close(lock);
        error = "Applied. Disk durability unconfirmed.";
        return ProfileSave::PublishedUnsynced;
    }
    close(lock);
    error.clear();
    return ProfileSave::Saved;
}
} // namespace

bool ThemeManager::save_appearance(const Appearance &appearance, std::string &error) {
    return save_appearance(appearance, appearance_, error) == ProfileSave::Saved;
}

ProfileSave ThemeManager::save_appearance(const Appearance &appearance, const Appearance &expected,
                                          std::string &error) {
    ThemeDefinition definition;
    const bool built_in = appearance.theme == "dark" || appearance.theme == "light";
    if (!valid_id(appearance.theme) || !valid_scale(appearance.scale) ||
        (!load_theme(system_themes, appearance.theme, appearance.scale, definition) &&
         (built_in || !load_theme(user_themes(), appearance.theme, appearance.scale, definition)))) {
        error = "This theme could not be loaded.";
        return ProfileSave::Failed;
    }
    for (const auto *value : {&appearance.wallpaper, &appearance.taskbar_align,
                              &appearance.pinned_apps, &appearance.accent}) {
        if (value->find_first_of("\r\n\0", 0, 3) != std::string::npos || value->size() > 1024) {
            error = "An appearance setting is invalid.";
            return ProfileSave::Failed;
        }
    }
    Appearance published = appearance;
    if (!published.has_pinned_apps) published.pinned_apps.clear();
    auto result = publish_profile("appearance", expected, published, load_appearance,
        [&](FILE *file) {
            const char *align = appearance.taskbar_align == "left" ? "left" : "center";
            bool ok = fprintf(file, "theme=%s\nscale=%d\nwallpaper=%s\ntaskbar_align=%s\n",
                         appearance.theme.c_str(), appearance.scale,
                         appearance.wallpaper.c_str(), align) >= 0;
            if (ok && appearance.has_pinned_apps)
                ok = fprintf(file, "pinned_apps=%s\n", appearance.pinned_apps.c_str()) >= 0;
            if (ok && !appearance.accent.empty() && appearance.accent != "auto")
                ok = fprintf(file, "accent=%s\n", appearance.accent.c_str()) >= 0;
            if (ok && appearance.panel_height >= 28 && appearance.panel_height <= 64)
                ok = fprintf(file, "panel_height=%d\n", appearance.panel_height) >= 0;
            if (ok && appearance.window_radius >= 0 && appearance.window_radius <= 24)
                ok = fprintf(file, "window_radius=%d\n", appearance.window_radius) >= 0;
            if (ok && appearance.border_width >= 0 && appearance.border_width <= 4)
                ok = fprintf(file, "border_width=%d\n", appearance.border_width) >= 0;
            return ok;
        }, error);
    if (result == ProfileSave::Failed || result == ProfileSave::Conflict) return result;

    const bool accent_changed = appearance_.accent != published.accent;
    appearance_ = std::move(published);
    if (active_id_ != appearance_.theme || scale_ != appearance_.scale || accent_changed)
        select(appearance_.theme, appearance_.scale);
    appearance_changed();
    return result;
}

ProfileSave ThemeManager::save_terminal_profile(const TerminalProfile &profile, const TerminalProfile &expected,
                                                std::string &error) {
    if (auto reason = terminal_error(profile)) {
        error = reason;
        return ProfileSave::Failed;
    }
    TerminalProfile published = profile;
    auto result = publish_profile("terminal", expected, published, load_terminal,
        [&](FILE *file) {
            return fprintf(file,
                         "font_size=%d\ncursor_style=%s\ncursor_blink=%s\npalette=%s\n"
                         "scrollback=%d\ntab_mode=%s\nstatus_bar=%s\npadding=%s\nshell=%s\n",
                         profile.font_size, profile.cursor_style.c_str(),
                         profile.cursor_blink ? "true" : "false", profile.palette.c_str(),
                         profile.scrollback, profile.tab_mode.c_str(),
                         profile.status_bar ? "true" : "false", profile.padding.c_str(),
                         profile.shell.c_str()) >= 0;
        }, error);
    if (result == ProfileSave::Failed || result == ProfileSave::Conflict) return result;
    terminal_profile_ = std::move(published);
    terminal_changed();
    return result;
}

} // namespace SzpontUI

extern "C" void szpont_terminal_appearance_init() {
    SzpontUI::ThemeManager::instance().enable_profile();
}

extern "C" int szpont_terminal_appearance_fd() {
    return SzpontUI::ThemeManager::instance().watch_fd();
}

extern "C" void szpont_terminal_appearance_read(szpont_terminal_appearance *colors) {
    auto &manager = SzpontUI::ThemeManager::instance();
    manager.refresh_profile(true);
    auto &theme = manager.current();
    colors->background = theme.background().to_argb();
    colors->foreground = theme.text_primary().to_argb();
    colors->cursor = theme.accent().to_argb();
    colors->cursor_text = theme.accent_text().to_argb();
}
