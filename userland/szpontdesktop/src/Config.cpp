#include "Config.hpp"
#include <SzpontSession/session_settings.h>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <string_view>
#include <sys/file.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace SzpontDesktop {
namespace {
using SzpontUI::ProfileIO::integer;
using SzpontUI::ProfileIO::trim;
constexpr size_t max_record = 510;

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

bool read_list(const std::string &value, std::vector<std::string> &target,
               bool (*valid)(const std::string &)) {
    std::vector<std::string> items;
    if (!value.empty()) {
        size_t start = 0;
        for (;;) {
            auto end = value.find(',', start);
            auto item = trim(value.substr(start, end - start));
            if (!valid(item)) return false;
            if (std::find(items.begin(), items.end(), item) == items.end())
                items.push_back(std::move(item));
            if (end == std::string::npos) break;
            start = end + 1;
        }
    }
    target.swap(items);
    return true;
}

bool read_record(DesktopConfig &cfg, const std::string &line) {
    if (line.empty() || line.front() == '#' || line.front() == ';') return true;
    if (line.front() == '[') return line.back() == ']';
    for (unsigned char c : line)
        if ((c < ' ' && c != '\t') || c == 127) return false;
    auto eq = line.find('=');
    if (!eq || eq == std::string::npos) return false;
    auto key = trim(line.substr(0, eq));
    auto value = trim(line.substr(eq + 1));
    if (key == "wallpaper") {
        if (value == "auto" || (!value.empty() && value.front() == '/' && value.back() != '/'))
            cfg.wallpaper = value;
        else return false;
    } else if (key == "terminal") {
        // A removed or unsupported emulator must not invalidate the desktop.
        if (TerminalChoice::available(value)) cfg.terminal = value;
    } else if (key == "taskbar_align") {
        if (value == "center" || value == "left") cfg.taskbar_align = value;
        else return false;
    } else if (key == "panel_height") {
        return integer(value, 28, 64, cfg.panel_height);
    } else if (key == "window_radius") {
        return integer(value, 0, 24, cfg.window_radius);
    } else if (key == "border_width") {
        return integer(value, 0, 4, cfg.border_width);
    } else if (key == "pinned_apps" || key == "dock_pinned") {
        return read_list(value, cfg.pinned_apps, valid_name);
    } else if (key == "autostart") {
        return read_list(value, cfg.autostart, valid_command);
    }
    return true;
}

// Settings holds an exclusive flock across publication and rollback. After a
// crash the lock is free, but only retiring .settings.journal ends rollback.
// Never create the lock or profile directories from a reader.
class SettingsRead {
    int fd_{-1};
    file_version_t version_{};
    std::string lock_, active_;
public:
    ~SettingsRead() { if (fd_ >= 0) close(fd_); }

    bool begin(const std::string &dir) {
        if (dir.empty()) return true;
        lock_ = dir + "/.settings.lock";
        active_ = dir + "/.settings.journal";
        fd_ = open(lock_.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd_ < 0) {
            if (errno != ENOENT) return false;
        } else {
            struct stat st{};
            if (fstat(fd_, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
                (st.st_mode & 0022) || flock(fd_, LOCK_SH | LOCK_NB) || fversion(fd_, &version_))
                return false;
        }
        return stable();
    }

    bool stable() const {
        if (lock_.empty()) return true;
        struct stat st{};
        if (!lstat(active_.c_str(), &st) || errno != ENOENT) return false;
        // Also detect a first writer creating the permanent lock mid-scan.
        file_version_t now{};
        if (szpont_lversion(lock_.c_str(), &now)) return fd_ < 0 && errno == ENOENT;
        return fd_ >= 0 && session_same_object(&version_, &now) && version_.changes == now.changes;
    }
};

struct Source {
    std::string path;
    file_version_t version{};

    template<class Parse>
    bool load(Parse parse) {
        if (path.empty()) return true;
        if (path.find('\0') != std::string::npos || path.size() >= PATH_MAX) return false;
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) {
            struct stat st{};
            return errno == ENOENT && lstat(path.c_str(), &st) < 0 && errno == ENOENT;
        }
        try {
            struct stat st{};
            bool ok = !fstat(fd, &st) && S_ISREG(st.st_mode) && !fversion(fd, &version) && parse(fd, st.st_size);
            return !close(fd) && ok;
        } catch (...) {
            close(fd);
            throw;
        }
    }

    // Reopen by name so replacement, deletion and creation all invalidate the
    // pair, including on filesystems with coarse timestamp resolution.
    bool unchanged() const {
        Source now{path};
        return now.load([](int, off_t) { return true; }) &&
               version.filesystem == now.version.filesystem && version.inode == now.version.inode &&
               version.generation == now.version.generation && version.changes == now.version.changes;
    }
};

bool parse_text(DesktopConfig &cfg, const std::string &text, TerminalChoice *choice = nullptr,
                std::string *remaining = nullptr) {
    if (text.size() > TerminalChoice::limit || text.find('\0') != std::string::npos) return false;
    // Never interpret the tail of an oversized record as a separate setting.
    for (size_t pos = 0; pos < text.size();) {
        auto end = text.find('\n', pos);
        if (end == std::string::npos) end = text.size();
        auto next = end + (end < text.size());
        if (end > pos && text[end - 1] == '\r') --end;
        if (end - pos > max_record) return false;
        auto line = trim(text.substr(pos, end - pos));
        if (!read_record(cfg, line)) return false;
        if (choice) {
            auto eq = line.find('=');
            if (eq != std::string::npos && trim(line.substr(0, eq)) == "terminal")
                choice->records.push_back(trim(line.substr(eq + 1)));
            else if (remaining) remaining->append(text, pos, next - pos);
        }
        pos = next;
    }
    return true;
}

bool overlay(DesktopConfig &cfg, int fd, off_t size) {
    if (size <= 0 || size > static_cast<off_t>(TerminalChoice::limit)) return false;
    std::string text(size, '\0');
    for (size_t pos = 0; pos < text.size();) {
        auto count = read(fd, text.data() + pos, text.size() - pos);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return false;
        pos += count;
    }
    char extra;
    return read(fd, &extra, 1) == 0 && parse_text(cfg, text);
}
} // namespace

bool TerminalChoice::available(const std::string &path) {
    // Only system emulators with an argv-based -e interface. Never search PATH.
    if (path != "/usr/bin/szponterm" && path != "/bin/szponterm" &&
        path != "/usr/bin/xterm" && path != "/bin/xterm") return false;
    struct stat st{};
    return !stat(path.c_str(), &st) && S_ISREG(st.st_mode) && !access(path.c_str(), X_OK);
}

std::vector<std::string> TerminalChoice::installed() {
    std::vector<std::string> paths;
    for (std::string name : {"szponterm", "xterm"}) {
        for (auto dir : {"/usr/bin/", "/bin/"}) {
            if (!available(dir + name)) continue;
            paths.push_back(dir + name);
            break;
        }
    }
    return paths;
}

bool TerminalChoice::parse(const std::string &text, std::string *remaining) {
    records.clear();
    if (remaining) remaining->clear();
    DesktopConfig check;
    return parse_text(check, text, this, remaining);
}

bool TerminalChoice::update(const std::string &text, const std::string &selection, std::string &result) const {
    TerminalChoice disk;
    if (!disk.parse(text, &result) || disk.records != records) return false;
    if (!selection.empty()) {
        if (!available(selection)) return false;
        if (!result.empty() && result.back() != '\n') result += '\n';
        result += "terminal = " + selection + "\n";
    }
    if (result.empty()) result = "# Desktop settings\n";
    return result.size() <= limit;
}

static void resolve_terminal(DesktopConfig &cfg) {
    if (TerminalChoice::available(cfg.terminal)) return;
    auto paths = TerminalChoice::installed();
    if (!paths.empty()) cfg.terminal = paths.front();
}

bool DesktopConfig::operator==(const DesktopConfig &other) const {
    return wallpaper == other.wallpaper && terminal == other.terminal && taskbar_align == other.taskbar_align &&
           panel_height == other.panel_height && pinned_apps == other.pinned_apps && autostart == other.autostart &&
           window_radius == other.window_radius && border_width == other.border_width &&
           aligned_ == other.aligned_ && (appearance_ == other.appearance_ ||
               (appearance_ && other.appearance_ && *appearance_ == *other.appearance_));
}

void DesktopConfig::apply(const SzpontUI::Appearance &live, bool explicit_alignment) {
    const auto &appearance = appearance_ ? *appearance_ : live;
    if (appearance_) explicit_alignment = aligned_;
    if (!appearance.wallpaper.empty()) wallpaper = appearance.wallpaper;
    if ((explicit_alignment && appearance.taskbar_align == "center") || appearance.taskbar_align == "left")
        taskbar_align = appearance.taskbar_align;
    if (appearance.has_pinned_apps) read_list(trim(appearance.pinned_apps), pinned_apps, valid_name);
    if (appearance.panel_height >= 28 && appearance.panel_height <= 64)
        panel_height = appearance.panel_height;
    if (appearance.window_radius >= 0 && appearance.window_radius <= 24)
        window_radius = appearance.window_radius;
    if (appearance.border_width >= 0 && appearance.border_width <= 4)
        border_width = appearance.border_width;
}

ConfigSources::ConfigSources() {
    if (session_system_only()) return;
    if (const char *home = getenv("HOME"); home && *home == '/') {
        home_ = home;
        directory_ = home_ + "/.config";
        journal_dir_ = directory_ + "/szpontos";
    }
    if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg == '/')
        directory_ = xdg;
}

int ConfigSources::watch() const {
    auto appearance = directory_ + "/szpontos";
    int fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (fd < 0) return -1;
    constexpr auto mask = IN_ONLYDIR | IN_CREATE | IN_DELETE | IN_MOVE | IN_MODIFY |
                          IN_CLOSE_WRITE | IN_ATTRIB | IN_DELETE_SELF | IN_MOVE_SELF;
    // A missing directory is retried on the next periodic snapshot.
    inotify_add_watch(fd, "/etc", mask);
    if (!home_.empty()) {
        inotify_add_watch(fd, home_.c_str(), mask);
        if (journal_dir_ != appearance) {
            inotify_add_watch(fd, (home_ + "/.config").c_str(), mask);
            inotify_add_watch(fd, journal_dir_.c_str(), mask);
        }
    }
    if (!directory_.empty()) {
        inotify_add_watch(fd, directory_.c_str(), mask);
        inotify_add_watch(fd, appearance.c_str(), mask);
    }
    return fd;
}

bool ConfigSources::invalidated(int fd) {
    if (fd < 0) return false;
    char buffer[4096];
    for (int batch = 0; batch < 4; ++batch) {
        auto n = ::read(fd, buffer, sizeof(buffer));
        if (n <= 0) return !n || errno != EAGAIN;
        for (ssize_t pos = 0; pos < n;) {
            inotify_event event;
            if (size_t(n - pos) < sizeof(event)) return true;
            std::memcpy(&event, buffer + pos, sizeof(event));
            pos += sizeof(event);
            if (!event.len || event.len > size_t(n - pos) ||
                (event.mask & (IN_Q_OVERFLOW | IN_IGNORED | IN_UNMOUNT | IN_DELETE_SELF | IN_MOVE_SELF)))
                return true;
            std::string_view name(buffer + pos, strnlen(buffer + pos, event.len));
            if (name.empty() || name == "szpontdesktop.conf" || name == "appearance.conf" ||
                name == "szpontos" || name == ".config" || name == ".settings.lock" ||
                name == ".settings.journal" || name == ".settings.committed" || name == ".settings.proof")
                return true;
            pos += event.len;
        }
    }
    return true; // Don't publish with unread events or monopolize the X11 loop.
}

bool ConfigSources::read(DesktopConfig &out, bool *explicit_alignment) const {
    // A failed scan leaves both outputs intact. ConfigScan retries on the
    // journal notification or its periodic pass, even without inotify.
    SettingsRead transaction;
    if (!transaction.begin(journal_dir_)) return false;
    Source system{"/etc/szpontdesktop.conf"};
    Source user{directory_.empty() ? "" : directory_ + "/szpontdesktop.conf"};
    Source appearance{directory_.empty() ? "" : directory_ + "/szpontos/appearance.conf"};
    DesktopConfig next;
    auto parse = [&](int fd, off_t size) { return overlay(next, fd, size); };
    if (!system.load(parse) || !user.load(parse)) return false;
    // Appearance defaults to center even when no alignment was specified.
    auto profile = std::make_shared<SzpontUI::Appearance>();
    if (!appearance.load([&](int fd, off_t) {
            SzpontUI::ProfileIO::Entries entries;
            if (!SzpontUI::ProfileIO::read_ini(fd, entries)) return false;
            next.aligned_ = entries.count("taskbar_align");
            // Use the UI's full decoder, bracketed by the same file version
            // as the explicit key check. Never use its cached live fallback.
            if (SzpontUI::ProfileIO::profile_directory() != directory_ + "/szpontos") return false;
            SzpontUI::ProfileRead status;
            *profile = SzpontUI::ThemeManager::snapshot_appearance(status);
            return status == SzpontUI::ProfileRead::Loaded;
        })) return false;
    next.appearance_ = profile;
    if (!explicit_alignment) next.apply(*profile, next.aligned_);
    resolve_terminal(next);
    if (!system.unchanged() || !user.unchanged() || !appearance.unchanged() || !transaction.stable())
        return false;
    if (explicit_alignment) *explicit_alignment = next.aligned_;
    out = std::move(next);
    return true;
}

DesktopConfig DesktopConfig::load() {
    DesktopConfig cfg;
    if (!ConfigSources().read(cfg)) {
        cfg = load("/etc/szpontdesktop.conf");
        // Startup has no prior snapshot. Ignore live preview notifications
        // until ConfigScan can install the first coherent account profile.
        cfg.appearance_ = std::make_shared<SzpontUI::Appearance>();
    }
    return cfg;
}

DesktopConfig DesktopConfig::load(const std::string &path) {
    DesktopConfig cfg;
    Source source{path};
    if (!source.load([&](int fd, off_t size) { return overlay(cfg, fd, size); }) || !source.unchanged())
        cfg = {};
    resolve_terminal(cfg);
    return cfg;
}

} // namespace SzpontDesktop
