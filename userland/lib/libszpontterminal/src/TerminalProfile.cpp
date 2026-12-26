#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontTerminal/TerminalAppearance.h>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <sys/stat.h>

namespace SzpontTerminal {
using namespace SzpontUI;
using namespace SzpontUI::ProfileIO;

bool operator==(const TerminalProfile &a, const TerminalProfile &b) {
    return a.font_size == b.font_size && a.cursor_style == b.cursor_style &&
           a.cursor_blink == b.cursor_blink && a.palette == b.palette &&
           a.scrollback == b.scrollback && a.tab_mode == b.tab_mode &&
           a.status_bar == b.status_bar && a.padding == b.padding &&
           a.shell == b.shell;
}

namespace {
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

TerminalProfiles &TerminalProfiles::instance() {
    static TerminalProfiles profiles;
    return profiles;
}

TerminalProfiles::TerminalProfiles() {
    auto &themes = ThemeManager::instance();
    themes.enable_profile();
    profile_ = read();
    themes.configuration_changed.connect([this](const std::string &name) {
        if (name.empty() || name == "terminal.conf") refresh();
    });
}

TerminalProfile TerminalProfiles::read() const {
    return read_profile("terminal", profile_, load_terminal);
}

void TerminalProfiles::refresh() {
    auto next = read();
    if (!(next == profile_)) {
        profile_ = std::move(next);
        changed();
    }
}

ProfileSave TerminalProfiles::save(const TerminalProfile &profile, const TerminalProfile &expected,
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
        }, error, "Terminal changed elsewhere. Reload first.");
    if (result == ProfileSave::Failed || result == ProfileSave::Conflict) return result;
    profile_ = std::move(published);
    changed();
    return result;
}

} // namespace SzpontTerminal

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
