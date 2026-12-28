#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/App/Application.hpp>
#include <SzpontUI/Core/FileSync.hpp>
#include <SzpontUI/Theme/SzpontTheme.hpp>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <climits>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <optional>
#include <pthread.h>
#include <string_view>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>
#include <SzpontSession/active_profile.h>
#undef Success // Xlib macro conflicts with the theme color role.

namespace SzpontUI {
namespace ProfileIO {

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

static bool system_profile() {
    const char *mode = getenv("SZPONT_SYSTEM_ONLY");
    return mode && !strcmp(mode, "1");
}

static std::string coordinator_directory() {
    const char *home = getenv("HOME");
    return home && *home == '/' ? std::string(home) + "/.config/szpontos" : std::string{};
}

std::string profile_directory() {
    if (system_profile()) return {};
    auto base = xdg_path("XDG_CONFIG_HOME", "/.config");
    return base.empty() ? base : base + "/szpontos";
}

bool read_ini(const std::string &path, Entries &entries) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return false;
    bool ok = read_ini(fd, entries);
    return close(fd) == 0 && ok;
}

bool read_ini(int fd, Entries &entries) {
    struct stat status {};
    if (fstat(fd, &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_size <= 0 || status.st_size > 32768) return false;

    std::string data(status.st_size, '\0');
    for (size_t pos = 0; pos < data.size();) {
        auto n = read(fd, data.data() + pos, data.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    if (data.find('\0') != std::string::npos) return false;
    std::string section;
    for (size_t pos = 0; pos < data.size();) {
        auto end = data.find('\n', pos);
        if (end == std::string::npos) end = data.size();
        if (end - pos >= 2047) return false;
        auto text = trim(data.substr(pos, end - pos));
        pos = end + 1;
        if (text.empty() || text.front() == '#' || text.front() == ';') continue;
        if (text.front() == '[' && text.back() == ']') {
            section = trim(text.substr(1, text.size() - 2)) + ".";
            continue;
        }
        auto equal = text.find('=');
        if (equal == std::string::npos || equal == 0) return false;
        if (!entries.emplace(section + trim(text.substr(0, equal)), trim(text.substr(equal + 1))).second)
            return false;
    }
    return !entries.empty();
}

bool integer(const std::string &value, int minimum, int maximum, int &out) {
    if (value.empty() || value.find_first_not_of("0123456789") != std::string::npos ||
        value.size() > 6) return false;
    int number = atoi(value.c_str());
    if (number < minimum || number > maximum) return false;
    out = number;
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

ProfileFile::ProfileFile(const std::string &name)
    : dir_(profile_directory()), name_(name), path_(dir_ + "/" + name + ".conf") {}

ProfileFile::~ProfileFile() {
    if (lock_ >= 0) close(lock_);
    if (directory_ >= 0) close(directory_);
}

static bool same_object(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation;
}

bool ProfileFile::attached() const {
    file_version_t now{};
    return !szpont_lversion(dir_.c_str(), &now) && same_object(parent_, now);
}

ProfileRead ProfileFile::open_locked(bool writing) {
    if (dir_.empty() || name_.empty() || name_.find_first_of("/\0", 0, 2) != std::string::npos ||
        path_.size() >= 256 || (writing && !make_directory(dir_))) return ProfileRead::Unreadable;
    directory_ = open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (directory_ < 0)
        return !writing && errno == ENOENT ? ProfileRead::Missing : ProfileRead::Unreadable;
    if (fversion(directory_, &parent_)) return ProfileRead::Unreadable;
    if (!attached()) return ProfileRead::Conflict;
    lock_ = openat(directory_, ("." + name_ + ".lock").c_str(),
                   (writing ? O_CREAT | O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK, 0600);
    if (lock_ < 0) return !writing && errno == ENOENT ? ProfileRead::Loaded : ProfileRead::Unreadable;
    struct stat st{};
    if (fstat(lock_, &st) || !S_ISREG(st.st_mode)) return ProfileRead::Unreadable;
    // A watcher can run on the event loop while the publisher is still syncing.
    // For atomic rename profiles, snapshot() verifies the open file and path
    // versions even when a shared lock cannot be acquired.
    if (name_ == "appearance" || name_ == "terminal") {
        if (flock(lock_, (writing ? LOCK_EX : LOCK_SH) | LOCK_NB) &&
            (writing || (errno != EAGAIN && errno != EWOULDBLOCK))) return ProfileRead::Unreadable;
    } else if (flock(lock_, writing ? LOCK_EX : LOCK_SH)) return ProfileRead::Unreadable;
    return ProfileRead::Loaded;
}

ProfileRead ProfileFile::snapshot(const std::function<bool(int, const std::string &)> &load) {
    if (!attached()) return ProfileRead::Conflict;
    base_ = {};
    file_version_t now{};
    int fd = openat(directory_, (name_ + ".conf").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) {
        if (errno != ENOENT) return ProfileRead::Unreadable;
        return szpont_lversion(path_.c_str(), &now) && errno == ENOENT && attached()
            ? ProfileRead::Missing : ProfileRead::Conflict;
    }
    struct stat st{};
    bool known = !fversion(fd, &base_) && !fstat(fd, &st) && S_ISREG(st.st_mode);
    bool valid = known && load(fd, path_);
    if (close(fd) || !known) return ProfileRead::Unreadable;
    if (!attached() || szpont_lversion(path_.c_str(), &now) || !same_object(base_, now) ||
        base_.changes != now.changes) return ProfileRead::Conflict;
    return valid ? ProfileRead::Loaded : ProfileRead::Unreadable;
}

static bool named_version(const std::string &path, file_version_t &version) {
    if (!szpont_lversion(path.c_str(), &version)) return version.filesystem != 0;
    if (errno != ENOENT) return false;
    version = {};
    return true;
}

static bool same_version(const file_version_t &a, const file_version_t &b) {
    if (!a.filesystem || !b.filesystem) return !a.filesystem && !b.filesystem;
    return same_object(a, b) && a.changes == b.changes;
}

bool CommittedRead::begin() {
    dir_ = profile_directory();
    coordinator_ = coordinator_directory();
    if (dir_.empty() || coordinator_.empty() || getuid() != geteuid() || getgid() != getegid()) return false;
    lock_ = open((coordinator_ + "/.settings.lock").c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
    if (lock_ < 0) {
        if (errno != ENOENT) return false;
    } else {
        struct stat st{};
        if (fstat(lock_, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
            (st.st_mode & 0022) || flock(lock_, LOCK_SH | LOCK_NB)) return false;
    }
    return sample(versions_);
}

bool CommittedRead::sample(Versions &out) const {
    // A crash can release the lock before rollback. Only the rename to
    // .committed makes the new set visible; cleanup may still be outstanding.
    file_version_t journal{}, held{};
    const char *home = getenv("HOME");
    if (!home || !named_version(home, out[7])) return false;
    // Creating an unrelated file in HOME does not change the account.
    out[7].changes = 0;
    return dir_ == profile_directory() && coordinator_ == coordinator_directory() &&
           named_version(dir_, out[0]) && named_version(coordinator_, out[1]) &&
           named_version(dir_ + "/appearance.conf", out[2]) &&
           named_version(dir_ + "/terminal.conf", out[3]) &&
           named_version(coordinator_ + "/.settings.committed", out[4]) &&
           named_version(coordinator_ + "/.settings.journal", journal) && !journal.filesystem &&
           named_version(coordinator_ + "/.settings.lock", out[5]) &&
           named_version(coordinator_ + "/session.conf", out[6]) &&
           (lock_ < 0 || !fversion(lock_, &held)) && same_version(held, out[5]);
}

bool CommittedRead::matches(const Versions &other) const {
    return std::equal(versions_.begin(), versions_.end(), other.begin(), same_version);
}

bool CommittedRead::stable() const {
    Versions now{};
    return sample(now) && matches(now);
}

// Both names must belong to one stable view of the locked directory. Only
// refresh its change counter, never the expected source or destination.
ProfileFile::Placement ProfileFile::observe(const std::string &temp, const file_version_t &source,
                                            file_version_t &parent, unsigned long &epoch) const {
    for (int attempt = 0; attempt < 4; ++attempt) {
        epoch = szpont_tree_epoch();
        file_version_t named{}, target{}, stage{};
        if (fversion(directory_, &parent) || !named_version(dir_, named)) continue;
        if (!same_object(parent_, parent) || !same_object(parent, named)) return Placement::Conflict;
        if (!same_version(parent, named) || !named_version(path_, target) ||
            !named_version(temp, stage) || epoch != szpont_tree_epoch()) continue;
        if (same_version(target, source))
            return stage.filesystem ? Placement::Unknown : Placement::Installed;
        if (!same_version(target, base_) || (stage.filesystem && !same_version(stage, source)))
            return Placement::Conflict;
        return stage.filesystem ? Placement::Original : Placement::Unknown;
    }
    return Placement::Unknown;
}

ProfileSave ProfileFile::commit(const std::string &temp, const file_version_t &source, std::string &error) {
    file_version_t parent{};
    unsigned long epoch{};
    auto placement = observe(temp, source, parent, epoch);
    for (int attempt = 0; placement == Placement::Original; ++attempt) {
        int rc = szpont_publish_sibling(temp.c_str(), path_.c_str(), &source,
                                        base_.filesystem ? &base_ : nullptr, &parent, epoch);
        int reason = rc ? errno : 0;
        auto previous_epoch = epoch;
        placement = observe(temp, source, parent, epoch);
        if (placement != Placement::Original) break;
        if (!rc) { placement = Placement::Unknown; break; }
        if (reason == EAGAIN && previous_epoch != epoch && attempt < 3) continue;

        // Guard cleanup with the very same observation as the failed rename.
        if (szpont_publish_sibling(temp.c_str(), nullptr, &source, nullptr, &parent, epoch))
            error += " Check staging file: " + temp;
        errno = reason;
        return ProfileSave::Failed;
    }

    // Once installed, only retry the durability barrier. A late rename error
    // must never replay the serializer, journal callback or publication.
    for (int attempt = 0; placement == Placement::Installed; ++attempt) {
        bool synced = !fsync(directory_);
        placement = observe(temp, source, parent, epoch);
        if (placement != Placement::Installed) break;
        if (synced) {
            error.clear();
            return ProfileSave::Saved;
        }
        if (attempt == 2) {
            error = "Applied. Disk durability unconfirmed.";
            return ProfileSave::PublishedUnsynced;
        }
    }
    if (placement == Placement::Conflict) {
        error = "The profile or directory changed during publication. Check staging file: " + temp;
        return ProfileSave::Conflict;
    }
    error = "Could not determine whether " + path_ + " was published. Check staging file: " + temp;
    return ProfileSave::Indeterminate;
}

ProfileSave ProfileFile::publish(const std::function<bool(FILE *)> &write, const BeforePublish &before,
                                 std::string &error) {
    return publish(write, before, error, {});
}

ProfileSave ProfileFile::publish(const std::function<bool(FILE *)> &write, const BeforePublish &before,
                                 std::string &error, const std::function<bool(int, const std::string &)> &validate) {
    error = "Could not save " + name_ + ".conf.";
    std::string leaf;
    int fd = -1;
    for (int attempt = 0; attempt < 8; ++attempt) {
        unsigned char random[16];
        if (getentropy(random, sizeof(random))) return ProfileSave::Failed;
        leaf = ".";
        for (auto byte : random) leaf += "0123456789abcdef"[byte & 15];
        if (dir_.size() + 1 + leaf.size() >= 256) return ProfileSave::Failed;
        fd = openat(directory_, leaf.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd >= 0 || errno != EEXIST) break;
    }
    if (fd < 0) return ProfileSave::Failed;
    const auto temp = dir_ + "/" + leaf;
    FILE *file = fdopen(fd, "w");
    bool ok = file && write(file) && !fflush(file) && !ferror(file) && !fsync(fd);
    file_version_t staged{};
    bool known = !fversion(fd, &staged) && staged.filesystem;
    if (ok && known && validate) {
        int input = openat(directory_, leaf.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        file_version_t opened{};
        ok = input >= 0 && !fversion(input, &opened) && same_version(staged, opened) && validate(input, temp);
        if (input >= 0 && close(input)) ok = false;
    }
    if (ok && known && before) ok = before(path_, fd);
    if (file ? fclose(file) : close(fd)) ok = false;
    if (known && ok) return commit(temp, staged, error);
    file_version_t parent{};
    unsigned long epoch{};
    if (!known || observe(temp, staged, parent, epoch) != Placement::Original ||
        szpont_publish_sibling(temp.c_str(), nullptr, &staged, nullptr, &parent, epoch))
        error += " Check staging file: " + temp;
    return ProfileSave::Failed;
}

} // namespace ProfileIO

using namespace ProfileIO;
namespace {
constexpr const char *system_themes = "/usr/share/szpontui/themes";

std::string user_themes() {
    if (system_profile()) return {};
    auto base = xdg_path("XDG_DATA_HOME", "/.local/share");
    return base.empty() ? base : base + "/szpontui/themes";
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

bool resolve_theme(const std::string &id, int scale, bool system_only, const std::string &accent,
                   ThemeDefinition &definition) {
    if (!valid_id(id) || !valid_scale(scale)) return false;
    const bool built_in = id == "dark" || id == "light";
    if (!load_theme(system_themes, id, scale, definition) &&
        (system_only || built_in || !load_theme(user_themes(), id, scale, definition))) return false;
    if (!system_only) apply_accent_override(*definition.theme, definition.dark, accent);
    return true;
}

} // namespace

bool operator==(const Appearance &a, const Appearance &b) {
    return a.theme == b.theme && a.scale == b.scale && a.wallpaper == b.wallpaper &&
           a.taskbar_align == b.taskbar_align && a.pinned_apps == b.pinned_apps &&
           a.has_pinned_apps == b.has_pinned_apps && a.accent == b.accent &&
           a.panel_height == b.panel_height && a.window_radius == b.window_radius &&
           a.border_width == b.border_width;
}

struct ThemeManager::ProfileMonitor {
    static void apply(ThemeManager &manager, const std::string &id, int scale, ThemeDefinition definition) {
        manager.theme_ = std::move(definition.theme);
        manager.active_id_ = id;
        manager.scale_ = scale;
        manager.spacing_ = definition.spacing;
        manager.control_height_ = definition.control_height;
        manager.dark_ = definition.dark;
        manager.changed();
    }

    struct Scan {
        std::string home;
        bool read_session{};
        file_version_t account{}, coordinator{};
        std::optional<session_settings_t> session;
        ProfileStage stage;
        ProfileInstall install;
        Appearance base, next;
        ThemeDefinition definition;
        CommittedRead::Versions versions{};
        bool valid{};
        std::atomic<bool> done{};

        void load(bool background) {
            CommittedRead read;
            const char *current = getenv("HOME");
            if (!current || home != current || !read.begin()) return;
            versions = read.versions();
            if (!same_object(account, versions[7]) ||
                (coordinator.filesystem && !same_object(coordinator, versions[1]))) return;
            if (read_session && versions[6].filesystem) {
                int dir = session_lock_profile(home.c_str(), LOCK_SH);
                if (dir < 0) return;
                session_update_t update{};
                session_settings_t settings{};
                bool loaded = !session_begin_profile(home.c_str(), dir, &update, &settings) &&
                    session_same_version(&update.base, &versions[6]);
                if (close(dir)) return;
                // A malformed session must not reset the last good region or
                // prevent independent appearance updates.
                if (loaded) {
                    session_apply_overrides(&settings);
                    session = settings;
                }
            }
            ProfileRead status;
            next = snapshot_appearance(status);
            if (status != ProfileRead::Loaded && status != ProfileRead::Missing) return;
            if ((next.theme != base.theme || next.scale != base.scale || next.accent != base.accent) &&
                !resolve_theme(next.theme, next.scale, false, next.accent, definition)) return;
            if (stage && !(install = stage(background))) return;
            valid = read.stable();
        }
    };
    std::unique_ptr<Scan> scan;
    std::string home;
    std::string desktop_session;
    std::map<uint32_t, uint32_t> sequences;

    static Region install_region(ThemeManager &manager, const session_settings_t &s) {
        auto previous = manager.region();
        RegionalSettings next{previous->revision + 1, s.lang + 5, s.lang + 5, s.zone + 3, session_layout(&s)};
        if (!manager.message_override_.empty()) next.messages = manager.message_override_;
        if (!manager.all_override_.empty()) next.language = next.messages = manager.all_override_;
        if (previous->language == next.language && previous->messages == next.messages &&
            previous->timezone == next.timezone && previous->keyboard_layout == next.keyboard_layout) return {};
        auto published = std::make_shared<const RegionalSettings>(std::move(next));
        std::atomic_store(&manager.region_, published);
        return published;
    }

    file_version_t account{}, coordinator{};
    std::optional<CommittedRead::Versions> installed;
    ProfileStage stage;
    std::function<void()> notify;
    pthread_t worker{};
    bool running{}, dirty{}, armed{}, delivering{};
    ~ProfileMonitor() { if (running) pthread_join(worker, nullptr); }
};

ThemeManager &ThemeManager::instance() {
    static ThemeManager instance;
    return instance;
}

ThemeManager::ThemeManager() : theme_(std::make_shared<SzpontTheme>()) {
    auto initial = session_settings(1);
    if (auto value = getenv("LC_ALL")) all_override_ = value;
    if (auto value = getenv("LC_MESSAGES")) message_override_ = value;
    auto language = all_override_.empty() ? std::string(initial.lang + 5) : all_override_;
    region_ = std::make_shared<const RegionalSettings>(RegionalSettings{1, language,
        all_override_.empty() && !message_override_.empty() ? message_override_ : language,
        initial.zone + 3, session_layout(&initial)});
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
    ThemeDefinition definition;
    if (!resolve_theme(id, scale, system_only, appearance_.accent, definition)) return false;
    ProfileMonitor::apply(*this, id, scale, std::move(definition));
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
bool load_appearance(int fd, Appearance &appearance) {
    Entries values;
    if (!read_ini(fd, values)) return false;
    if (!values.count("theme") && !values.count("scale") && !values.count("wallpaper") &&
        !values.count("taskbar_align") && !values.count("pinned_apps") && !values.count("dock_pinned") &&
        !values.count("accent") && !values.count("panel_height") && !values.count("window_radius") &&
        !values.count("border_width")) return false;
    if (values.count("theme")) appearance.theme = values["theme"];
    if (values.count("accent")) appearance.accent = values["accent"];
    if (values.count("wallpaper")) appearance.wallpaper = values["wallpaper"];
    if (values.count("taskbar_align")) appearance.taskbar_align = values["taskbar_align"];
    if (values.count("pinned_apps")) {
        appearance.has_pinned_apps = true;
        appearance.pinned_apps = values["pinned_apps"];
    } else if (values.count("dock_pinned")) {
        appearance.has_pinned_apps = true;
        appearance.pinned_apps = values["dock_pinned"];
    }
    auto number = [&](const char *key, int low, int high, int &value) {
        return !values.count(key) || integer(values[key], low, high, value);
    };
    return valid_id(appearance.theme) && valid_accent(appearance.accent) &&
           (appearance.taskbar_align == "left" || appearance.taskbar_align == "center") &&
           appearance.wallpaper.size() <= 1024 && appearance.pinned_apps.size() <= 1024 &&
           number("scale", 100, 200, appearance.scale) && valid_scale(appearance.scale) &&
           number("panel_height", 28, 64, appearance.panel_height) &&
           number("window_radius", 0, 24, appearance.window_radius) &&
           number("border_width", 0, 4, appearance.border_width);
}

} // namespace

Appearance ThemeManager::read_appearance() const {
    return read_appearance(nullptr);
}

Appearance ThemeManager::read_appearance(ProfileRead *status) const {
    CommittedRead read;
    if (read.begin()) {
        auto next = read_profile("appearance", appearance_, load_appearance, status);
        if (read.stable()) return next;
    }
    if (status) *status = ProfileRead::Conflict;
    return appearance_;
}

Appearance ThemeManager::snapshot_appearance(ProfileRead &status) {
    return read_profile("appearance", Appearance{}, load_appearance, &status);
}

void ThemeManager::reconcile_region() {
    if (!monitor_ || monitor_->desktop_session.empty()) return;
    auto &m = *monitor_;
    const char *session = getenv(SzpontSession::activation_env);
    const char *home = getenv("HOME");
    if (!session || m.desktop_session != session || !home || m.home != home ||
        getuid() != geteuid() || getgid() != getegid()) return;

    SzpontSession::ActiveProfile active{};
    if (!X11Backend::instance().read_active_profile(active)) return;
    file_version_t account{}, directory{};
    if (!named_version(m.home, account) || !same_object(m.account, account) ||
        !named_version(coordinator_directory(), directory) ||
        (m.coordinator.filesystem && !same_object(m.coordinator, directory)) ||
        !session_same_object(&active.parent, &directory)) return;

    // Each selection owner starts its own sequence. Remember even unknown
    // outcomes so a delayed success cannot undo a later RestoreFailed.
    auto &last = m.sequences[active.owner];
    if (last && (active.sequence == last || active.sequence - last >= 0x80000000u)) return;
    last = active.sequence;
    // Applied/NoDPMS describe the new settings; Restored and known Rejected
    // carry the previous live ones, even when session.conf is already newer.
    if (!active.known) return;
    if (auto published = ProfileMonitor::install_region(*this, active.values)) region_changed(published);
}

void ThemeManager::enable_profile() {
    if (profile_enabled_ || profile_directory().empty() || coordinator_directory().empty()) return;
    monitor_ = std::make_unique<ProfileMonitor>();
    monitor_->home = getenv("HOME");
    if (!named_version(monitor_->home, monitor_->account) || !monitor_->account.filesystem ||
        !named_version(coordinator_directory(), monitor_->coordinator)) {
        monitor_.reset();
        return;
    }
    profile_enabled_ = true;
    if (auto session = getenv(SzpontSession::activation_env)) monitor_->desktop_session = session;
    reconcile_region();
    refresh_profile(true);
    // Audit periodically: a rename of an ancestor need not generate any
    // event on the watched inode. Also covers a silently lost descriptor.
    if (auto *app = Application::instance()) app->set_interval(5000, [this] {
        reconcile_region(); // Also covers lost events and servers without XFixes.
        if (!watching() || monitor_->scan) return;
        CommittedRead read;
        if (monitor_->installed && read.begin() && read.matches(*monitor_->installed) &&
            fcntl(watch_fd_, F_GETFD) >= 0) return;
        monitor_->armed = false;
        refresh_profile();
    });
}

bool ThemeManager::watching() const {
    return monitor_ && monitor_->armed && !monitor_->dirty;
}

void ThemeManager::attach_profile(ProfileStage stage, std::function<void()> notify) {
    enable_profile();
    if (!monitor_) return;
    monitor_->stage = std::move(stage);
    monitor_->notify = std::move(notify);
    monitor_->installed.reset();
    refresh_profile(true);
}

void ThemeManager::refresh_profile(bool check_file) {
    if (!monitor_) return;
    auto &m = *monitor_;
    const bool retry = m.dirty;
    const bool polling = !m.armed && !retry && m.installed.has_value();
    m.dirty |= check_file;
    // Events are invalidations, never values. Bound the drain even under a
    // continuous stream; a full queue and a detached watch both need a rescan.
    alignas(inotify_event) char buffer[4096];
    for (int batch = 0; m.armed && batch < 4; ++batch) {
        auto n = read(watch_fd_, buffer, sizeof(buffer));
        if (n <= 0) {
            if (!n || errno != EAGAIN) m.armed = false;
            break;
        }
        for (size_t pos = 0; pos < size_t(n);) {
            inotify_event event{};
            if (size_t(n) - pos < sizeof(event)) { m.armed = false; break; }
            memcpy(&event, buffer + pos, sizeof(event));
            pos += sizeof(event);
            if (event.len > size_t(n) - pos || (event.mask & (IN_IGNORED | IN_DELETE_SELF |
                    IN_MOVE_SELF | IN_UNMOUNT | IN_Q_OVERFLOW))) { m.armed = false; break; }
            // Opening the standalone writer lock for recovery also generates
            // CLOSE_WRITE, even when a merge conflict prevents publication.
            if (std::string_view(buffer + pos, strnlen(buffer + pos, event.len)) != ".terminal.lock")
                m.dirty = true;
            pos += event.len;
        }
    }
    if (!m.armed) {
        if (watch_fd_ >= 0) close(watch_fd_);
        watch_fd_ = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
        const auto dir = profile_directory(), coordinator = coordinator_directory();
        constexpr auto mask = IN_ONLYDIR | IN_MOVE | IN_CREATE | IN_DELETE | IN_CLOSE_WRITE |
                              IN_ATTRIB | IN_MODIFY | IN_DELETE_SELF | IN_MOVE_SELF;
        m.armed = watch_fd_ >= 0 && inotify_add_watch(watch_fd_, dir.c_str(), mask) >= 0;
        if (watch_fd_ >= 0 && dir != coordinator)
            m.armed &= inotify_add_watch(watch_fd_, coordinator.c_str(), mask) >= 0;
        if (polling && check_file && !m.armed) {
            CommittedRead read;
            if (read.begin() && read.matches(*m.installed)) {
                m.dirty = false;
                return;
            }
        }
        m.dirty = true;
    }
    if (m.dirty && !m.scan && !m.delivering) scan_profile(!check_file || retry || polling);
}

void ThemeManager::scan_profile(bool background) {
    auto &m = *monitor_;
    m.dirty = false;
    m.scan = std::make_unique<ProfileMonitor::Scan>();
    m.scan->home = m.home;
    m.scan->read_session = m.desktop_session.empty();
    m.scan->account = m.account;
    m.scan->coordinator = m.coordinator;
    m.scan->stage = m.stage;
    m.scan->base = appearance_;
    auto *app = Application::instance();
    if (background && app) {
        m.running = pthread_create(&m.worker, nullptr, [](void *arg) -> void * {
            auto &scan = *static_cast<ProfileMonitor::Scan *>(arg);
            try { scan.load(true); } catch (...) { scan.valid = false; }
            scan.done.store(true);
            return nullptr;
        }, m.scan.get()) == 0;
        if (m.running) {
            app->set_timeout(20, [this] { finish_profile(); });
            return;
        }
    }
    m.scan->load(!app);
    finish_profile();
}

void ThemeManager::finish_profile() {
    auto &m = *monitor_;
    if (m.running) {
        if (!m.scan->done.load()) {
            Application::instance()->set_timeout(20, [this] { finish_profile(); });
            return;
        }
        pthread_join(m.worker, nullptr);
        m.running = false;
    }
    auto scan = std::move(m.scan);
    // The worker released its lock before handing off to X11. Reject a
    // stale result even if the subsequent notification hasn't arrived yet.
    {
        CommittedRead read;
        const char *home = getenv("HOME");
        if (m.dirty || !scan->valid || !(scan->base == appearance_) || !home || m.home != home ||
            !read.begin() || !read.matches(scan->versions)) {
            m.dirty = true; // Application's fallback timer retries without waiting for an unlock event.
            return;
        }
    }
    m.installed = scan->versions;
    m.coordinator = scan->versions[1];
    m.delivering = true;
    Region published = scan->session ? ProfileMonitor::install_region(*this, *scan->session) : Region{};
    const bool terminal_changed = scan->install && scan->install();
    auto &next = scan->next;
    if (!(next == appearance_)) {
        appearance_ = std::move(next);
        if (!active_id_.empty() && scan->definition.theme)
            ProfileMonitor::apply(*this, appearance_.theme, appearance_.scale, std::move(scan->definition));
        appearance_changed();
    }
    if (terminal_changed) m.notify();
    if (published) region_changed(published);
    configuration_changed({});
    m.delivering = false;
}

void AppearanceMerge::resolve(bool keep_local) {
    conflict.keep_local = keep_local;
    choices_.push_back(conflict);
    conflict = {};
}

namespace {
using Pins = std::optional<std::string>;
Pins pins(const Appearance &a) {
    return a.has_pinned_apps ? Pins(a.pinned_apps) : std::nullopt;
}

std::string describe(int value) { return std::to_string(value); }
std::string describe(const std::string &value) { return value.empty() ? "(inherited)" : value; }
std::string describe(const Pins &value) {
    if (!value) return "(inherited)";
    return value->empty() ? "(none)" : "Pinned: " + *value;
}
}

bool AppearanceMerge::merge(const Appearance &base, const Appearance &draft,
                            const Appearance &disk, Appearance &out) {
    conflict = {};
    auto choose = [&](const char *field, const auto &old, const auto &mine, const auto &theirs) {
        if (mine == old || mine == theirs) return theirs;
        if (theirs == old) return mine;
        // A previous answer only covers the exact pair shown in the dialog.
        Conflict next{field, describe(mine), describe(theirs)};
        for (const auto &choice : choices_) {
            if (choice.field == field && choice.local == next.local && choice.external == next.external)
                return choice.keep_local ? mine : theirs;
        }
        if (conflict.field.empty()) conflict = std::move(next);
        return theirs;
    };
    out.theme = choose("Theme", base.theme, draft.theme, disk.theme);
    out.scale = choose("Scale", base.scale, draft.scale, disk.scale);
    out.accent = choose("Accent", base.accent, draft.accent, disk.accent);
    out.wallpaper = choose("Wallpaper", base.wallpaper, draft.wallpaper, disk.wallpaper);
    out.taskbar_align = choose("Taskbar alignment", base.taskbar_align, draft.taskbar_align, disk.taskbar_align);
    out.panel_height = choose("Panel height", base.panel_height, draft.panel_height, disk.panel_height);
    out.window_radius = choose("Window radius", base.window_radius, draft.window_radius, disk.window_radius);
    out.border_width = choose("Border width", base.border_width, draft.border_width, disk.border_width);
    auto list = choose("Pinned applications", pins(base), pins(draft), pins(disk));
    out.has_pinned_apps = list.has_value();
    out.pinned_apps = list.value_or("");
    return conflict.field.empty();
}

bool ThemeManager::save_appearance(const Appearance &appearance, std::string &error) {
    return save_appearance(appearance, appearance_, error) == ProfileSave::Saved;
}

ProfileSave ThemeManager::save_appearance(const Appearance &appearance, const Appearance &expected,
                                          std::string &error) {
    AppearanceMerge merge;
    return save_appearance(appearance, expected, merge, error, {});
}

ProfileSave ThemeManager::update_appearance(const std::function<bool(Appearance &)> &edit,
                                             std::string &error, const BeforePublish &before) {
    const auto base = appearance_;
    auto draft = base;
    if (!edit(draft)) {
        error = "Conflicting appearance changes.";
        return ProfileSave::Conflict;
    }
    AppearanceMerge merge;
    return save_appearance(draft, base, merge, error, before);
}

static ProfileSave validate_appearance(const Appearance &appearance, std::string &error) {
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
    if (!valid_accent(appearance.accent) ||
        (appearance.taskbar_align != "left" && appearance.taskbar_align != "center") ||
        (appearance.panel_height != 0 && (appearance.panel_height < 28 || appearance.panel_height > 64)) ||
        appearance.window_radius < -1 || appearance.window_radius > 24 ||
        appearance.border_width < -1 || appearance.border_width > 4) {
        error = "An appearance setting is invalid.";
        return ProfileSave::Failed;
    }
    return ProfileSave::Saved;
}

ProfileSave ThemeManager::save_appearance(const Appearance &draft, const Appearance &base,
                                          AppearanceMerge &merge, std::string &error, const BeforePublish &before) {
    Appearance published;
    auto result = publish_appearance(draft, base, merge, error, before, published);
    if (result != ProfileSave::Saved && result != ProfileSave::PublishedUnsynced) return result;
    const bool accent_changed = appearance_.accent != published.accent;
    appearance_ = std::move(published);
    if (active_id_ != appearance_.theme || scale_ != appearance_.scale || accent_changed)
        select(appearance_.theme, appearance_.scale);
    appearance_changed();
    return result;
}

static bool write_appearance(FILE *file, const Appearance &appearance) {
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
}

ProfileSave ThemeManager::publish_appearance(const Appearance &draft, const Appearance &base,
                                             AppearanceMerge &merge, std::string &error,
                                             const BeforePublish &before, Appearance &published) {
    merge.conflict = {};
    return update_profile("appearance", published, load_appearance,
        [&](const Appearance &current) {
            if (!merge.merge(base, draft, current, published)) {
                error = "Conflicting appearance changes: " + merge.conflict.field;
                return ProfileSave::Conflict;
            }
            if (!published.has_pinned_apps) published.pinned_apps.clear();
            return validate_appearance(published, error);
        }, [&](FILE *file) { return write_appearance(file, published); }, error, before);
}

bool PinIntent::valid_id(const std::string &id) {
    return !id.empty() && id.size() <= NAME_MAX && id != "." && id != ".." &&
           id.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._+-") == std::string::npos;
}

namespace {
// One account-wide queue. Only the prefix covered by the prepared version
// may already have been installed; later requests must survive its recovery.
struct PinJournal {
    struct Header {
        unsigned long magic{0x535a50494e530001UL}, prepared{};
        file_version_t base{}, staged{};
    } header;
    std::vector<PinIntent> queue;
    ProfileFile file{"taskbar-pins"};
    static constexpr size_t limit = 65536;

    static bool read_bytes(int fd, std::string &data) {
        struct stat st{};
        if (fstat(fd, &st) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
            st.st_size < off_t(sizeof(Header)) || st.st_size > off_t(limit)) return false;
        data.resize(st.st_size);
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return true;
    }

    bool load() {
        if (file.open_locked(true) != ProfileRead::Loaded) return false;
        std::string data;
        auto state = snapshot(file, data, read_bytes);
        if (state == ProfileRead::Missing) return true;
        if (state != ProfileRead::Loaded) return false;
        memcpy(&header, data.data(), sizeof(header));
        if (header.magic != Header{}.magic || bool(header.prepared) != bool(header.staged.filesystem)) return false;
        for (size_t pos = sizeof(header); pos < data.size();) {
            auto end = data.find('\n', pos);
            if (end == std::string::npos || end == pos) return false;
            PinIntent edit{data.substr(pos + 1, end - pos - 1), data[pos] == '+'};
            if (data[pos] == '=') {
                auto comma = edit.id.find(',');
                if (comma == std::string::npos || comma + 1 == edit.id.size()) return false;
                edit.replacement = edit.id.substr(comma + 1);
                edit.id.resize(comma);
            } else if (!edit.pin && data[pos] != '-') return false;
            if (!edit.valid()) return false;
            queue.push_back(std::move(edit));
            pos = end + 1;
        }
        return header.prepared <= queue.size();
    }

    ProfileSave store(std::string &error, std::vector<PinIntent> *incoming = nullptr) {
        std::string bytes(reinterpret_cast<const char *>(&header), sizeof(header));
        for (const auto &edit : queue) {
            bytes += !edit.replacement.empty() ? '=' : edit.pin ? '+' : '-';
            bytes += edit.id;
            if (!edit.replacement.empty()) bytes += ',' + edit.replacement;
            bytes += '\n';
        }
        if (bytes.size() > limit) return ProfileSave::Failed;
        auto result = file.publish([&](FILE *out) {
            return fwrite(bytes.data(), 1, bytes.size(), out) == bytes.size();
        }, {}, error);
        // Refresh ProfileFile's expected version for the next conditional rename,
        // including when a late error obscured the result of this one.
        if (incoming && (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced))
            incoming->clear();
        std::string actual;
        if (snapshot(file, actual, read_bytes) != ProfileRead::Loaded || actual != bytes)
            return ProfileSave::Indeterminate;
        if (incoming) incoming->clear();
        if (result != ProfileSave::Saved && !sync_parent_directory(profile_directory() + "/taskbar-pins.conf"))
            return ProfileSave::PublishedUnsynced;
        return ProfileSave::Saved;
    }
};
} // namespace

ProfileSave ThemeManager::publish_pins(std::vector<PinIntent> &edits,
                                        const std::vector<std::string> &defaults, std::string &error) {
    error = "Cannot save the taskbar queue.";
    PinJournal journal;
    if (!journal.load()) return ProfileSave::Failed;
    auto &queue = journal.queue;
    auto &proof = journal.header;
    const auto path = profile_directory() + "/appearance.conf";
    if (!edits.empty()) {
        for (const auto &edit : edits) if (!edit.valid()) {
            error = "Invalid application identifier.";
            return ProfileSave::Conflict;
        }
        queue.insert(queue.end(), edits.begin(), edits.end());
        auto result = journal.store(error, &edits);
        if (result != ProfileSave::Saved) return result;
    } else if (!sync_parent_directory(path)) return ProfileSave::PublishedUnsynced;
    if (queue.empty()) return ProfileSave::Saved;

    // Always take the queue lock first. A busy appearance writer cannot stop
    // logout from recording an intent for the next session.
    ProfileFile file("appearance");
    error = "Cannot lock or read appearance.conf.";
    if (file.open_locked(true) != ProfileRead::Loaded) return ProfileSave::Failed;
    Appearance current;
    file_version_t version{};
    auto state = file.snapshot([&](int fd, const std::string &) {
        return !fversion(fd, &version) && load_appearance(fd, current);
    });
    if (state != ProfileRead::Loaded && state != ProfileRead::Missing) return ProfileSave::Indeterminate;

    auto ids = defaults;
    if (current.has_pinned_apps) {
        ids.clear();
        const auto &list = current.pinned_apps;
        for (size_t pos = 0; !list.empty();) {
            auto end = list.find(',', pos);
            auto id = trim(list.substr(pos, end - pos));
            if (!PinIntent::valid_id(id)) return ProfileSave::Failed;
            if (std::find(ids.begin(), ids.end(), id) == ids.end()) ids.push_back(std::move(id));
            if (end == std::string::npos) break;
            pos = end + 1;
        }
    }
    auto confirm = [&] {
        file_version_t after{};
        if (!sync_parent_directory(path)) return ProfileSave::PublishedUnsynced;
        if (!named_version(path, after) || !same_version(version, after)) return ProfileSave::Indeterminate;
        return ProfileSave::Saved;
    };
    bool rejected = false;
    if (proof.prepared && !same_version(version, proof.base)) {
        // Installed, or superseded by a newer profile. A later wallpaper
        // change is harmless; a later opposite pin must win over replay.
        auto result = confirm();
        if (result != ProfileSave::Saved) return result;
        if (!same_version(version, proof.staged)) {
            std::map<std::string, bool> wanted;
            for (size_t i = 0; i < proof.prepared; ++i) {
                wanted[queue[i].id] = queue[i].pin;
                if (!queue[i].replacement.empty()) wanted[queue[i].replacement] = true;
            }
            for (const auto &[id, pin] : wanted)
                if ((std::find(ids.begin(), ids.end(), id) != ids.end()) != pin) rejected = true;
        }
        queue.erase(queue.begin(), queue.begin() + proof.prepared);
        proof = {};
    }
    size_t length = ids.empty() ? 0 : ids.size() - 1;
    for (const auto &id : ids) length += id.size();
    for (const auto &edit : queue) {
        auto it = std::find(ids.begin(), ids.end(), edit.id);
        if (!edit.replacement.empty()) {
            // Rebase by ID under the appearance lock. Never resurrect a slot
            // removed by another writer or drop the source on overflow.
            if (it == ids.end()) { rejected = true; continue; }
            auto duplicate = std::find(ids.begin(), ids.end(), edit.replacement);
            auto next_length = length - it->size() + edit.replacement.size();
            if (duplicate != ids.end()) next_length -= duplicate->size() + 1;
            if (next_length > 1024) { rejected = true; continue; }
            *it = edit.replacement;
            if (duplicate != ids.end()) ids.erase(duplicate);
            length = next_length;
        } else if (edit.pin && it == ids.end()) {
            auto extra = edit.id.size() + !ids.empty();
            if (length + extra > 1024) { rejected = true; continue; }
            length += extra;
            ids.push_back(edit.id);
        } else if (!edit.pin && it != ids.end()) {
            length -= it->size() + (ids.size() > 1);
            ids.erase(it);
        }
    }
    Appearance next = current;
    next.has_pinned_apps = true;
    next.pinned_apps.clear();
    for (const auto &id : ids) {
        if (!next.pinned_apps.empty()) next.pinned_apps += ',';
        next.pinned_apps += id;
    }
    if (!queue.empty() && !(next == current)) {
        if (validate_appearance(next, error) != ProfileSave::Saved) return ProfileSave::Failed;
        BeforePublish prepare = [&](const std::string &target, int fd) {
            if (target != path || fversion(fd, &proof.staged) || !proof.staged.filesystem) return false;
            proof.base = version;
            proof.prepared = queue.size();
            std::string journal_error;
            return journal.store(journal_error) == ProfileSave::Saved;
        };
        auto result = file.publish([&](FILE *out) { return write_appearance(out, next); }, prepare, error,
            [&](int fd, const std::string &) {
                Appearance decoded;
                return load_appearance(fd, decoded) && decoded == next;
            });
        if (result != ProfileSave::Saved) {
            if (result == ProfileSave::Failed) {
                // A definite pre-rename failure must not look like a later
                // override if another writer changes the wallpaper first.
                proof = {};
                std::string journal_error;
                journal.store(journal_error);
            }
            return result == ProfileSave::Conflict ? ProfileSave::Indeterminate : result;
        }
    } else if (!queue.empty()) {
        auto result = confirm();
        if (result != ProfileSave::Saved) return result;
    }
    queue.clear();
    proof = {};
    auto result = journal.store(error);
    if (result == ProfileSave::Saved && rejected) {
        error = "Some taskbar changes were superseded or exceeded the profile limit.";
        return ProfileSave::Conflict;
    }
    return result;
}

} // namespace SzpontUI
