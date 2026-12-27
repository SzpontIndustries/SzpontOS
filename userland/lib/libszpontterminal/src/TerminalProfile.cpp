#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontTerminal/TerminalAppearance.h>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <fcntl.h>
#include <set>
#include <sys/stat.h>
#include <unistd.h>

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
std::string display(int value) { return std::to_string(value); }
std::string display(bool value) { return value ? "On" : "Off"; }
const std::string &display(const std::string &value) { return value; }

bool executable(const std::string &path, struct stat &st) {
    if (path.empty() || path.size() >= 128 || path.front() != '/' || path.back() == '/' ||
        trim(path) != path) return false;
    for (unsigned char c : path) if (c < 32 || c == 127) return false;
    return stat(path.c_str(), &st) == 0 && S_ISREG(st.st_mode) && (st.st_mode & 0111) &&
           faccessat(AT_FDCWD, path.c_str(), X_OK, AT_EACCESS) == 0;
}

const char *appearance_error(const TerminalProfile &p) {
    if (p.font_size < 10 || p.font_size > 28) return "Font size must be 10–28 px.";
    if (p.scrollback < 500 || p.scrollback > 20000) return "History must be 500–20000 lines.";
    if ((p.cursor_style != "block" && p.cursor_style != "underline" && p.cursor_style != "beam") ||
        (p.palette != "theme" && p.palette != "emerald" && p.palette != "cyber" && p.palette != "contrast") ||
        (p.tab_mode != "always" && p.tab_mode != "multiple" && p.tab_mode != "never") ||
        (p.padding != "compact" && p.padding != "normal" && p.padding != "relaxed"))
        return "Invalid terminal appearance.";
    return nullptr;
}

bool load_terminal(int fd, TerminalProfile &profile) {
    Entries values;
    if (!read_ini(fd, values)) return false;
    if (!values.count("font_size") && !values.count("scrollback") && !values.count("cursor_blink") &&
        !values.count("status_bar") && !values.count("cursor_style") && !values.count("palette") &&
        !values.count("tab_mode") && !values.count("padding") && !values.count("shell")) return false;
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
    return !appearance_error(profile);
}
} // namespace

bool shell_available(const std::string &path) {
    struct stat st {};
    return executable(path, st);
}

std::vector<std::string> installed_shells() {
    std::vector<std::string> paths;
    std::set<std::pair<dev_t, ino_t>> seen;
    auto add = [&](const std::string &path) {
        struct stat st {};
        if (executable(path, st) && seen.emplace(st.st_dev, st.st_ino).second)
            paths.push_back(path);
    };
    int fd = open("/etc/shells", O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat info {};
    if (fd >= 0 && !fstat(fd, &info) && S_ISREG(info.st_mode) && info.st_size > 0 && info.st_size <= 65536) {
        std::string data(info.st_size, '\0');
        size_t used = 0;
        while (used < data.size()) {
            auto n = read(fd, data.data() + used, data.size() - used);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            used += n;
        }
        // Never interpret a truncated line as a different executable.
        for (size_t pos = 0; used == data.size() && pos < used;) {
            auto end = data.find('\n', pos);
            if (end == std::string::npos) end = used;
            auto line = data.substr(pos, end - pos);
            pos = end + 1;
            auto comment = line.find('#');
            if (comment != std::string::npos) line.resize(comment);
            auto path = trim(line);
            if (path.find_first_of(" \t") == std::string::npos) add(path);
        }
    }
    if (fd >= 0) close(fd);
    if (paths.empty()) add("/bin/sh");
    return paths;
}

TerminalProfiles &TerminalProfiles::instance() {
    static TerminalProfiles profiles;
    return profiles;
}

TerminalProfiles::TerminalProfiles() {
    auto &themes = ThemeManager::instance();
    themes.enable_profile();
    install(read(), false);
    themes.configuration_changed.connect([this](const std::string &name) {
        if (name.empty() || name == "terminal.conf") refresh();
    });
}

TerminalProfile TerminalProfiles::read() const {
    return read(nullptr);
}

TerminalProfile TerminalProfiles::read(ProfileRead *status) const {
    return read_profile("terminal", profile_, load_terminal, status);
}

void TerminalProfiles::refresh() {
    install(read(), true);
}

void TerminalProfiles::install(TerminalProfile profile, bool notify) {
    bool edited = !(profile == profile_);
    profile_ = profile;
    if (!shell_available(profile.shell)) profile.shell = "/bin/sh";
    if (!edited && profile == runtime_) return;
    runtime_ = std::move(profile);
    if (notify) changed();
}

void TerminalMerge::resolve(DialogPanel &dialog, std::function<void()> resume, const TerminalTranslate &translate) {
    auto tr = [&](const char *s) { return translate ? translate(s) : std::string(s); };
    dialog.present(tr("Terminal") + ": " + tr(field_.c_str()),
                   tr("Local: ") + local_value_ + tr("\nExternal: ") + disk_value_, tr("Keep mine"), [this, resume] {
        mine_ |= pending_;
        resume();
    }, tr("Use disk"), [this, resume] {
        theirs_ |= pending_;
        resume();
    });
}

bool TerminalProfiles::prepare(const TerminalProfile &profile, const TerminalProfile &base,
                               TerminalMerge &m, std::string &error) const {
    return prepare_disk(profile, base, m, error);
}

bool TerminalProfiles::prepare_disk(const TerminalProfile &profile, const TerminalProfile &base,
                                    TerminalMerge &m, std::string &error) {
    ProfileRead state;
    auto disk = read_profile("terminal", TerminalProfile{}, load_terminal, &state);
    if (state == ProfileRead::Unreadable || state == ProfileRead::Conflict) {
        m.pending_ = 0;
        error = state == ProfileRead::Conflict ? "Terminal changed during loading." : "Cannot read terminal.conf.";
        return false;
    }
    return merge_disk(profile, base, disk, m, error);
}

bool TerminalProfiles::merge_disk(const TerminalProfile &profile, const TerminalProfile &base,
                                  const TerminalProfile &disk, TerminalMerge &m, std::string &error) {
    m.pending_ = 0;
    if (auto reason = appearance_error(profile)) {
        error = reason;
        return false;
    }
    if (!(m.base_ == base && m.local_ == profile && m.disk_ == disk)) {
        m.mine_ = m.theirs_ = 0;
        m.base_ = base;
        m.local_ = profile;
        m.disk_ = disk;
    }
    m.merged_ = disk;
    unsigned bit = 1;
    auto merge = [&](const char *name, auto member) {
        unsigned field = bit;
        bit <<= 1;
        const auto &local = profile.*member, &external = disk.*member;
        if (local == base.*member || local == external || (m.theirs_ & field)) return;
        if (external == base.*member || (m.mine_ & field)) {
            m.merged_.*member = local;
        } else if (!m.pending_) {
            m.pending_ = field;
            m.field_ = name;
            m.local_value_ = display(local);
            m.disk_value_ = display(external);
        }
    };
    merge("Font size", &TerminalProfile::font_size);
    merge("Cursor style", &TerminalProfile::cursor_style);
    merge("Blinking cursor", &TerminalProfile::cursor_blink);
    merge("Color palette", &TerminalProfile::palette);
    merge("Scrollback lines", &TerminalProfile::scrollback);
    merge("Tab bar", &TerminalProfile::tab_mode);
    merge("Status bar", &TerminalProfile::status_bar);
    merge("Inner padding", &TerminalProfile::padding);
    merge("Shell (new tabs)", &TerminalProfile::shell);
    if (m.conflicted()) {
        error = "Terminal conflict: " + m.field_;
        return false;
    }
    // Preserve an unavailable disk path on unrelated edits, but recheck any
    // replacement both at preflight and under the publication lock.
    if (m.merged_.shell != disk.shell && !shell_available(m.merged_.shell)) {
        error = "Choose an executable shell by absolute path.";
        return false;
    }
    error.clear();
    return true;
}

ProfileSave TerminalProfiles::save(const TerminalProfile &profile, const TerminalProfile &base,
                                   std::string &error) {
    TerminalMerge merge;
    return save(profile, base, error, merge);
}

ProfileSave TerminalProfiles::save(const TerminalProfile &draft, const TerminalProfile &base,
                                   std::string &error, TerminalMerge &merge, Stage stage) {
    TerminalProfile published;
    auto result = publish(draft, base, error, merge, stage, published);
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) {
        install(std::move(published), true);
    }
    return result;
}

ProfileSave TerminalProfiles::publish(const TerminalProfile &draft, const TerminalProfile &base,
                                      std::string &error, TerminalMerge &merge, Stage stage, TerminalProfile &published) {
    auto write = [&](FILE *file) {
        const auto &profile = merge.merged_;
        return fprintf(file,
                    "font_size=%d\ncursor_style=%s\ncursor_blink=%s\npalette=%s\n"
                    "scrollback=%d\ntab_mode=%s\nstatus_bar=%s\npadding=%s\nshell=%s\n",
                    profile.font_size, profile.cursor_style.c_str(),
                    profile.cursor_blink ? "true" : "false", profile.palette.c_str(),
                    profile.scrollback, profile.tab_mode.c_str(),
                    profile.status_bar ? "true" : "false", profile.padding.c_str(),
                    profile.shell.c_str()) >= 0;
    };
    merge.pending_ = 0;
    auto result = update_profile("terminal", merge.merged_, load_terminal,
        [&](const TerminalProfile &current) {
            if (merge_disk(draft, base, current, merge, error)) return ProfileSave::Saved;
            return merge.conflicted() ? ProfileSave::Conflict : ProfileSave::Failed;
        }, write, error, stage);
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) published = merge.merged_;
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
