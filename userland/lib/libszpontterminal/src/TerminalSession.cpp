#include <SzpontTerminal/TerminalSession.hpp>
#include <SzpontSession/active_profile.h>
#undef CursorShape // Xlib macro conflicts with the terminal cursor enum.
#include <SzpontUI/Theme/Theme.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Core/String.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/App/Application.hpp>
#include <wctype.h>
#include <wchar.h>
#include <locale.h>
#include <algorithm>
#include <cctype>
#include <charconv>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <strings.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/../regex.h> // Select libc's POSIX API ahead of libstdc++'s bits/regex.h.
#include <pty.h>
#include <pthread.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace SzpontTerminal {

namespace {

winsize geometry(int cols, int rows, int width, int height) {
    winsize ws{};
    ws.ws_col = std::clamp(cols, 16, 256);
    ws.ws_row = std::clamp(rows, 4, 128);
    ws.ws_xpixel = std::clamp<long>(long(ws.ws_col) * width, 0, 65535);
    ws.ws_ypixel = std::clamp<long>(long(ws.ws_row) * height, 0, 65535);
    return ws;
}

bool same_size(const winsize &a, const winsize &b) {
    return a.ws_col == b.ws_col && a.ws_row == b.ws_row &&
           a.ws_xpixel == b.ws_xpixel && a.ws_ypixel == b.ws_ypixel;
}

bool temporary_error(int code) {
    return code == EINTR || code == EAGAIN || code == EBUSY;
}

template<typename Operation>
auto retry_interrupted(Operation operation) {
    auto result = operation();
    while (result < 0 && errno == EINTR) result = operation();
    return result;
}

// SzpontOS stores both process cwd and fchdir's normalized path in 256 bytes.
constexpr size_t cwd_capacity = 256;

int open_directory(const char *path) {
    if (!path || path[0] != '/' || strlen(path) >= cwd_capacity || access(path, X_OK) != 0) return -1;
    return retry_interrupted([&] { return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC); });
}

bool current_directory(char (&path)[cwd_capacity]) {
    // getcwd can still return the stored name of a removed directory.
    struct stat info{};
    if (!getcwd(path, sizeof(path)) || stat(path, &info) < 0) return false;
    if (path[0] != '/' || !S_ISDIR(info.st_mode)) {
        errno = ENOTDIR;
        return false;
    }
    return access(path, X_OK) == 0;
}

// Apply can publish session.conf before deciding to roll back. A crashed
// writer also leaves a journal after its exclusive directory lock is gone.
int read_locked_region(const char *home, int dir, session_settings_t &region) {
    file_version_t before{}, after{};
    if (fversion(dir, &before)) return errno;
    struct stat journal{};
    if (!fstatat(dir, ".settings.journal", &journal, AT_SYMLINK_NOFOLLOW)) return EBUSY;
    if (errno != ENOENT) return errno;

    session_update_t profile;
    if (session_begin_profile(home, dir, &profile, &region) ||
        session_check_profile(&profile, &profile.base) || fversion(dir, &after))
        return errno == ENOENT ? EAGAIN : errno;
    // Include the journal probe in the same directory revision as the
    // owner-checked profile read, even during recovery by a different lock.
    if (!session_same_version(&before, &profile.parent) || !session_same_version(&before, &after))
        return EAGAIN;
    if (!profile.base.filesystem) region = session_system_settings();
    return 0;
}

int snapshot_standalone_region(session_settings_t &region) {
    const char *home = getenv("HOME");
    int dir = session_lock_profile(home, LOCK_SH);
    if (dir < 0) {
        if (errno != ENOENT) return errno;
        region = session_system_settings();
        return 0;
    }
    int code = read_locked_region(home, dir, region);
    if (close(dir)) return errno;
    return code;
}

// ThemeManager has already validated the live profile. Do not re-open zone
// files or session.conf here: they may belong to a later, uncommitted edit.
template<size_t N>
bool environment_entry(char (&entry)[N], const char *prefix, const std::string &value) {
    size_t length = strlen(prefix);
    if (length >= N || value.empty() || value.size() >= N - length) return false;
    memcpy(entry, prefix, length);
    memcpy(entry + length, value.c_str(), value.size() + 1);
    return true;
}

int prepare_region(const SzpontUI::ThemeManager::Region &region, session_settings_t &settings,
                   std::chrono::steady_clock::time_point retry_until) {
    if (!session_system_only() && (getuid() != geteuid() || getgid() != getegid())) return EACCES;
    if (region) {
        if (!environment_entry(settings.lang, "LANG=", region->language) ||
            !environment_entry(settings.zone, "TZ=", region->timezone) ||
            !environment_entry(settings.layout, "XKB_DEFAULT_LAYOUT=", region->keyboard_layout) ||
            region->messages.empty()) return EINVAL;
        return 0;
    }
    if (session_system_only()) {
        settings = session_system_settings();
        return 0;
    }
    // Only synchronous standalone clients reach this path. Release the
    // directory lock before fork and never consume a journaled candidate.
    for (;;) {
        int error = snapshot_standalone_region(settings);
        if (!temporary_error(error)) return error;
        if (std::chrono::steady_clock::now() >= retry_until) return EBUSY;
        if (usleep(25000) && errno != EINTR) return errno;
    }
}

const uint32_t g_ansi_16[16] = {
    0xFF0E171B, // 0: Black
    0xFFF87171, // 1: Red
    0xFF34D399, // 2: Green (Emerald)
    0xFFFBBF24, // 3: Yellow
    0xFF60A5FA, // 4: Blue
    0xFFF472B6, // 5: Magenta
    0xFF2DD4BF, // 6: Cyan (Turquoise)
    0xFFE2F1EE, // 7: White
    0xFF567378, // 8: Bright Black
    0xFFFB7185, // 9: Bright Red
    0xFF22E568, // 10: Bright Green
    0xFFFDE047, // 11: Bright Yellow
    0xFF38BDF8, // 12: Bright Blue
    0xFFC084FC, // 13: Bright Magenta
    0xFF5EEAD4, // 14: Bright Cyan
    0xFFFFFFFF, // 15: Bright White
};

uint32_t color_256(int idx) {
    if (idx < 0) return DEFAULT_FG_COLOR;
    if (idx < 16) return g_ansi_16[idx];
    if (idx < 232) {
        int code = idx - 16;
        int r = code / 36;
        int g = (code / 6) % 6;
        int b = code % 6;
        uint8_t cr = r ? static_cast<uint8_t>(r * 40 + 55) : 0;
        uint8_t cg = g ? static_cast<uint8_t>(g * 40 + 55) : 0;
        uint8_t cb = b ? static_cast<uint8_t>(b * 40 + 55) : 0;
        return 0xFF000000u | (static_cast<uint32_t>(cr) << 16) |
               (static_cast<uint32_t>(cg) << 8) | cb;
    }
    if (idx < 256) {
        uint8_t gray = static_cast<uint8_t>((idx - 232) * 10 + 8);
        return 0xFF000000u | (static_cast<uint32_t>(gray) << 16) |
               (static_cast<uint32_t>(gray) << 8) | gray;
    }
    return DEFAULT_FG_COLOR;
}

std::string_view take_field(std::string_view &text, char delimiter) {
    auto end = text.find(delimiter);
    auto field = text.substr(0, end);
    text.remove_prefix(end == text.npos ? text.size() : end + 1);
    return field;
}

int osc_number(std::string_view field) {
    if (field.empty() || field.size() > 3) return -1;
    int value = 0;
    for (char c : field) {
        if (c < '0' || c > '9') return -1;
        value = 10 * value + c - '0';
    }
    return value;
}

// The preview and clipboard must contain a single printable address. Reject
// directional overrides that could disguise the destination in the preview.
bool link_text(std::string_view text) {
    if (!SzpontUI::Utf8::valid(text)) return false;
    for (size_t i = 0; i < text.size();) {
        auto cp = SzpontUI::StringUtils::decode_utf8(text, i);
        if (cp < 32 || (cp >= 127 && cp <= 159) || (cp >= 0x2028 && cp <= 0x202e) ||
            (cp >= 0x2066 && cp <= 0x2069) || cp == 0x200e || cp == 0x200f || cp == 0x061c) return false;
    }
    return true;
}

std::string absolute_path(std::string_view name, const Directory &base, bool inferred = false) {
    if (name.empty() || name.substr(0, 2) == "//" || name.find('\\') != name.npos ||
        (inferred ? name.find("://") : name.find(':')) != name.npos ||
        name.front() == '~' || !link_text(name)) return {};
    std::string path;
    if (name.front() != '/') {
        if (!base) return {};
        path = *base;
        if (path.back() != '/') path += '/';
    }
    path += name;
    return path.size() < PATH_MAX ? path : std::string{};
}

// Decode URI references once. The opener receives a literal absolute path.
std::string local_document(std::string_view address, const Directory &base) {
    if (address.size() >= 5 && !strncasecmp(address.data(), "file:", 5)) {
        address.remove_prefix(5);
        if (address.find(' ') != address.npos) return {};
        if (address.substr(0, 2) == "//") {
            address.remove_prefix(2);
            auto slash = address.find('/');
            if (slash != 0 && (slash != 9 || strncasecmp(address.data(), "localhost", 9))) return {};
            address.remove_prefix(slash);
        }
        if (address.empty() || address.front() != '/') return {};
    }
    if (address.find_first_of("?#\\\"<>`{}|^[]") != address.npos) return {};
    std::string path;
    for (size_t i = 0; i < address.size(); ++i) {
        unsigned char ch = address[i];
        if (ch == '%') {
            if (i + 2 >= address.size() || !std::isxdigit((unsigned char)address[i + 1]) ||
                !std::isxdigit((unsigned char)address[i + 2])) return {};
            char hex[] = {address[i + 1], address[i + 2], 0};
            ch = static_cast<unsigned char>(std::strtoul(hex, nullptr, 16));
            if (ch == '/') return {};
            i += 2;
        }
        path += static_cast<char>(ch);
    }
    return absolute_path(path, base);
}

// Keep malformed OSC labels out of plain-text detection, even at the link cap.
const Link blocked_link = std::make_shared<Hyperlink>();

// #RGB through #RRRRGGGGBBBB, or rgb:r/g/b with independent component widths.
bool parse_color(std::string_view spec, uint32_t &color) {
    size_t width = 0;
    if (spec.substr(0, 1) == "#") {
        spec.remove_prefix(1);
        if (spec.empty() || spec.size() % 3) return false;
        width = spec.size() / 3;
    } else if (spec.substr(0, 4) == "rgb:" || spec.substr(0, 4) == "RGB:") {
        spec.remove_prefix(4);
        if (spec.empty() || spec.back() == '/') return false;
    } else return false;

    uint32_t packed = 0xff;
    for (int channel = 0; channel < 3; ++channel) {
        auto part = width ? spec.substr(0, width) : take_field(spec, '/');
        if (width) spec.remove_prefix(width);
        if (part.empty() || part.size() > 4) return false;
        unsigned value = 0;
        for (char c : part) {
            value <<= 4;
            if (c >= '0' && c <= '9') value += c - '0';
            else if (c >= 'a' && c <= 'f') value += c - 'a' + 10;
            else if (c >= 'A' && c <= 'F') value += c - 'A' + 10;
            else return false;
        }
        unsigned max = (1u << (4 * part.size())) - 1;
        packed = (packed << 8) | ((value * 255 + max / 2) / max);
    }
    if (!spec.empty()) return false;
    color = packed;
    return true;
}

bool is_word_char(uint32_t cp) {
    if (cp >= '0' && cp <= '9') return true;
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 'a' && cp <= 'z') return true;
    if (cp < 128) return cp == '_';
    using namespace SzpontUI::Utf8;
    auto kind = unicode_class(encode(cp), 0);
    return kind == WordClass::Word || kind == WordClass::Mark;
}

bool regional(uint32_t cp) { return cp >= 0x1f1e6 && cp <= 0x1f1ff; }

// Limit positive-width joins to pictographs. A stray ZWJ must not consume
// the next printable shell character or turn ordinary text into wide cells.
bool pictograph(uint32_t cp) {
    return (cp >= 0x1f000 && cp <= 0x1faff && !regional(cp)) ||
           (cp >= 0x2190 && cp <= 0x2bff) || cp == 0xa9 || cp == 0xae ||
           cp == 0x203c || cp == 0x2049 || cp == 0x2122 || cp == 0x2139 ||
           cp == 0x3030 || cp == 0x303d || cp == 0x3297 || cp == 0x3299;
}

// A column edit can cut a graphic at either endpoint. Clear both halves
// before moving columns so unrelated halves can never be joined together.
void split_at(std::vector<Cell> &cells, int col, const Cell &blank) {
    if (col > 0 && col < static_cast<int>(cells.size()) && !cells[col].width)
        cells[col - 1] = cells[col] = blank;
}

} // namespace

std::string Cell::utf8() const {
    if (!width) return {};
    auto text = SzpontUI::Utf8::encode(codepoint);
    if (suffix) for (auto cp : *suffix) text += SzpontUI::Utf8::encode(cp);
    return text;
}

TerminalSession::TerminalSession() {
    // Embedded sessions can start before X11 initializes LC_CTYPE.
    if (MB_CUR_MAX == 1) setlocale(LC_CTYPE, "C.UTF-8");
    reset_terminal();
}

TerminalSession::~TerminalSession() {
    detach();
}

void TerminalSession::reset_attributes() {
    screen_.cursor.fg = DEFAULT_FG_COLOR;
    screen_.cursor.bg = DEFAULT_BG_COLOR;
    screen_.cursor.attrs = 0;
    screen_.cursor.underline = {};
}

void TerminalSession::reset_terminal(bool preserve_history) {
    ++history_epoch_;
    end_update();
    if (preserve_history) {
        // RIS may follow a resize on the alternate screen. Reflow the saved
        // main buffer before detaching its last history row from the grid.
        set_alt_screen(47, false);
        break_before(0);
    } else {
        scrollback_.clear();
        observed_directory_.clear();
        output_directory_.reset();
        cached_path_.reset();
        path_point_ = {-1, 0};
    }
    ++paste_epoch_;
    for (int i = 0; i < 256; ++i) palette_[i] = color_256(i);
    overrides_.fill(0);
    cols_ = std::clamp(cols_, 16, 256);
    rows_ = std::clamp(rows_, 4, 128);
    screen_ = {};
    screen_.grid.assign(rows_, Row(cols_));
    screen_.bottom = rows_ - 1;
    inactive_ = screen_;
    alt_screen_ = false;
    alt_scroll_ = false;
    app_keypad_ = insert_mode_ = false;
    for (int x = 0; x < 256; ++x) tabs_[x] = x % 8 == 0;
    app_cursor_ = false;
    bracketed_paste_ = false;
    modify_other_keys_ = 0;
    focus_reporting_ = false;
    mouse_tracking_ = 0;
    sgr_mouse_ = false;
    state_ = ParserState::Normal;
    utf8_cp_ = 0;
    utf8_rem_ = 0;
    reset_attributes();
}

std::string TerminalSession::working_directory() const {
    if (!alive_ || hung_up_ || closing() || child_pid_ <= 1) return {};

    char name[64];
    snprintf(name, sizeof(name), "/proc/%d/cwd", child_pid_);
    int fd = retry_interrupted([&] { return open(name, O_RDONLY | O_CLOEXEC); });
    if (fd < 0) return {};

    // procfs emits one absolute path plus LF. Require EOF and strip only that LF.
    char path[cwd_capacity + 1];
    size_t used = 0;
    while (used < sizeof(path)) {
        auto n = retry_interrupted([&] { return read(fd, path + used, sizeof(path) - used); });
        if (n < 0) { close(fd); return {}; }
        if (!n) break;
        used += n;
    }
    close(fd);
    if (used < 2 || used == sizeof(path) || path[0] != '/' || path[used - 1] != '\n' ||
        memchr(path, '\0', used)) return {};

    // procfs also lists zombies. Leave reaping to the PTY lifecycle.
    proc_info_t entries[128];
    int count = getprocs(entries, std::size(entries));
    for (int i = 0; i < count; ++i) {
        const auto &p = entries[i];
        if (p.pid == child_pid_ && p.ppid == getpid() && (p.state == 0 || p.state == 4) &&
            getsid(p.pid) == p.pid) return std::string(path, used - 1);
    }
    return {};
}

bool TerminalSession::spawn(int cols, int rows, const std::string &shell_path,
                            const std::vector<std::string> &exec_args,
                            const std::string &custom_title, int cell_width, int cell_height,
                            const std::string &directory) {
    // Direct library callers may have no widget. A desktop activation token
    // still forbids disk fallback even when the X11 publication is unavailable.
    const char *desktop = getenv(SzpontSession::activation_env);
    SzpontUI::ThemeManager::Region region;
    if (SzpontUI::Application::instance() || (!session_system_only() && desktop && *desktop))
        region = SzpontUI::ThemeManager::instance().region();
    if (!begin_spawn(cols, rows, shell_path, exec_args, custom_title, cell_width, cell_height, directory, region))
        return false;
    int code = *finish_spawn(true);
    if (code) errno = code;
    return !code;
}

const char *TerminalSession::spawn_stage() const {
    switch (report_.stage) {
    case Stage::Pty: return "PTY";
    case Stage::Directory: return "Working directory";
    case Stage::Environment: return "Environment";
    case Stage::Signals: return "Signals";
    case Stage::Exec: return "Exec";
    default: return "Startup";
    }
}

bool TerminalSession::begin_spawn(int cols, int rows, const std::string &shell_path,
                                  const std::vector<std::string> &exec_args,
                                  const std::string &custom_title, int cell_width, int cell_height,
                                  const std::string &directory, SzpontUI::ThemeManager::Region region,
                                  std::optional<file_version_t> approved) {
    detach();
    report_ = {};
    received_ = 0;
    attempted_ = false;
    early_exit_.reset();
    auto initial = geometry(cols, rows, cell_width, cell_height);

    // Build argv before fork; the child must never unwind into the UI.
    const char *shell = shell_path.empty() ? getenv("SHELL") : shell_path.c_str();
    if (!shell || !*shell) shell = "/bin/sh";
    std::vector<char *> argv;
    if (exec_args.empty()) argv.push_back(const_cast<char *>(shell));
    for (const auto &a : exec_args) argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);

    session_settings_t settings{};
    auto retry_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(spawn_timeout_ms - 500);
    if (int code = prepare_region(region, settings, retry_until)) {
        report_ = {Stage::Environment, code};
        errno = code;
        return false;
    }

    int master = -1, slave = -1;
    // Inherit the line discipline and control characters of the fresh PTY.
    if (openpty(&master, &slave, nullptr, nullptr, &initial) < 0) {
        return false;
    }

    // openpty treats its winsize as best effort. Establish it before exec
    // so curses never observes the driver's default grid during startup.
    winsize actual{};
    if (ioctl(master, TIOCGWINSZ, &actual) < 0 || !same_size(actual, initial)) {
        for (int attempt = 0; ioctl(master, TIOCSWINSZ, &initial) < 0; ++attempt) {
            int code = errno;
            if (attempt < 3 && temporary_error(code)) continue;
            close(master);
            close(slave);
            errno = code;
            return false;
        }
    }

    int ready[2];
    if (retry_interrupted([&] { return tcgetattr(slave, &initial_modes_); }) < 0 ||
        fcntl(master, F_SETFL, O_NONBLOCK) < 0 || fcntl(master, F_SETFD, FD_CLOEXEC) < 0 ||
        pipe2(ready, O_CLOEXEC | O_NONBLOCK) < 0) {
        int code = errno;
        close(master);
        close(slave);
        errno = code;
        return false;
    }
    int preferred = directory.find('\0') == std::string::npos ? open_directory(directory.c_str()) : -1;
    char cwd[cwd_capacity];
    // Keep the launch directory available even if the selected path disappears
    // between fchdir and validation in the child.
    int preferred_error = errno;
    int fallback = -1;
    if (!approved) {
        if (preferred >= 0 && current_directory(cwd)) fallback = open_directory(cwd);
        if (fallback < 0) fallback = open_directory(getenv("HOME"));
        if (fallback < 0) fallback = open_directory("/");
    }
    spawn_deadline_ = std::chrono::steady_clock::now() + std::chrono::milliseconds(spawn_timeout_ms);
    pid_t pid = fork();
    if (pid != 0) {
        int saved = errno;
        if (preferred >= 0) close(preferred);
        if (fallback >= 0) close(fallback);
        errno = saved;
    }
    if (pid < 0) {
        int code = errno;
        close(ready[0]);
        close(ready[1]);
        close(master);
        close(slave);
        errno = code;
        return false;
    }

    if (pid == 0) {
        close(ready[0]);
        close(master);
        auto send = [&](Report message) {
            // A single writer and at most two records, both below PIPE_BUF.
            if (retry_interrupted([&] { return write(ready[1], &message, sizeof(message)); }) != sizeof(message))
                _exit(126);
        };
        auto fail = [&](Stage stage, int code) {
            send({stage, code > 0 ? code : EIO});
            _exit(126);
        };
        auto enter = [&](int fd) {
            return fd >= 0 && retry_interrupted([&] { return fchdir(fd); }) == 0 && current_directory(cwd);
        };
        auto verify = [&](int fd) {
            file_version_t actual{};
            if (retry_interrupted([&] { return fversion(fd, &actual); }) < 0) fail(Stage::Directory, errno);
            if (!actual.filesystem || !actual.generation || actual.filesystem != approved->filesystem ||
                actual.inode != approved->inode || actual.generation != approved->generation)
                fail(Stage::Directory, EAGAIN);
        };
        auto verify_cwd = [&] {
            // SzpontOS stores cwd by name. Check both relative resolution and
            // the absolute path exported to the shell, not just getcwd().
            for (const char *path : {".", static_cast<const char *>(cwd)}) {
                int fd = retry_interrupted([&] { return open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC); });
                if (fd < 0) fail(Stage::Directory, errno);
                verify(fd);
                close(fd);
            }
        };
        if (approved) {
            if (preferred < 0) fail(Stage::Directory, preferred_error);
            verify(preferred);
        }
        bool positioned = enter(preferred) || (!approved && (current_directory(cwd) || enter(fallback)));
        int directory_error = errno;
        if (preferred >= 0) close(preferred);
        if (fallback >= 0) close(fallback);
        if (!positioned) fail(Stage::Directory, directory_error);
        if (approved) verify_cwd();
        if (setenv("PWD", cwd, 1)) fail(Stage::Environment, errno);
        if (setsid() < 0 || retry_interrupted([&] { return ioctl(slave, TIOCSCTTY, nullptr); }) < 0 ||
            retry_interrupted([&] { return tcsetpgrp(slave, getpid()); }) < 0 ||
            dup2(slave, 0) < 0 || dup2(slave, 1) < 0 || dup2(slave, 2) < 0) {
            fail(Stage::Pty, errno);
        }
        if (slave > 2) close(slave);

        for (int sig : {SIGINT, SIGQUIT, SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT, SIGWINCH, SIGHUP, SIGCHLD})
            if (signal(sig, SIG_DFL) == SIG_ERR) fail(Stage::Signals, errno);
        sigset_t empty;
        if (sigemptyset(&empty) || sigprocmask(SIG_SETMASK, &empty, nullptr) < 0)
            fail(Stage::Signals, errno);

        // Clear inherited category overrides first. Leave messages following
        // LANG unless the live UI actually selected a different language.
        if (export_session_settings(&settings) || (region && region->messages != region->language &&
            setenv("LC_MESSAGES", region->messages.c_str(), 1))) fail(Stage::Environment, errno);
        if (setenv("TERM", "xterm-256color", 1) || setenv("COLORTERM", "truecolor", 1) ||
            setenv("TERM_PROGRAM", "Szponterm", 1) ||
            (exec_args.empty() && !shell_path.empty() && setenv("SHELL", shell, 1)) ||
            unsetenv("LINES") || unsetenv("COLUMNS")) fail(Stage::Environment, errno);

        // Distinguish death during preparation from CLOEXEC. This marker
        // alone never commits a session; execvp can still report an error.
        if (approved) verify_cwd();
        send({Stage::Attempt, 0});
        execvp(argv[0], argv.data());
        int code = errno;
        // SzpontOS execve currently returns EPERM for both a missing path
        // and an execute permission failure. Refine only that diagnostic.
        if (code == EPERM && strchr(argv[0], '/') && access(argv[0], X_OK) < 0) code = errno;
        send({Stage::Exec, code > 0 ? code : EIO});
        _exit(code == ENOENT ? 127 : 126);
    }

    close(ready[1]);
    close(slave);
    ready_fd_ = ready[0];
    requested_ = initial;
    master_fd_ = master;
    child_pid_ = pid;
    direct_command_ = !exec_args.empty();

    const char *slash = strrchr(argv[0], '/');
    pending_title_ = custom_title.empty() ? (slash ? slash + 1 : argv[0]) : custom_title;
    return true;
}

// nullopt means the UI should return to its dispatcher and try again.
std::optional<int> TerminalSession::finish_spawn(bool block) {
    using namespace std::chrono;
    auto fail = [&](int code, Stage stage = Stage::Handshake) {
        report_.stage = stage;
        abort_spawn();
        return code;
    };
    for (;;) {
        // A delayed UI dispatch may already have a complete result queued.
        auto n = read(ready_fd_, reinterpret_cast<char *>(&report_) + received_, sizeof(report_) - received_);
        if (n < 0) {
            int code = errno;
            if (code != EINTR && code != EAGAIN) return fail(code);
            auto remaining = spawn_deadline_ - steady_clock::now();
            if (remaining <= steady_clock::duration::zero()) return fail(ETIMEDOUT);
            if (code == EINTR) continue;
            if (!block) return std::nullopt;
            pollfd pfd{ready_fd_, POLLIN, 0};
            if (poll(&pfd, 1, duration_cast<milliseconds>(remaining).count() + 1) < 0 && errno != EINTR)
                return fail(errno);
            continue;
        }
        if (!n) {
            if (received_) return fail(EPROTO);
            if (!attempted_) return fail(EIO);
            break;
        }
        received_ += n;
        if (received_ != sizeof(report_)) continue;
        if (report_.code > 0) return fail(report_.code, report_.stage);
        if (attempted_ || report_.stage != Stage::Attempt || report_.code) return fail(EPROTO);
        attempted_ = true;
        received_ = 0;
    }

    // EOF can also be caused by a fatal signal. Preserve normal exits (even
    // 126/127) for check_exited, which drains the PTY after callbacks attach.
    int status;
    pid_t result = retry_interrupted([&] { return waitpid(child_pid_, &status, WNOHANG); });
    if (result < 0) return fail(errno);
    if (result == child_pid_) {
        early_exit_ = status;
        if (!WIFEXITED(status)) return fail(EIO);
    }
    close(ready_fd_);
    ready_fd_ = -1;
    title_ = std::move(pending_title_);
    confirmed_ = requested_;
    cols_ = confirmed_.ws_col;
    rows_ = confirmed_.ws_row;
    reset_terminal();
    exit_status_.reset();
    input_focused_ = write_failed_ = hung_up_ = false;
    alive_ = true;
    return 0;
}

pid_t TerminalSession::foreground_group() const {
    pid_t group = -1;
    if (!alive_ || hung_up_ || child_pid_ <= 1 || closing() ||
        retry_interrupted([&] { return ioctl(master_fd_, TIOCGPGRP, &group); }) < 0) return -1;
    return group;
}

TerminalSession::Activity TerminalSession::activity() const {
    Activity state;
    if (!alive_ || child_pid_ <= 1) return state;
    state.leader = child_pid_;
    state.command = direct_command_;
    state.alternate = alt_screen_;
    if (ioctl(master_fd_, TIOCGPGRP, &state.foreground) < 0 || state.foreground <= 1)
        state.uncertain = true;

    // getprocs is capped at 128 entries. Include stopped jobs and jobs
    // sharing the shell's process group, but exclude other PTYs and daemons.
    proc_info_t entries[128];
    int count = getprocs(entries, std::size(entries));
    if (count <= 0 || count == static_cast<int>(std::size(entries))) state.uncertain = true;
    for (int i = 0; i < count; ++i) {
        auto &p = entries[i];
        if (p.pid <= 1 || p.pid == child_pid_ || (p.state != 0 && p.state != 4)) continue;
        if (getsid(p.pid) == child_pid_) state.jobs.push_back(p.pid);
    }
    if (state.foreground > 1 && state.foreground != child_pid_ &&
        getsid(state.foreground) == child_pid_ && getpgid(state.foreground) == state.foreground &&
        std::find(state.jobs.begin(), state.jobs.end(), state.foreground) == state.jobs.end())
        state.jobs.push_back(state.foreground);
    std::sort(state.jobs.begin(), state.jobs.end());
    return state;
}

struct TerminalSession::Shutdown {
    using Clock = std::chrono::steady_clock;
    Activity targets;
    Clock::time_point next{};
    int stage{}, status{-1};
    bool reaped{};

    bool advance() {
        if (!reaped) {
            int result = 0;
            pid_t pid = waitpid(targets.leader, &result, WNOHANG);
            if (pid == targets.leader) {
                reaped = true;
                status = result;
            } else if (pid < 0) {
                if (errno != ECHILD) return false;
                reaped = true;
                return true; // An embedding host took ownership.
            }
        }
        if (stage == 3) return reaped; // Keep polling waitpid after SIGKILL.
        if (reaped && (targets.jobs.empty() || stage == 0)) return true;
        auto now = Clock::now();
        if (now < next) return false;
        int sig = stage == 0 ? SIGHUP : stage == 1 ? SIGTERM : SIGKILL;
        // Never use an ioctl result as a negative kill target. Revalidate
        // each member even when the shell exited before its jobs did.
        auto &jobs = targets.jobs;
        jobs.erase(std::remove_if(jobs.begin(), jobs.end(), [&](pid_t pid) {
            return pid <= 1 || pid == targets.leader || getsid(pid) != targets.leader || kill(pid, sig) < 0;
        }), jobs.end());
        if (!reaped) kill(targets.leader, sig); // waitpid just verified our child
        next = now + std::chrono::milliseconds(stage == 0 ? 250 : 500);
        ++stage;
        return reaped && (jobs.empty() || stage == 3);
    }

    static void resume(std::shared_ptr<Shutdown> task) {
        if (task->advance()) return;
        if (auto *app = SzpontUI::Application::instance()) {
            app->set_timeout(50, [task] { resume(task); });
            return;
        }
        // A headless owner may destroy a session without a UI dispatcher.
        auto *pending = new Shutdown(std::move(*task));
        pthread_t worker;
        auto finish = [](void *arg) -> void * {
            std::unique_ptr<Shutdown> job(static_cast<Shutdown *>(arg));
            while (!job->advance()) usleep(50000);
            return nullptr;
        };
        if (pthread_create(&worker, nullptr, finish, pending) == 0) pthread_detach(worker);
        else finish(pending);
    }
};

void TerminalSession::abort_spawn() {
    close(ready_fd_);
    ready_fd_ = -1;
    close(master_fd_);
    master_fd_ = -1;
    if (!early_exit_) {
        auto task = std::make_shared<Shutdown>();
        task->targets.leader = child_pid_;
        task->stage = 2; // No interactive session yet: kill and reap without waiting in the UI.
        Shutdown::resume(std::move(task));
    }
    child_pid_ = -1;
}

void TerminalSession::close_session() {
    if (!alive_ || child_pid_ <= 1 || closing()) return;
    begin_close(activity());
}

void TerminalSession::begin_close(Activity targets) {
    if (early_exit_) return;
    end_update();
    cancel_resize();
    pending_input_.clear();
    input_offset_ = 0;
    shutdown_ = std::make_shared<Shutdown>();
    shutdown_->targets = std::move(targets);
    // Start immediately, but deliver completion only from check_exited so
    // committing a multi-tab review cannot invalidate its own iterator.
    shutdown_->advance();
}

int TerminalSession::release_pty() {
    if (master_fd_ < 0) return 0;
    int fd = master_fd_;
    master_fd_ = -1;
    // The fresh pair had no foreground group. Closing the master clears it
    // after hangup delivery; the GUI belongs to a different session and
    // must never install its own group. EIO means the last slave is gone.
    int code = 0;
    if (retry_interrupted([&] { return tcsetattr(fd, TCSANOW, &initial_modes_); }) < 0 && errno != EIO)
        code = errno;
    if (close(fd) < 0 && !code) code = errno;
    return code;
}

void TerminalSession::detach() {
    if (ready_fd_ >= 0) abort_spawn();
    end_update();
    cancel_resize();
    close_session();
    release_pty();
    child_pid_ = -1;
    alive_ = false;
    if (shutdown_) Shutdown::resume(std::move(shutdown_));
}

void TerminalSession::begin_update() {
    if (frame_ || closing() || hung_up_) return;
    constexpr int timeout_ms = 1000;
    Frame frame;
    frame.deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    frame.history = scrollback_count();
    frame.offset = screen_.offset;
    frame.selection = screen_.selection;
    frame.x = screen_.cursor.x;
    frame.y = screen_.cursor.y;
    frame.cursor_visible = screen_.appearance.visible;
    frame.shape = live_shape();
    frame.blink = live_blink();
    frame.alternate = alt_screen_;
    frame.palette = palette_;
    frame.colors = {dynamic_color(0), dynamic_color(1), dynamic_color(2)};
    frame.title = title_;
    frame.rows.reserve(rows_);
    for (int r = 0; r < rows_; ++r) frame.rows.push_back(visible_row(r));
    frame_ = std::move(frame);

    auto weak = weak_from_this();
    if (auto *app = SzpontUI::Application::instance(); app && !weak.expired()) {
        sync_timer_ = app->set_timeout(timeout_ms, [weak] {
            if (auto session = weak.lock()) {
                session->sync_timer_ = 0;
                session->end_update();
                if (session->on_dirty) session->on_dirty();
            }
        });
    }
}

void TerminalSession::end_update() {
    if (sync_timer_) {
        if (auto *app = SzpontUI::Application::instance()) app->cancel_timer(sync_timer_);
        sync_timer_ = 0;
    }
    frame_.reset();
}

void TerminalSession::expire_update() {
    // Also cover standalone sessions and a busy event loop before timer dispatch.
    if (frame_ && std::chrono::steady_clock::now() >= frame_->deadline) {
        end_update();
        if (on_dirty) on_dirty();
    }
}

void TerminalSession::set_output_directory(std::string path) {
    if (output_directory_ && *output_directory_ == path) return;
    output_directory_.reset();
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX || !link_text(path)) return;
    for (auto &slot : directories_) {
        auto dir = slot.lock();
        if (dir && *dir == path) {
            output_directory_ = std::move(dir);
            return;
        }
    }
    if (directories_.size() >= 512) {
        directories_.erase(std::remove_if(directories_.begin(), directories_.end(),
            [](const auto &dir) { return dir.expired(); }), directories_.end());
        if (directories_.size() >= 512) return;
    }
    output_directory_ = std::make_shared<const std::string>(std::move(path));
    directories_.push_back(output_directory_);
}

void TerminalSession::feed(std::string_view bytes) {
    expire_update();
    for (unsigned char byte : bytes) put_byte(byte);
    if (!bytes.empty()) ++text_revision_;
    if (on_dirty) on_dirty();
}

bool TerminalSession::read_pty() {
    expire_update();
    if (master_fd_ < 0) return false;
    char buf[8192];
    bool read_any = false;
    bool eof_or_err = false;
    // Leave time for X11 input and resize events under continuous PTY output.
    for (int budget = 16; budget; --budget) {
        ssize_t n = read(master_fd_, buf, sizeof(buf));
        if (n > 0) {
            // Preserve in-band OSC 7 across fragmented PTY reads until the
            // shell itself changes directory. Never consult it at click time.
            auto cwd = working_directory();
            if (cwd != observed_directory_) {
                observed_directory_ = cwd;
                set_output_directory(std::move(cwd));
            }
            read_any = true;
            for (ssize_t i = 0; i < n; ++i) put_byte(static_cast<uint8_t>(buf[i]));
        } else if (n == 0) {
            eof_or_err = true;
            break;
        } else {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) break;
            // A closed slave may report EIO rather than EOF.
            if (errno != EIO && on_pty_error) on_pty_error(errno);
            eof_or_err = true;
            break;
        }
    }
    if (eof_or_err && utf8_rem_) {
        utf8_rem_ = 0;
        put_codepoint(0xfffd);
        read_any = true;
    }
    flush_input(); // POLLOUT can arrive without any terminal output.
    if (eof_or_err && frame_) {
        end_update();
        read_any = true;
    }
    if (read_any) ++text_revision_;
    if (read_any && on_dirty) on_dirty();
    if (eof_or_err && alive_ && !hung_up_) {
        cancel_resize();
        hung_up_ = true;
        if (on_hangup) on_hangup();
    }
    return read_any;
}

bool TerminalSession::check_exited() {
    expire_update();
    if (!alive_ || child_pid_ <= 1) return !alive_;
    flush_input(); // Also retry a blocked paste when the child produces no output.
    int status = 0;
    pid_t res;
    if (early_exit_) {
        status = *early_exit_;
        early_exit_.reset();
        res = child_pid_;
    } else if (shutdown_) {
        if (!shutdown_->advance()) return false;
        status = shutdown_->status;
        res = child_pid_;
        shutdown_.reset();
    } else res = waitpid(child_pid_, &status, WNOHANG);
    // An embedding application may already have reaped this child.
    if (res == child_pid_ || (res < 0 && errno == ECHILD)) {
        cancel_resize();
        child_pid_ = -1;
        // Keep start() busy through final title, output and error callbacks.
        if (res < 0) status = -1;
        read_pty(); // Drain final output even if the embedding host reaped first.
        end_update();
        if (master_fd_ >= 0) {
            if (!hung_up_ && on_hangup) on_hangup();
            int code = release_pty();
            if (code && on_pty_error) on_pty_error(code);
        }
        if (!pending_input_.empty() && on_input_error) on_input_error(EIO);
        pending_input_.clear();
        input_offset_ = 0;
        mouse_tracking_ = 0;
        alt_scroll_ = false;
        focus_reporting_ = false;
        screen_.appearance.visible = false;
        exit_status_ = status;
        alive_ = false;
        if (auto callback = on_closed) callback(status);
        return true;
    }
    if (resize_retries_ && !resize_timer_) apply_resize();
    return false;
}

void TerminalSession::flush_input() {
    if (pending_input_.empty()) return;
    int error = 0;
    // Bound work per dispatch even when a fast reader never fills the PTY.
    for (int budget = 16; budget && input_offset_ < pending_input_.size(); --budget) {
        ssize_t n = write(master_fd_, pending_input_.data() + input_offset_,
                          std::min<size_t>(4096, pending_input_.size() - input_offset_));
        if (n > 0) {
            input_offset_ += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            error = n < 0 ? errno : EIO;
            write_failed_ = true;
            break;
        }
    }
    if (error || input_offset_ == pending_input_.size()) {
        pending_input_.clear();
        input_offset_ = 0;
    }
    if (error) write_failed_ = true;
    if (on_write_pending) on_write_pending(!pending_input_.empty());
    if (error && on_input_error) on_input_error(error);
}

void TerminalSession::write_input(std::string_view data) {
    enqueue_input(data, false);
}

void TerminalSession::set_input_focus(bool focused) {
    // Track actual focus even with reporting off. DECSET and RIS change the
    // subscription, not keyboard ownership, and must not synthesize events.
    if (input_focused_ == focused) return;
    input_focused_ = focused;
    if (focus_reporting_ && !hung_up_)
        enqueue_input(focused ? "\033[I" : "\033[O", false, true);
}

bool TerminalSession::validate_paste(std::string_view text) {
    // Validate the entire frame before enqueuing even its opening delimiter.
    // A clipboard-supplied terminator would turn subsequent lines into keys.
    if (bracketed_paste_) {
        if (text.size() > 1024 * 1024) {
            if (on_input_error) on_input_error(EMSGSIZE);
            return false;
        }
        if (text.find("\033[201~") != std::string_view::npos ||
            text.find('\0') != std::string_view::npos) {
            if (on_input_error) on_input_error(EILSEQ);
            return false;
        }
    }
    return true;
}

void TerminalSession::paste(std::string_view text) {
    if (validate_paste(text)) enqueue_input(text, bracketed_paste_);
}

void TerminalSession::enqueue_input(std::string_view data, bool bracketed, bool reply, size_t repeat) {
    if (!accepts_input() || data.empty() || !repeat) return;
    constexpr size_t limit = 16 * 1024 * 1024;
    constexpr std::string_view begin = "\033[200~", end = "\033[201~";
    size_t framing = bracketed ? begin.size() + end.size() : 0;
    size_t available = limit - (pending_input_.size() - input_offset_);
    // Admit a coalesced wheel event as one batch before expanding its pulses.
    if (write_failed_ || available < framing || repeat > (available - framing) / data.size()) {
        if (on_input_error) on_input_error(write_failed_ ? EIO : ENOBUFS);
        return;
    }
    if (input_offset_ && (input_offset_ >= pending_input_.size() / 2 ||
                          pending_input_.size() + data.size() * repeat + framing > limit)) {
        pending_input_.erase(0, input_offset_);
        input_offset_ = 0;
    }
    if (bracketed) pending_input_.append(begin);
    for (size_t i = 0; i < repeat; ++i) pending_input_.append(data);
    if (bracketed) pending_input_.append(end);
    flush_input();
    if (reply) return; // Device reports must not scroll the user's viewport.
    screen_.selected_command = 0;
    screen_.view_anchor = {-1, 0};
    if (screen_.offset != 0) {
        screen_.offset = 0;
        if (on_dirty) on_dirty();
    }
}

void TerminalSession::send_mouse(int button_code, int col, int row, bool pressed, size_t repeat) {
    if (!mouse_tracking_ || master_fd_ < 0) return;
    char seq[64];
    int len = 0;
    if (sgr_mouse_) {
        len = snprintf(seq, sizeof(seq), "\033[<%d;%d;%d%c",
                       button_code, col + 1, row + 1, pressed ? 'M' : 'm');
    } else if (col < 223 && row < 223) {
        if (!pressed) button_code = (button_code & ~3) | 3;
        len = snprintf(seq, sizeof(seq), "\033[M%c%c%c",
                       32 + button_code, 33 + col, 33 + row);
    }
    if (len > 0) enqueue_input(std::string_view(seq, static_cast<size_t>(len)), false, false, repeat);
}

void TerminalSession::cancel_resize() {
    if (resize_timer_) {
        if (auto *app = SzpontUI::Application::instance()) app->cancel_timer(resize_timer_);
        resize_timer_ = 0;
    }
    resize_retries_ = 0;
}

bool TerminalSession::schedule_resize(int delay) {
    auto *app = SzpontUI::Application::instance();
    auto weak = weak_from_this();
    if (!app || weak.expired()) return false;
    resize_timer_ = app->set_timeout(delay, [weak] {
        if (auto session = weak.lock()) {
            session->resize_timer_ = 0;
            session->apply_resize();
        }
    });
    return resize_timer_ != 0;
}

void TerminalSession::resize(int cols, int rows, int cell_width, int cell_height) {
    auto next = geometry(cols, rows, cell_width, cell_height);
    if (!same_size(next, requested_)) resize_retries_ = 0;
    requested_ = next;
    if (master_fd_ >= 0) {
        if (closing() || hung_up_ || child_pid_ <= 1 || same_size(requested_, confirmed_)) {
            cancel_resize();
            return;
        }
        // Keep the first deadline during a drag; only the target changes.
        if (resize_timer_ || schedule_resize(16)) return;
    }
    apply_resize();
}

void TerminalSession::apply_resize() {
    if (master_fd_ >= 0) {
        if (closing() || hung_up_ || child_pid_ <= 1) return;
        if (ioctl(master_fd_, TIOCSWINSZ, &requested_) < 0) {
            int code = errno;
            if (temporary_error(code) && resize_retries_ < 5) {
                // Standalone sessions without an application retry in check_exited.
                schedule_resize(16 << resize_retries_++);
                return;
            }
            resize_retries_ = 0;
            if (on_pty_error) on_pty_error(code);
            return;
        }
        resize_retries_ = 0;
    }
    bool release_frame = frame_ && !same_size(requested_, confirmed_);
    confirmed_ = requested_;
    if (release_frame) end_update();
    // Parse output against the old grid until the PTY accepts the change.
    // The inactive shell is reflowed only when set_alt_screen restores it.
    if (cols_ == requested_.ws_col && rows_ == requested_.ws_row) {
        if (release_frame && on_dirty) on_dirty();
        return;
    }
    fit_screen(requested_.ws_col, requested_.ws_row);
    cols_ = requested_.ws_col;
    rows_ = requested_.ws_row;
    ++text_revision_;
    if (on_dirty) on_dirty();
}

void TerminalSession::fit_screen(int cols, int rows) {
    auto &s = screen_;
    int old_rows = static_cast<int>(s.grid.size());
    int old_cols = static_cast<int>(s.grid.front().cells.size());
    if (old_rows == rows && old_cols == cols) return;
    // Physical columns have no stable mapping across logical-line reflow.
    if (s.selection.rectangular) s.selection = {};
    else s.selection.origin.reset();
    if (s.at_margin && cols != old_cols) s.cluster = ClusterState::Closed;
    s.bottom = s.bottom == old_rows - 1 ? rows - 1 : std::min(s.bottom, rows - 1);
    if (s.top >= s.bottom) {
        s.top = 0;
        s.bottom = rows - 1;
    }
    if (!alt_screen_) {
        reflow(cols, rows);
        return;
    }

    // Full-screen applications address a rectangular grid and redraw on SIGWINCH.
    if (s.cursor.x >= cols) s.cluster = ClusterState::Closed;
    int shift = std::max(0, s.cursor.y + 1 - rows);
    if (s.search_anchor.line >= 0) {
        s.search_anchor.line -= shift;
        if (s.search_anchor.line >= rows || s.search_anchor.col >= cols) s.search_anchor = {-1, 0};
    }
    s.grid.erase(s.grid.begin(), s.grid.begin() + shift);
    s.grid.resize(rows);
    for (auto &line : s.grid) {
        split_at(line.cells, cols, Cell{});
        line.cells.resize(cols);
        if (cols != old_cols) line.wrapped = false;
    }
    s.grid.back().wrapped = false;
    s.selection = {};
    for (Cursor *c : {&s.cursor, &s.saved}) {
        if (c->wrap_pending && cols != old_cols) {
            if (cols > old_cols) ++c->x;
            c->wrap_pending = false;
        }
        c->x = std::min(c->x, cols - 1);
        c->y = std::clamp(c->y - shift, c->origin ? s.top : 0, c->origin ? s.bottom : rows - 1);
    }
}

int TerminalSession::Row::extent() const {
    int n = static_cast<int>(cells.size());
    if (wrapped) return n - int(padded);
    while (n) {
        const auto &cell = cells[n - 1];
        if (cell.printed || cell.codepoint != ' ' || cell.attrs || cell.underline.style != UnderlineStyle::Off ||
            cell.fg != DEFAULT_FG_COLOR || cell.bg != DEFAULT_BG_COLOR) break;
        --n;
    }
    return n;
}

void TerminalSession::reflow(int cols, int rows) {
    ++history_epoch_;
    auto &s = screen_;
    const int history = scrollback_count();
    // On return from the alternate screen cols_/rows_ describe the editor.
    int stop = history + static_cast<int>(s.grid.size());
    const auto selection = s.selection;
    const TermCoord view = s.view_anchor;
    const TermCoord search = s.search_anchor;
    s.search_anchor = {-1, 0};
    const Cursor cursor = s.cursor, saved = s.saved;
    int required = std::max(history + 1, history + std::max(cursor.y + cursor.reflow_delta,
                                                          saved.y + saved.reflow_delta) + 1);
    required = std::max(required, view.line + 1);
    // Markers are ordered, so map them in the same pass as the cells.
    for (auto &cmd : s.commands) {
        for (int i = 0; i < cmd.count; ++i) cmd.points[i].line -= s.command_origin;
        required = std::max(required, cmd.points[cmd.count - 1].line + 1);
    }
    s.command_origin = 0;
    auto command = s.commands.begin();
    int point = 0;
    if (selection.active) required = std::max(required, std::max(selection.anchor.line, selection.end.line) + 1);
    // Consume spare blank rows before pushing useful content into history.
    while (stop > required && stop > history && !line_at(stop - 1).extent() &&
           (stop == 1 || !line_at(stop - 2).wrapped)) --stop;

    std::deque<Row> output;
    int produced = 0;
    int x = 0;
    auto next_row = [&](bool soft) {
        if (soft) {
            output.back().wrapped = true;
            output.back().padded = x < cols;
        }
        output.emplace_back(cols);
        if (static_cast<int>(output.size()) > scrollback_limit_ + rows) output.pop_front();
        ++produced;
        x = 0;
    };
    // Map one source row at a time: a wide graphic may introduce or remove
    // a right-margin gap, so logical offsets cannot use a fixed row stride.
    TermCoord positions[257];
    for (int line = 0; line < stop; ++line) {
        if (!line || !line_at(line - 1).wrapped) next_row(false);
        const auto &src = line_at(line);
        const int extent = src.extent();
        for (int i = 0; i < extent;) {
            const auto &cell = src.cells[i];
            const int span = cell.width == 2 ? 2 : 1;
            if (x + span > cols) next_row(true);
            // Keep physical offsets for CUP and selection, but wrap only
            // between clusters, never between a lead and its continuation.
            for (int j = 0; j < span; ++j, ++i) {
                positions[i] = {produced - 1, x};
                output.back().cells[x++] = src.cells[i];
            }
        }
        positions[extent] = {produced - 1, x};
        int length = extent;
        auto place = [&](const Cursor &old, Cursor &c) {
            if (history + old.y + old.reflow_delta != line) return;
            int offset = old.x + int(old.wrap_pending);
            while (length < offset) {
                if (x == cols) next_row(true);
                positions[length++] = {produced - 1, x++};
                positions[length] = {produced - 1, x};
            }
            auto p = positions[offset];
            c.wrap_pending = old.auto_wrap && offset && positions[offset - 1].col == cols - 1 &&
                             (old.wrap_pending || (offset == extent && old.x != 0));
            if (c.wrap_pending) p = positions[offset - 1];
            else if (p.col == cols) {
                next_row(true);
                positions[offset] = p = {produced - 1, 0};
            }
            c.x = p.col;
            c.y = p.line;
        };
        place(cursor, s.cursor);
        place(saved, s.saved);
        while (command != s.commands.end() && command->points[point].line == line) {
            auto &p = command->points[point];
            p = positions[std::min(p.col, length)];
            if (++point == command->count) {
                ++command;
                point = 0;
            }
        }
        auto map = [&](TermCoord from, bool start = false) {
            if (from.col >= length && start) return positions[length];
            return positions[std::clamp(from.col, 0, std::max(0, length - 1))];
        };
        if (view.line == line) s.view_anchor = map(view);
        if (search.line == line && search.col < extent) s.search_anchor = positions[search.col];
        if (selection.anchor.line == line)
            s.selection.anchor = map(selection.anchor, selection.anchor < selection.end);
        if (selection.end.line == line)
            s.selection.end = map(selection.end, selection.end < selection.anchor);
    }
    int split = std::max(0, produced - rows);
    int dropped = produced - static_cast<int>(output.size());
    s.grid.clear();
    auto begin = output.end() - std::min(rows, produced);
    for (auto it = begin; it != output.end(); ++it) s.grid.push_back(std::move(*it));
    output.erase(begin, output.end());
    scrollback_.swap(output);
    s.grid.resize(rows, Row(cols));
    for (auto *c : {&s.cursor, &s.saved}) {
        int logical = std::max(dropped, c->y) - split;
        c->y = std::clamp(logical, c->origin ? s.top : 0, c->origin ? s.bottom : rows - 1);
        c->reflow_delta = logical - c->y;
    }
    if (view.line >= 0) {
        s.view_anchor.line -= dropped;
        if (s.view_anchor.line < 0) s.view_anchor = {};
        s.offset = std::max(0, scrollback_count() - s.view_anchor.line);
    }
    s.selection.drop_front(dropped);
    if (s.selection.anchor.col >= cols || s.selection.end.col >= cols) s.selection = {};
    drop_command_rows(dropped);
    if (s.search_anchor.line >= 0) s.search_anchor.line -= dropped;
}

void TerminalSession::clear_scrollback_and_screen() {
    end_update();
    ++text_revision_;
    ++history_epoch_;
    screen_.search_anchor = {-1, 0};
    screen_.commands.clear();
    screen_.selected_command = 0;
    if (!alt_screen_) scrollback_.clear();
    screen_.offset = 0;
    screen_.view_anchor = {-1, 0};
    screen_.saved.reflow_delta = 0;
    screen_.selection = {};
    clear_all(true);
    home();
    if (on_dirty) on_dirty();
}

void TerminalSession::set_scrollback_limit(int limit) {
    scrollback_limit_ = std::clamp(limit, 500, 20000);
    const auto previous = scrollback_.size();
    trim_history(scrollback_limit_);
    if (previous != scrollback_.size() && !alt_screen_) {
        ++text_revision_;
        if (on_dirty) on_dirty();
    }
}

std::pair<int, int> Selection::columns(int line, const std::vector<Cell> &cells) const {
    auto first = std::min(anchor, end), last = std::max(anchor, end);
    if (line < first.line || line > last.line) return {};
    int width = static_cast<int>(cells.size());
    int left = rectangular ? std::min(anchor.col, end.col) : (line == first.line ? first.col : 0);
    int right = rectangular ? std::max(anchor.col, end.col) : (line == last.line ? last.col : width - 1);
    left = std::clamp(left, 0, width);
    int stop = std::clamp(right, -1, width - 1) + 1;
    if (left >= stop) return {};
    if (left && !cells[left].width) --left;
    if (stop < width && !cells[stop].width) ++stop;
    return {left, stop};
}

void Selection::extend(std::pair<TermCoord, TermCoord> base, std::pair<TermCoord, TermCoord> target) {
    rectangular = false;
    bool backward = target.first < base.first;
    anchor = backward ? base.second : base.first;
    end = backward ? target.first : target.second;
    active = true;
}

void Selection::invalidate(TermCoord first, TermCoord last) {
    if (rectangular) {
        if (last.line < std::min(anchor.line, end.line) || first.line > std::max(anchor.line, end.line)) return;
        // Multi-row edits move entire rows; single-row edits include split graphics.
        if (first.line == last.line && (last.col < std::min(anchor.col, end.col) ||
                                       first.col > std::max(anchor.col, end.col))) return;
        *this = {};
        return;
    }
    if ((active || origin) && !(last < std::min(anchor, end)) && !(std::max(anchor, end) < first))
        *this = {};
}

void Selection::drop_front(int count) {
    if (!count || (!active && !origin)) return;
    if (anchor.line < count || end.line < count) {
        *this = {};
        return;
    }
    anchor.line -= count;
    end.line -= count;
    if (origin) {
        origin->first.line -= count;
        origin->second.line -= count;
    }
}

void TerminalSession::trim_history(int limit) {
    int excess = static_cast<int>(scrollback_.size()) - limit;
    if (excess <= 0) return;
    dropped_rows_ += excess;
    drop_command_rows(excess);
    scrollback_.erase(scrollback_.begin(), scrollback_.begin() + excess);
    auto &main = alt_screen_ ? inactive_ : screen_;
    if (main.search_anchor.line >= 0) main.search_anchor.line -= excess;
    main.selection.drop_front(excess);
    if (main.view_anchor.line >= 0) {
        main.view_anchor.line -= excess;
        if (main.view_anchor.line < 0) main.view_anchor = {};
        main.offset = std::max(0, limit - main.view_anchor.line);
    }
    for (auto *c : {&main.cursor, &main.saved})
        c->reflow_delta = std::max(c->reflow_delta, -limit - c->y);
}

void TerminalSession::scroll_by(int delta) {
    scroll_to(screen_.offset + delta);
}

void TerminalSession::scroll_to(int offset) {
    bool deselected = screen_.selected_command != 0;
    screen_.selected_command = 0;
    if (alt_screen_) {
        screen_.offset = 0;
        return;
    }
    int clamped = std::clamp(offset, 0, scrollback_count());
    screen_.view_anchor = {clamped ? scrollback_count() - clamped : -1, 0};
    if (clamped == screen_.offset && !deselected) return;
    screen_.offset = clamped;
    if (on_dirty) on_dirty();
}

int TerminalSession::visible_first_line() const {
    return std::max(0, displayed_history() - scroll_offset());
}

const TerminalSession::Row &TerminalSession::line_at(int abs_line) const {
    int sb = scrollback_count();
    return abs_line < sb ? scrollback_[abs_line] : screen_.grid[abs_line - sb];
}

const std::vector<Cell> *TerminalSession::row_at(int abs_line) const {
    if (abs_line < 0 || abs_line >= total_lines()) return nullptr;
    return &line_at(abs_line).cells;
}

const std::vector<Cell> &TerminalSession::visible_row(int screen_row) const {
    if (frame_) return frame_->rows[std::clamp(screen_row, 0, rows_ - 1)];
    int line_idx = visible_first_line() + std::clamp(screen_row, 0, rows_ - 1);
    if (const auto *row = row_at(line_idx)) return *row;
    return screen_.grid[std::clamp(screen_row, 0, rows_ - 1)].cells;
}

void TerminalSession::break_before(int row) {
    if (row > 0) screen_.grid[row - 1].wrapped = false;
    else if (!alt_screen_ && !scrollback_.empty()) scrollback_.back().wrapped = false;
}

void TerminalSession::clear_line(int row, int start_col, int end_col, bool default_attrs) {
    if (row < 0 || row >= rows_) return;
    start_col = std::max(0, start_col);
    end_col = std::min(cols_, end_col);
    if (start_col >= end_col) return;
    auto &cells = screen_.grid[row].cells;
    if (!cells[start_col].width) --start_col;
    if (end_col < cols_ && !cells[end_col].width) ++end_col;
    int line = scrollback_count() + row;
    screen_.selection.invalidate({line, start_col}, {line, end_col - 1});
    if (end_col == cols_) {
        screen_.grid[row].wrapped = false;
        if (!start_col) break_before(row);
    }
    uint32_t fg = default_attrs ? DEFAULT_FG_COLOR : screen_.cursor.fg;
    uint32_t bg = default_attrs ? DEFAULT_BG_COLOR : screen_.cursor.bg;
    for (int c = start_col; c < end_col; ++c) {
        screen_.grid[row].cells[c] = {' ', fg, bg, 0};
    }
}

void TerminalSession::clear_all(bool default_attrs) {
    screen_.link.reset();
    for (int r = 0; r < rows_; ++r) clear_line(r, 0, cols_, default_attrs);
}

void TerminalSession::push_scrollback(const Row &row) {
    scrollback_.push_back(row);
    if (screen_.view_anchor.line >= 0)
        screen_.offset = std::max(0, scrollback_count() - screen_.view_anchor.line);
    trim_history(scrollback_limit_);
}

// Full-screen scrolling into history preserves unified coordinates. Region
// edits instead move the anchored graphic within a bounded row or column range.
void TerminalSession::shift_anchors(int top, int delta, bool columns) {
    const int history = scrollback_count();
    if (!columns) top += history;
    const int bottom = columns ? cols_ - 1 : history + screen_.bottom;
    if (columns) {
        int line = history + screen_.cursor.y;
        const auto &cells = screen_.grid[screen_.cursor.y].cells;
        screen_.selection.invalidate({line, top - int(!cells[top].width)}, {line, bottom});
    } else screen_.selection.invalidate({top, 0}, {bottom, cols_ - 1});
    auto shift = [&](TermCoord &anchor, int origin) {
        if (columns && anchor.line != origin + history + screen_.cursor.y) return true;
        int &position = columns ? anchor.col : anchor.line;
        int offset = columns ? 0 : origin;
        if (position < top + offset || position > bottom + offset) return true;
        position += delta;
        return position >= top + offset && position <= bottom + offset;
    };
    if (!shift(screen_.search_anchor, 0)) screen_.search_anchor = {-1, 0};
    auto &commands = screen_.commands;
    // Skip immutable scrollback and discard a range if a boundary was lost.
    int first = screen_.command_origin + (columns ? history + screen_.cursor.y : top);
    auto start = std::lower_bound(commands.begin(), commands.end(), first,
        [](const Command &cmd, int line) { return cmd.points[cmd.count - 1].line < line; });
    auto keep = start;
    for (auto it = start; it != commands.end(); ++it) {
        int i = 0;
        while (i < it->count && shift(it->points[i], screen_.command_origin)) ++i;
        if (i == it->count) *keep++ = *it;
    }
    commands.erase(keep, commands.end());
}

void TerminalSession::scroll_up(int count) {
    int n = std::min(count, screen_.bottom - screen_.top + 1);
    if (!alt_screen_ && screen_.top == 0 && screen_.bottom == rows_ - 1)
        for (int i = 0; i < n; ++i) push_scrollback(screen_.grid[i]);
    else {
        shift_anchors(screen_.top, -n);
        break_before(screen_.top);
    }
    std::rotate(screen_.grid.begin() + screen_.top, screen_.grid.begin() + screen_.top + n,
                screen_.grid.begin() + screen_.bottom + 1);
    for (int i = 0; i < n; ++i) clear_line(screen_.bottom - i, 0, cols_, false);
}

void TerminalSession::scroll_down(int count) {
    int n = std::min(count, screen_.bottom - screen_.top + 1);
    shift_anchors(screen_.top, n);
    auto end = screen_.grid.begin() + screen_.bottom + 1;
    std::rotate(screen_.grid.begin() + screen_.top, end - n, end);
    screen_.grid[screen_.bottom].wrapped = false;
    for (int i = 0; i < n; ++i) clear_line(screen_.top + i, 0, cols_, false);
}

void TerminalSession::insert_lines(int count) {
    if (screen_.cursor.y < screen_.top || screen_.cursor.y > screen_.bottom) return;
    int n = std::min(count, screen_.bottom - screen_.cursor.y + 1);
    shift_anchors(screen_.cursor.y, n);
    auto end = screen_.grid.begin() + screen_.bottom + 1;
    std::rotate(screen_.grid.begin() + screen_.cursor.y, end - n, end);
    screen_.grid[screen_.bottom].wrapped = false;
    for (int i = 0; i < n; ++i) clear_line(screen_.cursor.y + i, 0, cols_, false);
    screen_.cursor.x = 0;
}

void TerminalSession::delete_lines(int count) {
    if (screen_.cursor.y < screen_.top || screen_.cursor.y > screen_.bottom) return;
    int n = std::min(count, screen_.bottom - screen_.cursor.y + 1);
    shift_anchors(screen_.cursor.y, -n);
    break_before(screen_.cursor.y);
    std::rotate(screen_.grid.begin() + screen_.cursor.y, screen_.grid.begin() + screen_.cursor.y + n,
                screen_.grid.begin() + screen_.bottom + 1);
    for (int i = 0; i < n; ++i) clear_line(screen_.bottom - i, 0, cols_, false);
    screen_.cursor.x = 0;
}

void TerminalSession::insert_chars(int count) {
    if (count <= 0) count = 1;
    if (screen_.cursor.y < 0 || screen_.cursor.y >= rows_ || screen_.cursor.x < 0 || screen_.cursor.x >= cols_) return;
    count = std::min(count, cols_ - screen_.cursor.x);
    shift_anchors(screen_.cursor.x, count, true);
    auto &row = screen_.grid[screen_.cursor.y].cells;
    screen_.grid[screen_.cursor.y].wrapped = false;
    Cell blank{' ', screen_.cursor.fg, screen_.cursor.bg};
    split_at(row, screen_.cursor.x, blank);
    split_at(row, cols_ - count, blank);
    for (int c = cols_ - 1; c >= screen_.cursor.x + count; --c) row[c] = row[c - count];
    clear_line(screen_.cursor.y, screen_.cursor.x, screen_.cursor.x + count, false);
}

void TerminalSession::delete_chars(int count) {
    if (count <= 0) count = 1;
    if (screen_.cursor.y < 0 || screen_.cursor.y >= rows_ || screen_.cursor.x < 0 || screen_.cursor.x >= cols_) return;
    count = std::min(count, cols_ - screen_.cursor.x);
    shift_anchors(screen_.cursor.x, -count, true);
    auto &row = screen_.grid[screen_.cursor.y].cells;
    Cell blank{' ', screen_.cursor.fg, screen_.cursor.bg};
    split_at(row, screen_.cursor.x, blank);
    split_at(row, screen_.cursor.x + count, blank);
    for (int c = screen_.cursor.x; c < cols_ - count; ++c) row[c] = row[c + count];
    std::fill(row.end() - count, row.end(), blank);
    screen_.grid[screen_.cursor.y].wrapped = false;
}

void TerminalSession::erase_chars(int count) {
    if (count <= 0) count = 1;
    if (screen_.cursor.y < 0 || screen_.cursor.y >= rows_ || screen_.cursor.x < 0 || screen_.cursor.x >= cols_) return;
    clear_line(screen_.cursor.y, screen_.cursor.x, std::min(cols_, screen_.cursor.x + count), false);
}

void TerminalSession::home() {
    screen_.cluster = ClusterState::Closed;
    auto &c = screen_.cursor;
    c.reflow_delta = 0;
    c.x = 0;
    c.y = c.origin ? screen_.top : 0;
    c.wrap_pending = false;
}

void TerminalSession::restore_cursor() {
    screen_.cluster = ClusterState::Closed;
    auto &c = screen_.cursor;
    c = screen_.saved;
    if (c.origin) c.y = std::clamp(c.y, screen_.top, screen_.bottom);
}

void TerminalSession::set_alt_screen(int mode, bool enable) {
    if (alt_screen_ == enable) return;
    screen_.selection = {};
    ++history_epoch_;
    // Swapping the entire screen already saves the live cursor for 1049;
    // keep the shell's independent DECSC slot intact as well.
    if (!enable && mode == 1047) clear_all(true);
    std::swap(screen_, inactive_);
    set_input_mode(alt_screen_, enable);
    if (enable && mode == 1049) {
        screen_ = {};
        screen_.bottom = rows_ - 1;
        screen_.grid.assign(rows_, Row(cols_));
    } else {
        fit_screen(cols_, rows_);
    }
    if (enable) screen_.appearance = inactive_.appearance;
}

void TerminalSession::index_line(bool reverse) {
    screen_.cluster = ClusterState::Closed;
    auto &c = screen_.cursor;
    c.reflow_delta = 0;
    if (!reverse) screen_.grid[c.y].wrapped = false;
    c.wrap_pending = false;
    if (reverse && c.y == screen_.top) scroll_down(1);
    else if (!reverse && c.y == screen_.bottom) scroll_up(1);
    else c.y = std::clamp(c.y + (reverse ? -1 : 1), 0, rows_ - 1);
}

void TerminalSession::tabulate(int count, bool reverse) {
    auto &c = screen_.cursor;
    c.reflow_delta = 0;
    c.wrap_pending = false;
    int edge = reverse ? 0 : cols_ - 1;
    while (count && c.x != edge) {
        c.x += reverse ? -1 : 1;
        if (tabs_[c.x]) --count;
    }
}

void TerminalSession::handle_sgr() {
    if (csi_argc_ == 0) {
        reset_attributes();
        return;
    }
    auto &cursor = screen_.cursor;
    auto group_end = [&](int start) {
        int end = start + 1;
        while (end < csi_argc_ && csi_sub_[end]) ++end;
        return end;
    };
    for (int next = 0; next < csi_argc_;) {
        const int i = next;
        next = group_end(i);
        const int count = next - i;
        const int code = std::max(0, csi_args_[i]);
        if (code == 38 || code == 48 || code == 58) {
            // An unknown semicolon mode has no safe payload boundary.
            if (count == 1 && (next == csi_argc_ || group_end(next) != next + 1)) return;
            const int mode = csi_args_[i + 1];
            if (mode != 2 && mode != 5) {
                if (count == 1) return;
                continue;
            }
            const int components = mode == 2 ? 3 : 1;
            int first = i + 2;
            if (count > 1) {
                // RGB may include an omitted or default color-space identifier.
                if (mode == 2 && count == 6 && csi_args_[first] <= 0) ++first;
            } else {
                // Consume all component groups before validating any of them.
                next = first;
                for (int n = 0; n < components; ++n) {
                    if (next == csi_argc_) return;
                    next = group_end(next);
                }
            }
            if (next - first != components) continue;
            if (!std::all_of(csi_args_ + first, csi_args_ + next,
                             [](int v) { return v >= 0 && v <= 255; })) continue;
            const int *v = csi_args_ + first;
            uint32_t color = mode == 5 ? INDEXED_COLOR_BASE + v[0]
                                      : 0xFF000000u | (v[0] << 16) | (v[1] << 8) | v[2];
            if (code == 38) cursor.fg = color;
            else if (code == 48) cursor.bg = color;
            else cursor.underline.color = color;
            continue;
        }
        if (count > 1) {
            if (code == 4 && count == 2) {
                int style = csi_args_[i + 1];
                if (style >= 0 && style <= static_cast<int>(UnderlineStyle::Dashed))
                    cursor.underline.style = static_cast<UnderlineStyle>(style);
            }
            continue;
        }
        if (code == 0) reset_attributes();
        else if (code == 1) screen_.cursor.attrs |= AttrBold;
        else if (code == 2) screen_.cursor.attrs |= AttrDim;
        else if (code == 3) screen_.cursor.attrs |= AttrItalic;
        else if (code == 4) cursor.underline.style = UnderlineStyle::Single;
        else if (code == 5) screen_.cursor.attrs |= AttrBlink;
        else if (code == 7) screen_.cursor.attrs |= AttrReverse;
        else if (code == 9) screen_.cursor.attrs |= AttrStrike;
        else if (code == 21) cursor.underline.style = UnderlineStyle::Double;
        else if (code == 22) screen_.cursor.attrs &= ~(AttrBold | AttrDim);
        else if (code == 23) screen_.cursor.attrs &= ~AttrItalic;
        else if (code == 24) cursor.underline.style = UnderlineStyle::Off;
        else if (code == 25) screen_.cursor.attrs &= ~AttrBlink;
        else if (code == 27) screen_.cursor.attrs &= ~AttrReverse;
        else if (code == 29) screen_.cursor.attrs &= ~AttrStrike;
        else if (code >= 30 && code <= 37) screen_.cursor.fg = INDEXED_COLOR_BASE + (code - 30);
        else if (code == 39) cursor.fg = DEFAULT_FG_COLOR;
        else if (code >= 40 && code <= 47) screen_.cursor.bg = INDEXED_COLOR_BASE + (code - 40);
        else if (code == 49) cursor.bg = DEFAULT_BG_COLOR;
        else if (code == 59) cursor.underline.color = DEFAULT_FG_COLOR;
        else if (code >= 90 && code <= 97) screen_.cursor.fg = INDEXED_COLOR_BASE + (code - 90 + 8);
        else if (code >= 100 && code <= 107) screen_.cursor.bg = INDEXED_COLOR_BASE + (code - 100 + 8);
    }
}

void TerminalSession::handle_csi(char final_char) {
    if (final_char != 'm' || csi_prefix_ || csi_intermediate_) {
        for (int i = 0; i < csi_argc_; ++i) {
            if (csi_sub_[i]) return;
            if (csi_args_[i] < 0) csi_args_[i] = 0;
        }
    }
    if (csi_prefix_ == '>') { // XTMODKEYS and the older disable control
        if (final_char == 'm' && !csi_argc_) set_input_mode(modify_other_keys_, 0);
        if (csi_args_[0] != 4) return;
        if (csi_argc_ == 1 && (final_char == 'm' || final_char == 'n'))
            set_input_mode(modify_other_keys_, 0);
        else if (final_char == 'm' && csi_argc_ == 2 && csi_args_[1] <= 2)
            set_input_mode(modify_other_keys_, csi_args_[1]);
        return;
    }
    if (csi_intermediate_ == '!') {
        if (final_char == 'p' && !csi_argc_) { // DECSTR
            set_input_mode(modify_other_keys_, 0);
            set_input_mode(alt_scroll_, false);
            set_input_mode(app_cursor_, false);
        }
        return;
    }
    int arg1 = (csi_argc_ > 0 && csi_args_[0] > 0) ? csi_args_[0] : 1;
    int arg2 = (csi_argc_ > 1 && csi_args_[1] > 0) ? csi_args_[1] : 1;

    auto &c = screen_.cursor;
    if (csi_prefix_ == '?') {
        if (csi_intermediate_ == '$') {
            if (final_char != 'p' || csi_argc_ != 1) return;
            // DECRQM reports live modes even while DEC 2026 holds a frame.
            int mode = csi_args_[0];
            int status = 0;
            switch (mode) {
            case 1: status = app_cursor_ ? 1 : 2; break;
            case 6: status = c.origin ? 1 : 2; break;
            case 7: status = c.auto_wrap ? 1 : 2; break;
            case 12: status = live_blink() ? 1 : 2; break;
            case 25: status = screen_.appearance.visible ? 1 : 2; break;
            case 47: case 1047: case 1049: status = alt_screen_ ? 1 : 2; break;
            case 66: status = app_keypad_ ? 1 : 2; break;
            case 1000: case 1002: case 1003: status = mouse_tracking_ == mode ? 1 : 2; break;
            case 1004: status = focus_reporting_ ? 1 : 2; break;
            case 1006: status = sgr_mouse_ ? 1 : 2; break;
            case 1007: status = alt_scroll_ ? 1 : 2; break;
            case 2004: status = bracketed_paste_ ? 1 : 2; break;
            case 2026: expire_update(); status = frame_ ? 1 : 2; break;
            }
            enqueue_input("\033[?" + std::to_string(mode) + ";" + std::to_string(status) + "$y", false, true);
            return;
        }
        if (final_char == 'm' && csi_argc_ == 1 && csi_args_[0] == 4) {
            // XTQMODKEYS: the application can replay this reply to restore the level.
            enqueue_input("\033[>4;" + std::to_string(modify_other_keys_) + "m", false, true);
            return;
        }
        if (final_char != 'h' && final_char != 'l') return;
        bool enable = final_char == 'h';
        for (int i = 0; i < csi_argc_; ++i) {
            int mode = csi_args_[i];
            switch (mode) {
            case 1: set_input_mode(app_cursor_, enable); break;
            case 6: c.origin = enable; home(); break;
            case 7: c.auto_wrap = enable; c.wrap_pending = false; screen_.cluster = ClusterState::Closed; break;
            case 12: screen_.appearance.blink = enable; break;
            case 25: screen_.appearance.visible = enable; break;
            case 66: set_input_mode(app_keypad_, enable); break;
            case 47: case 1047: case 1049: set_alt_screen(mode, enable); break;
            case 1048:
                if (enable) screen_.saved = c;
                else restore_cursor();
                break;
            case 1000: case 1002: case 1003:
                if (enable || mouse_tracking_ == mode) set_input_mode(mouse_tracking_, enable ? mode : 0);
                break;
            case 1004: focus_reporting_ = enable; break;
            case 1006: set_input_mode(sgr_mouse_, enable); break;
            case 1007: set_input_mode(alt_scroll_, enable); break;
            case 2004: set_input_mode(bracketed_paste_, enable); break;
            case 2026:
                if (enable) begin_update();
                else end_update();
                break;
            }
        }
        return;
    }
    if (csi_intermediate_ == ' ') {
        if (final_char != 'q' || csi_argc_ > 1) return;
        int style = csi_args_[0];
        auto &appearance = screen_.appearance;
        if (!style) {
            appearance.shape.reset();
            appearance.blink.reset();
        } else if (style <= 6) {
            appearance.shape = style <= 2 ? CursorShape::Block :
                               style <= 4 ? CursorShape::Underline : CursorShape::Beam;
            appearance.blink = (style % 2) != 0;
        }
        return;
    }

    int origin = c.origin ? screen_.top : 0;
    int limit = c.origin ? screen_.bottom : rows_ - 1;
    if (std::string_view("ABCDEFGH`adefIJKLMPSTXZ@").find(final_char) != std::string_view::npos) {
        screen_.cluster = ClusterState::Closed;
        c.wrap_pending = false;
        c.reflow_delta = 0;
    }
    switch (final_char) {
    case 'b': // REP repeats the decoded graphic, including ACS and UTF-8.
        if (screen_.last_graphic.printed)
            for (int i = 0; i < std::min(arg1, cols_ * rows_); ++i) put_graphic(screen_.last_graphic);
        break;
    case 'A': case 'F':
        if (final_char == 'F') c.x = 0;
        c.y = std::max(c.y >= screen_.top ? screen_.top : 0, c.y - arg1);
        break;
    case 'B': case 'e': case 'E':
        if (final_char == 'E') c.x = 0;
        c.y = std::min(c.y <= screen_.bottom ? screen_.bottom : rows_ - 1, c.y + arg1);
        break;
    case 'C': case 'a': c.x = std::min(cols_ - 1, c.x + arg1); break;
    case 'D': c.x = std::max(0, c.x - arg1); break;
    case 'G': case '`': c.x = std::min(arg1 - 1, cols_ - 1); break;
    case 'd': case 'H': case 'f':
        c.y = std::min(origin + arg1 - 1, limit);
        if (final_char != 'd') c.x = std::min(arg2 - 1, cols_ - 1);
        break;
    case 'I': case 'Z': tabulate(arg1, final_char == 'Z'); break;
    case 'g':
        if (!csi_args_[0]) tabs_[c.x] = false;
        else if (csi_args_[0] == 3) std::fill(std::begin(tabs_), std::end(tabs_), false);
        break;
    case 'h': case 'l':
        for (int i = 0; i < csi_argc_; ++i)
            if (csi_args_[i] == 4) insert_mode_ = final_char == 'h';
        break;
    case 'J': {
        int mode = csi_argc_ == 0 ? 0 : csi_args_[0];
        if ((mode == 0 && !c.x && !c.y) || (mode == 1 && c.x == cols_ - 1 && c.y == rows_ - 1)) {
            clear_all(false);
        } else if (mode == 0) {
            clear_line(screen_.cursor.y, screen_.cursor.x, cols_, false);
            for (int r = screen_.cursor.y + 1; r < rows_; ++r) clear_line(r, 0, cols_, false);
        } else if (mode == 1) {
            for (int r = 0; r < screen_.cursor.y; ++r) clear_line(r, 0, cols_, false);
            clear_line(screen_.cursor.y, 0, screen_.cursor.x + 1, false);
        } else if (mode == 2) {
            auto &commands = screen_.commands;
            const int first = screen_.command_origin + scrollback_count();
            while (!commands.empty()) {
                const auto &cmd = commands.back();
                if (cmd.count == 4 && !(TermCoord{first, 0} < cmd.points[3])) break;
                commands.pop_back();
            }
            clear_all(false);
        } else if (mode == 3 && !alt_screen_) {
            trim_history(0);
        }
        break;
    }
    case 'K': {
        int mode = csi_argc_ == 0 ? 0 : csi_args_[0];
        if (mode == 0) clear_line(screen_.cursor.y, screen_.cursor.x, cols_, false);
        else if (mode == 1) clear_line(screen_.cursor.y, 0, screen_.cursor.x + 1, false);
        else if (mode == 2) clear_line(screen_.cursor.y, 0, cols_, false);
        break;
    }
    case 'L': insert_lines(arg1); break;
    case 'M': delete_lines(arg1); break;
    case '@': insert_chars(arg1); break;
    case 'P': delete_chars(arg1); break;
    case 'X': erase_chars(arg1); break;
    case 'S': scroll_up(arg1); break;
    case 'T': scroll_down(arg1); break;
    case 'r': {
        int bottom = csi_args_[1] ? std::min(rows_, arg2) : rows_;
        if (arg1 < bottom) {
            screen_.top = arg1 - 1;
            screen_.bottom = bottom - 1;
            home();
        }
        break;
    }
    case 'm': handle_sgr(); break;
    case 's': if (!csi_argc_) screen_.saved = c; break;
    case 'u': if (!csi_argc_) restore_cursor(); break;
    case 'n':
        if (arg1 == 6) {
            char cpr[32];
            int len = snprintf(cpr, sizeof(cpr), "\033[%d;%dR", c.y - origin + 1, c.x + 1);
            if (len > 0) enqueue_input(std::string_view(cpr, static_cast<size_t>(len)), false, true);
        } else if (arg1 == 5) {
            enqueue_input("\033[0n", false, true);
        }
        break;
    case 'c':
        enqueue_input("\033[?1;2c", false, true);
        break;
    default:
        break;
    }
}

void TerminalSession::put_codepoint(uint32_t cp) {
    int width = wcwidth(static_cast<wchar_t>(cp));
    auto &s = screen_;
    auto &c = s.cursor;
    const bool modifier = cp >= 0x1f3fb && cp <= 0x1f3ff;
    const bool extend = !width || cp == 0x200d || (cp >= 0xe0020 && cp <= 0xe007f) ||
        (cp >= 0x300 && SzpontUI::Utf8::unicode_class(SzpontUI::Utf8::encode(cp), 0) ==
                        SzpontUI::Utf8::WordClass::Mark);
    const bool pair = regional(cp) && regional(s.last_graphic.codepoint) && !s.last_graphic.suffix;
    const bool joined = s.cluster == ClusterState::AfterJoiner && pictograph(cp);
    const bool toned = modifier && pictograph(s.last_graphic.codepoint);
    if (s.cluster != ClusterState::Closed && (extend || pair || joined || toned)) {
        // Resolve from the live cursor rather than retaining a pointer across
        // PTY reads, scrolls, reflow or an alternate-screen round trip.
        int end = c.x + int(c.wrap_pending || s.at_margin);
        int x = end - s.last_graphic.width;
        auto &cells = s.grid[c.y].cells;
        if (x >= 0 && cells[x].printed && cells[x].width == s.last_graphic.width &&
            cells[x].codepoint == s.last_graphic.codepoint && cells[x].suffix == s.last_graphic.suffix) {
            auto &base = cells[x];
            // Continue consuming the cluster after truncation, without ever
            // retaining an unbounded pending string or swallowing the next base.
            s.cluster = cp == 0x200d && pictograph(base.codepoint)
                ? ClusterState::AfterJoiner : ClusterState::Open;
            if (base.suffix && base.suffix->size() >= Cell::max_suffix) return;
            int line = scrollback_count() + c.y;
            s.selection.invalidate({line, x}, {line, end - 1});
            auto suffix = std::make_shared<std::u32string>();
            if (base.suffix) *suffix = *base.suffix;
            suffix->push_back(cp);
            base.suffix = std::move(suffix);
            const bool key = base.codepoint == '#' || base.codepoint == '*' ||
                             (base.codepoint >= '0' && base.codepoint <= '9');
            const bool wide = pair || joined || toned || (key && cp == 0x20e3) ||
                              (cp == 0xfe0f && (key || pictograph(base.codepoint)));
            if (wide && base.width == 1 && (x + 1 < cols_ || c.auto_wrap)) {
                Cell graphic = base;
                graphic.width = 2;
                c.x = x;
                c.wrap_pending = false;
                put_graphic(graphic, true);
            } else {
                s.last_graphic = base;
            }
            return;
        }
    }
    if (!width || cp == 0x200d || (cp >= 0xe0020 && cp <= 0xe007f)) return;
    if (width < 0) { cp = 0xfffd; width = 1; }
    Cell graphic;
    graphic.codepoint = cp;
    graphic.width = static_cast<uint8_t>(width);
    graphic.printed = true;
    put_graphic(graphic);
}

void TerminalSession::put_graphic(Cell graphic, bool widening) {
    auto &c = screen_.cursor;
    c.reflow_delta = 0;
    screen_.cluster = ClusterState::Closed;
    bool pad = !c.wrap_pending && c.x + graphic.width > cols_;
    if (pad && !c.auto_wrap) return;
    if (c.wrap_pending || pad) {
        if (pad) clear_line(c.y, c.x, cols_, false);
        c.x = 0;
        bool advances = c.y == screen_.bottom || c.y < rows_ - 1;
        index_line();
        if (advances && c.y > 0) {
            auto &prev = screen_.grid[c.y - 1];
            prev.wrapped = true;
            prev.padded = pad;
        }
    }
    if (insert_mode_) {
        // In-place growth already inserted the lead column on the first print.
        if (widening && !pad) {
            ++c.x;
            insert_chars(1);
            --c.x;
        } else insert_chars(graphic.width);
    }
    auto &line = screen_.grid[c.y];
    auto &cells = line.cells;
    int absolute = scrollback_count() + c.y;
    int stop = c.x + graphic.width;
    screen_.selection.invalidate({absolute, c.x - int(!cells[c.x].width)},
                                 {absolute, stop - 1 + int(stop < cols_ && !cells[stop].width)});
    Cell blank{' ', c.fg, c.bg};
    split_at(cells, c.x, blank);
    split_at(cells, c.x + graphic.width, blank);
    if (!widening) {
        graphic.fg = c.fg;
        graphic.bg = c.bg;
        graphic.attrs = c.attrs;
        graphic.underline = c.underline;
        graphic.link = screen_.link;
        graphic.directory = graphic.link ? Directory{} : output_directory_;
    }
    cells[c.x] = screen_.last_graphic = graphic;
    if (graphic.width == 2)
        cells[c.x + 1] = {0, graphic.fg, graphic.bg, graphic.attrs, true, 0, graphic.underline, {}, graphic.link, graphic.directory};
    c.x += graphic.width;
    screen_.cluster = ClusterState::Open;
    screen_.at_margin = !c.auto_wrap && c.x == cols_;
    if (c.x == cols_) {
        line.padded = false;
        --c.x;
        c.wrap_pending = c.auto_wrap;
    }
}

void TerminalSession::drop_command_rows(int count) {
    auto &s = alt_screen_ ? inactive_ : screen_;
    s.command_origin += count;
    while (!s.commands.empty() && s.commands.front().points[0].line < s.command_origin)
        s.commands.pop_front();
    if (s.command_origin < (1 << 28)) return;
    for (auto &cmd : s.commands)
        for (int i = 0; i < cmd.count; ++i) cmd.points[i].line -= s.command_origin;
    s.command_origin = 0;
}

void TerminalSession::command_marker(std::string_view marker) {
    auto &s = screen_;
    auto &c = s.cursor;
    if (marker == "L") { // Fresh line, without adding a blank line after normal output.
        if (c.x || c.wrap_pending) {
            c.x = 0;
            index_line();
        }
        return;
    }
    TermCoord here{s.command_origin + scrollback_count() + c.y + c.reflow_delta,
                   c.x + int(c.wrap_pending)};
    auto &commands = s.commands;
    if (marker == "A") {
        // A new prompt cancels incomplete input or a command missing its D.
        while (!commands.empty() && (commands.back().count != 4 || here < commands.back().points[3]))
            commands.pop_back();
        if (commands.size() == 4096) commands.pop_front(); // Bound even zero-length ranges.
        auto &cmd = commands.emplace_back();
        cmd.id = ++s.next_command;
        cmd.points[cmd.count++] = here;
        return;
    }
    if (commands.empty()) return;
    auto &cmd = commands.back();
    if (here < cmd.points[cmd.count - 1]) return;
    if (marker == "B" && cmd.count == 1) cmd.points[cmd.count++] = here;
    else if (marker == "C" && cmd.count == 2) cmd.points[cmd.count++] = here;
    else if (marker.substr(0, 2) == "D;" && (cmd.count == 2 || cmd.count == 3)) {
        int status = osc_number(marker.substr(2));
        if (status < 0 || status > 255) return;
        // Ctrl+C or a parse error can finish input without executing it.
        if (cmd.count == 2) cmd.points[cmd.count++] = here;
        cmd.points[cmd.count++] = here;
        cmd.status = status;
    }
}

const TerminalSession::Command *TerminalSession::selected_command() const {
    if (!screen_.selected_command || alt_screen_ || frame_) return nullptr;
    for (const auto &cmd : screen_.commands)
        if (cmd.id == screen_.selected_command) return &cmd;
    return nullptr;
}

std::optional<int> TerminalSession::navigate_command(bool previous) {
    if (alt_screen_ || frame_) return std::nullopt;
    auto &s = screen_;
    const auto *current = selected_command();
    const Command *target = nullptr;
    int first = visible_first_line() + s.command_origin;
    for (const auto &cmd : s.commands) {
        if (cmd.count != 4) continue;
        if (previous) {
            if (current ? cmd.id >= current->id : s.offset && cmd.points[0].line >= first) break;
            target = &cmd;
        } else if (current ? cmd.id > current->id : s.offset && cmd.points[0].line > first) {
            target = &cmd;
            break;
        }
    }
    if (!target) {
        if (!previous) scroll_to(0);
        return std::nullopt;
    }
    const auto id = target->id;
    const int status = target->status;
    scroll_to(scrollback_count() + s.command_origin - target->points[0].line);
    s.selected_command = id;
    if (on_dirty) on_dirty();
    return status;
}

std::optional<std::string> TerminalSession::command_output() const {
    if (alt_screen_ || frame_) return std::nullopt;
    const Command *cmd = selected_command();
    if (!cmd && screen_.selected_command) return std::nullopt;
    if (!cmd) {
        for (auto it = screen_.commands.rbegin(); it != screen_.commands.rend(); ++it)
            if (it->count == 4) { cmd = &*it; break; }
    }
    if (!cmd) return std::nullopt;
    auto a = cmd->points[2], b = cmd->points[3];
    if (a == b) return std::string{};
    a.line -= screen_.command_origin;
    b.line -= screen_.command_origin;
    --b.col; // -1 includes the previous hard newline, not the next prompt.
    return extract_range({a, b}, SzpontUI::max_text_bytes);
}

void TerminalSession::set_link(std::string_view fields) {
    screen_.link = blocked_link;
    if (oversized_ || fields.find(';') == fields.npos) return;
    auto params = take_field(fields, ';');
    if (fields.empty()) return screen_.link.reset();
    if (params.size() > 256 || fields.size() > 2048 ||
        !link_text(params) || !link_text(fields)) return;
    auto path = local_document(fields, output_directory_);
    std::string_view id;
    while (!params.empty()) {
        auto param = take_field(params, ':');
        if (param.substr(0, 3) != "id=") continue;
        if (!id.empty() || param.size() > 131 || param.size() == 3) return;
        id = param.substr(3);
    }
    // Rows (including frozen frames) own links. Reclaim expired slots without
    // ever retargeting a historic cell when an application reuses an id.
    if (!id.empty()) {
        for (auto it = links_.rbegin(); it != links_.rend(); ++it) {
            auto existing = it->lock();
            if (existing && existing->id == id && existing->address == fields && existing->path == path) {
                screen_.link = std::move(existing);
                return;
            }
        }
    }
    constexpr size_t limit = 1024;
    if (links_.size() == limit) {
        links_.erase(std::remove_if(links_.begin(), links_.end(),
            [](const auto &link) { return link.expired(); }), links_.end());
        if (links_.size() == limit) return;
    }
    screen_.link = std::make_shared<Hyperlink>(Hyperlink{std::string(fields), std::string(id), std::move(path)});
    links_.push_back(screen_.link);
}

void TerminalSession::handle_osc(bool bell) {
    std::string_view fields = string_buf_;
    int command = osc_number(take_field(fields, ';'));
    if (command == 8) return set_link(fields);
    if (command == 7) {
        bool valid = !oversized_ && fields.size() >= 5 && !strncasecmp(fields.data(), "file:", 5);
        return set_output_directory(valid ? local_document(fields, {}) : std::string{});
    }
    if (oversized_) return;
    if (command == 133) {
        if (!alt_screen_) command_marker(fields);
        return;
    }
    if (command == 0 || command == 2) {
        if (!fields.empty() && string_buf_.size() <= 255 && SzpontUI::Utf8::valid(fields)) {
            title_.assign(fields);
            if (on_title_changed) on_title_changed(title_);
        }
        return;
    }
    if (command >= 110 && command <= 112) {
        if (fields.empty()) overrides_[command - 110] = 0;
        return;
    }
    if (command == 104 && fields.empty()) {
        for (int i = 0; i < 256; ++i) palette_[i] = color_256(i);
        return;
    }
    if (fields.empty() || fields.back() == ';') return;

    // Stage changes and reports together: a malformed suffix cancels the whole OSC.
    std::string reports;
    auto report = [&](int code, int index, uint32_t rgb) {
        reports += "\033]" + std::to_string(code) + ";";
        if (index >= 0) reports += std::to_string(index) + ";";
        char spec[24];
        std::snprintf(spec, sizeof(spec), "rgb:%04x/%04x/%04x",
                      ((rgb >> 16) & 255u) * 257, ((rgb >> 8) & 255u) * 257, (rgb & 255u) * 257);
        reports += spec;
        reports += bell ? "\a" : "\033\\";
    };
    if (command == 4 || command == 104) {
        auto colors = palette_;
        while (!fields.empty()) {
            int index = osc_number(take_field(fields, ';'));
            if (index < 0 || index > 255) return;
            if (command == 104) {
                colors[index] = color_256(index);
                continue;
            }
            auto spec = take_field(fields, ';');
            if (spec == "?") report(4, index, colors[index]);
            else if (!parse_color(spec, colors[index])) return;
        }
        palette_ = colors;
    } else if (command >= 10 && command <= 12) {
        auto colors = overrides_;
        for (int code = command; !fields.empty(); ++code) {
            if (code > 12) return;
            auto spec = take_field(fields, ';');
            if (spec == "?") report(code, -1, dynamic_color(code - 10));
            else if (!parse_color(spec, colors[code - 10])) return;
        }
        overrides_ = colors;
    }
    if (!reports.empty()) enqueue_input(reports, false, true);
}

void TerminalSession::put_byte(uint8_t byte) {
    using State = ParserState;
    auto &c = screen_.cursor;
    if (state_ == State::Normal && byte != 0x1b) c.reflow_delta = 0;
    if (utf8_rem_) {
        if ((byte & 0xc0) == 0x80) {
            utf8_cp_ = (utf8_cp_ << 6) | (byte & 63);
            if (--utf8_rem_ == 0) {
                bool invalid = utf8_cp_ < utf8_min_ || utf8_cp_ > 0x10ffff ||
                               (utf8_cp_ >= 0xd800 && utf8_cp_ <= 0xdfff);
                put_codepoint(invalid ? 0xfffd : utf8_cp_);
            }
            return;
        }
        utf8_rem_ = 0;
        put_codepoint(0xfffd);
    }
    if (byte == 0x18 || byte == 0x1a) { // CAN, SUB
        state_ = State::Normal;
        return;
    }
    if (state_ == State::String || state_ == State::StringEsc) {
        if ((osc_ && state_ == State::String && byte == '\a') || (state_ == State::StringEsc && byte == '\\')) {
            state_ = State::Normal;
            if (osc_) handle_osc(byte == '\a');
            if (dcs_ && !oversized_ && string_buf_ == "$q q") { // DECRQSS for DECSCUSR
                int style = live_shape() == CursorShape::Block ? 1 :
                            live_shape() == CursorShape::Underline ? 3 : 5;
                if (!live_blink()) ++style;
                enqueue_input("\033P1$r" + std::to_string(style) + " q\033\\", false, true);
            }
            return;
        }
        if (osc_ && (byte == '\r' || byte == '\n')) {
            state_ = State::Normal; // Recover an unterminated OSC at the next line.
        } else if (state_ == State::StringEsc) {
            // A new escape sequence cancels an unterminated string.
            state_ = State::Esc;
        } else {
            if (byte == 0x1b) state_ = State::StringEsc;
            else if ((osc_ || dcs_) && !oversized_) {
                if (byte < 32 || byte == 127 || string_buf_.size() >= (osc_ ? 4096u : 4u)) oversized_ = true;
                else {
                    // Drop the old destination even if this OSC 8 is later
                    // cancelled by CAN, a newline or an unrelated escape.
                    if (osc_ && byte == ';' && osc_number(string_buf_) == 8) screen_.link = blocked_link;
                    string_buf_ += static_cast<char>(byte);
                }
            }
            return;
        }
    }
    if (byte < 32 || byte == 127) {
        if (byte == '\r' || byte == '\b' || byte == '\t') screen_.cluster = ClusterState::Closed;
        switch (byte) {
        case 0x1b: state_ = State::Esc; break;
        case '\r': c.x = 0; c.wrap_pending = false; break;
        case '\n': case '\v': case '\f': index_line(); break;
        case '\b': c.x = std::max(0, c.x - 1); c.wrap_pending = false; break;
        case '\t': tabulate(1); break;
        case '\a': if (on_bell) on_bell(); break;
        case 0x0e: case 0x0f: c.shift_out = byte == 0x0e; break;
        }
        return;
    }
    if (state_ == State::Esc) {
        state_ = State::Normal;
        if (byte < 0x30) {
            intermediate_ = byte;
            state_ = State::Intermediate;
            return;
        }
        switch (byte) {
        case '[':
            state_ = State::Csi;
            csi_argc_ = 0;
            csi_args_[0] = csi_args_[1] = 0;
            csi_prefix_ = 0;
            csi_intermediate_ = 0;
            break;
        case ']': case 'P': case 'X': case '^': case '_':
            state_ = State::String;
            osc_ = byte == ']';
            dcs_ = byte == 'P';
            oversized_ = false;
            string_buf_.clear();
            break;
        case '7': screen_.saved = c; break;
        case '8': restore_cursor(); break;
        case 'M': index_line(true); break;
        case 'D': index_line(); break;
        case 'E': c.x = 0; index_line(); break;
        case 'H': tabs_[c.x] = true; break;
        case '=': case '>': set_input_mode(app_keypad_, byte == '='); break;
        case 'c': reset_terminal(true); break;
        }
        return;
    }
    if (state_ == State::Intermediate) {
        if (byte < 0x30) { intermediate_ = 0; return; }
        if ((intermediate_ == '(' || intermediate_ == ')') && (byte == '0' || byte == 'B'))
            c.graphics[intermediate_ == ')'] = byte == '0';
        state_ = State::Normal;
        return;
    }
    if (state_ == State::Csi || state_ == State::IgnoreCsi) {
        if (byte >= 0x40 && byte <= 0x7e) {
            if (state_ == State::Csi) handle_csi(byte);
            state_ = State::Normal;
        } else if (state_ == State::IgnoreCsi) {
            return;
        } else if (csi_intermediate_) {
            state_ = State::IgnoreCsi;
        } else if ((byte == '?' || byte == '>') && !csi_prefix_ && !csi_argc_) {
            csi_prefix_ = byte;
        } else if (((byte == ' ' || byte == '!') && !csi_prefix_) || (byte == '$' && csi_prefix_ == '?')) {
            csi_intermediate_ = byte;
        } else if (byte >= '0' && byte <= '9') {
            if (!csi_argc_) csi_argc_ = 1;
            auto &arg = csi_args_[csi_argc_ - 1];
            int next = std::max(0, arg) * 10 + (byte - '0');
            if (next > 65535) state_ = State::IgnoreCsi;
            else arg = next;
        } else if (byte == ';' || byte == ':') {
            if (!csi_argc_) csi_args_[csi_argc_++] = -1;
            if (csi_argc_ < max_csi_fields) {
                csi_sub_[csi_argc_] = byte == ':';
                csi_args_[csi_argc_++] = -1;
            } else state_ = State::IgnoreCsi;
        } else {
            state_ = State::IgnoreCsi;
        }
        return;
    }
    if (byte < 127) {
        static constexpr char32_t dec[] = U" ◆▒␉␌␍␊°±␤␋┘┐┌└┼⎺⎻─⎼⎽├┤┴┬│≤≥π≠£·";
        static_assert(std::size(dec) == '~' - '_' + 2);
        put_codepoint(c.graphics[c.shift_out] && byte >= '_' ? dec[byte - '_'] : byte);
    } else if (byte >= 0xc2 && byte <= 0xdf) {
        utf8_min_ = 0x80;
        utf8_cp_ = byte & 31;
        utf8_rem_ = 1;
    } else if (byte >= 0xe0 && byte <= 0xef) {
        utf8_min_ = 0x800;
        utf8_cp_ = byte & 15;
        utf8_rem_ = 2;
    } else if (byte >= 0xf0 && byte <= 0xf4) {
        utf8_min_ = 0x10000;
        utf8_cp_ = byte & 7;
        utf8_rem_ = 3;
    } else {
        put_codepoint(0xfffd);
    }
}

std::string TerminalSession::extract_text(TermCoord a, TermCoord b) const {
    return *extract_range({a, b}, SIZE_MAX);
}

TerminalSession::SearchExport TerminalSession::matching_lines(const SearchIndex &index) const {
    SearchExport result;
    if (index.matches.empty()) return result;
    // Capture text and hit locations together on the dispatch thread. No grid
    // coordinates survive into the review, even across reflow or eviction.
    const int end = std::max(last_history_line(), index.matches.back().last.line - index.origin);
    auto hit = index.matches.begin();
    for (int row = 0; row <= end;) {
        auto [first, last] = logical_bounds(row);
        auto &line = result.lines.emplace_back();
        line.text = extract_text(first, last);
        while (hit != index.matches.end() && hit->first.line - index.origin <= last.line) {
            ++line.hits;
            ++hit;
        }
        row = last.line + 1;
    }
    result.regroup(0, 0);
    return result;
}

void TerminalSession::SearchExport::regroup(size_t preceding, size_t following) {
    std::vector<Group> merged;
    size_t previous = 0;
    for (size_t i = 0; i < lines.size(); ++i) {
        if (!lines[i].hits) continue;
        while (previous < groups.size() && groups[previous].last < i) ++previous;
        bool selected = groups.empty() || groups[previous].selected;
        size_t first = i - std::min(i, preceding);
        size_t last = i + std::min(lines.size() - 1 - i, following);
        if (merged.empty() || first > merged.back().last) {
            merged.push_back({first, last, lines[i].hits, selected});
        } else {
            auto &group = merged.back();
            group.last = last;
            group.hits += lines[i].hits;
            // A mixed group needs explicit approval before including skipped hits.
            group.selected &= selected;
        }
    }
    groups.swap(merged);
    before = preceding;
    after = following;
}

std::optional<std::string> TerminalSession::SearchExport::selected_text() const {
    std::string out;
    bool separator = false;
    for (const auto &group : groups) {
        if (!group.selected) continue;
        for (size_t i = group.first; i <= group.last; ++i) {
            if (lines[i].text.size() + separator > SzpontUI::max_text_bytes - out.size()) return std::nullopt;
            if (separator) out += '\n';
            out += lines[i].text;
            separator = true;
        }
    }
    return out;
}

std::optional<std::string> TerminalSession::export_snapshot(ExportRange range, std::string_view query,
        bool case_sensitive, bool whole_words, bool regex) const {
    if (range == ExportRange::MatchingLines) {
        if (frame_) return std::nullopt;
        if (query.empty()) return std::string{};
        SearchIndex index(query, case_sensitive, whole_words, regex);
        while (!scan(index, total_lines())) {}
        if (!index.error.empty()) return std::nullopt;
        return matching_lines(index).selected_text();
    }
    if (range == ExportRange::Selection) {
        const auto &sel = screen_.selection;
        if (!sel.active) return std::string{};
        return extract_range(sel, SzpontUI::max_text_bytes);
    }
    return extract_range({{0, 0}, {last_history_line(), cols_ - 1}}, SzpontUI::max_text_bytes);
}

int TerminalSession::last_history_line() const {
    // Keep real line breaks up to the cursor but omit unused grid rows.
    // line_at and scrollback_count both address only the active screen.
    int last = total_lines() - 1;
    while (last > scrollback_count() + screen_.cursor.y) {
        const auto &cells = line_at(last).cells;
        if (std::any_of(cells.begin(), cells.end(), [](const Cell &c) { return c.printed; })) break;
        --last;
    }
    return last;
}

std::optional<std::string> TerminalSession::extract_range(const Selection &range, size_t limit, bool trim) const {
    auto [first, last] = std::minmax(range.anchor.line, range.end.line);
    std::string out;
    for (int line = first; line <= last; ++line) {
        const auto *row = row_at(line);
        if (!row) continue;
        auto [start, stop] = range.columns(line, *row);
        const auto &source = line_at(line);
        // A rectangle retains blank columns, including the soft-wrap gap.
        if (!range.rectangular) {
            if (source.wrapped && source.padded) stop = std::min(stop, cols_ - 1);
            if (trim && (!source.wrapped || line == last))
                while (stop > start && !(*row)[stop - 1].printed) --stop;
        }
        for (int c = start; c < stop; ++c) {
            const auto &cell = (*row)[c];
            if (!cell.width) continue;
            if (!cell.suffix && cell.codepoint < 128) out += static_cast<char>(cell.codepoint);
            else out += cell.utf8();
        }
        if ((range.rectangular || !source.wrapped) && line < last) out += '\n';
        if (out.size() > limit) return std::nullopt;
    }
    return out;
}

TermCoord TerminalSession::graphic_at(TermCoord p) const {
    p.line = std::clamp(p.line, 0, total_lines() - 1);
    const auto &row = line_at(p.line);
    p.col = std::clamp(p.col, 0, cols_ - 1 - int(row.wrapped && row.padded));
    if (p.col && !row.cells[p.col].width) --p.col;
    return p;
}

TermCoord TerminalSession::step_graphic(TermCoord p, int direction, bool cross_break) const {
    const auto &row = line_at(p.line);
    if (direction < 0) {
        if (p.col) return graphic_at({p.line, p.col - 1});
        if (p.line && (cross_break || line_at(p.line - 1).wrapped))
            return graphic_at({p.line - 1, cols_ - 1});
    } else {
        int next = p.col + row.cells[p.col].width;
        if (next < cols_ - int(row.wrapped && row.padded)) return {p.line, next};
        if (p.line + 1 < total_lines() && (cross_break || row.wrapped)) return {p.line + 1, 0};
    }
    return p;
}

Link TerminalSession::path_at(TermCoord point) {
    if (frame_ || alt_screen_) return {};
    point = graphic_at(point);
    auto now = std::chrono::steady_clock::now();
    if (point != path_point_ || path_revision_ != text_revision_ || now >= path_expiry_) {
        path_point_ = point;
        path_revision_ = text_revision_;
        path_expiry_ = now + std::chrono::milliseconds(500);
        cached_path_ = infer_path(point);
    }
    return cached_path_;
}

namespace {
// Parse only terminal decimal fields, using the same bounds as xdg-open.
bool diagnostic_position(std::string_view &name, size_t &line, size_t &column) {
    auto pop = [&](size_t &value) {
        auto colon = name.rfind(':');
        if (colon == name.npos || !colon) return false;
        auto end = name.data() + name.size();
        auto result = std::from_chars(name.data() + colon + 1, end, value);
        if (result.ec != std::errc{} || result.ptr != end || !value || value > LONG_MAX) return false;
        name = name.substr(0, colon);
        return true;
    };
    if (!pop(line)) return false;
    column = 1;
    auto colon = name.rfind(':');
    if (colon != name.npos && name.find_first_not_of("0123456789", colon + 1) == name.npos) {
        column = line;
        if (!pop(line)) return false;
    }
    return true;
}

Link snapshot_document(std::shared_ptr<Hyperlink> match) {
    if (!match) return {};
    char canonical[PATH_MAX];
    struct stat st{};
    if (!realpath(match->path.c_str(), canonical) || stat(canonical, &st) || !S_ISREG(st.st_mode)) return {};
    std::string parent(canonical);
    parent.resize(std::max<size_t>(1, parent.rfind('/')));
    if (szpont_lversion(parent.c_str(), &match->parent) || szpont_lversion(canonical, &match->version) ||
        !match->version.filesystem || !match->parent.filesystem) return {};
    return match;
}
} // namespace

// A diagnostic is anchored at the start of a logical line. In particular,
// grep's match after the separator is not another part of the filename.
// Keep offsets in bytes until mapping them back to terminal graphics.
std::vector<Hyperlink> TerminalSession::scan_documents(DocumentScan &s, int budget) const {
    std::vector<Hyperlink> result;
    const int removed = int(dropped_rows_ - s.dropped);
    auto parse = [&] {
        std::string_view text(s.text);
        size_t begin = text.find_first_not_of(' ');
        if (begin == text.npos || s.truncated) return;
        size_t end = text.find_last_not_of(' ') + 1;
        for (std::string_view prefix : {"In file included from ", "from ", "--> "}) {
            if (text.substr(begin, prefix.size()) == prefix) {
                begin += prefix.size();
                break;
            }
        }
        if (begin >= end) return;
        if ((text[begin] == '"' || text[begin] == '\'') && text[end - 1] == text[begin] &&
            text.find(':', begin) < end - 1 && text.find(text[begin], begin + 1) == end - 1) {
            ++begin;
            --end;
        }
        size_t line = 0, column = 0;
        auto colon = text.find(':', begin);
        auto name = text.substr(begin, end - begin);
        if (colon < end) {
            auto digits = [&](size_t start) {
                return std::min(end, text.find_first_not_of("0123456789", start));
            };
            size_t stop = digits(colon + 1);
            if (stop == colon + 1) return;
            if (stop < end && text[stop] == ':') {
                auto next = digits(stop + 1);
                if (next > stop + 1 && (next == end || text[next] == ':' || text[next] == ' ')) stop = next;
            }
            if (stop < end && text[stop] != ':' && text[stop] != ' ' && text[stop] != ',') return;
            name = text.substr(begin, stop - begin);
            if (!diagnostic_position(name, line, column)) return;
            end = stop;
        }
        if (name.empty()) return;
        if (name.front() == '"' || name.front() == '\'') {
            if (name.size() <= 2 || name.back() != name.front()) return;
            name = name.substr(1, name.size() - 2);
        } else if (!line && name.front() != '/' && name.substr(0, 2) != "./" &&
                   name.substr(0, 3) != "../" && (name.find('.') == name.npos ||
                   (!s.range.active && name.find(' ') < name.find('/')))) return;
        auto first = s.positions[begin], last = s.positions[end - 1];
        if (first.line < removed || name.find("�") != name.npos) return;
        Directory base;
        for (size_t i = begin; i < end; ++i) {
            auto p = s.positions[i];
            const auto &cell = line_at(p.line - removed).cells[p.col];
            if (cell.link || !cell.printed) return;
            if (i == begin) base = cell.directory;
            else if (cell.directory != base) base.reset();
        }
        // An empty path denotes a validated relative name awaiting an
        // explicit base. Never use the current cwd to fill this gap.
        auto path = absolute_path(name, base, true);
        if (path.empty() && (base || name.front() == '/' ||
            absolute_path(name, std::make_shared<const std::string>("/"), true).empty())) return;
        result.push_back({std::string(name), {}, std::move(path), first, last, line, column});
    };
    if (s.next < removed) {
        s.next = removed;
        s.truncated = true;
    }
    while (s.next < s.stop && s.next - removed < total_lines() && budget > 0) {
        const auto &row = line_at(s.next - removed);
        auto [left, right] = s.range.columns(s.next, row.cells);
        right = std::min(right, row.extent());
        budget -= cols_;
        for (int col = left; col < right; ++col) {
            const auto &cell = row.cells[col];
            if (!cell.width) continue;
            TermCoord point{s.next, col};
            if (cell.link && cell.link != s.explicit_link && !cell.link->path.empty()) {
                auto &link = result.emplace_back(*cell.link);
                link.first = link.last = point;
            }
            s.explicit_link = cell.link;
            if (s.text.size() >= 4096) continue; // Only the diagnostic prefix is relevant.
            if (!cell.suffix && cell.codepoint < 128) s.text += char(cell.codepoint);
            else s.text += cell.utf8();
            s.positions.resize(s.text.size(), point);
        }
        ++s.next;
        if (!row.wrapped || s.range.rectangular || s.next == s.stop) {
            if (s.text.size() < 4096 || s.text.find(':') != s.text.npos) parse();
            s.text.clear();
            s.positions.clear();
            s.explicit_link.reset();
            s.truncated = false;
        }
    }
    return result;
}

Link TerminalSession::infer_path(TermCoord point) const {
    // The traditional token probe needs whitespace after a location. Use
    // the same anchored parser as the review for grep's file:line:match and
    // quoted compiler paths. Bound the walk even on an endless soft wrap.
    int first = point.line;
    while (first && line_at(first - 1).wrapped && (point.line - first)*cols_ < 4096) --first;
    if (!first || !line_at(first - 1).wrapped) {
        int last = first;
        while (last + 1 < total_lines() && line_at(last).wrapped && (last - first)*cols_ < 4096) ++last;
        DocumentScan scan;
        scan.range = {{first, 0}, {last, cols_ - 1}};
        scan.next = first;
        scan.stop = last + 1;
        scan.dropped = dropped_rows_;
        for (auto &link : scan_documents(scan, INT_MAX)) {
            if (!link.line || point < link.first || link.last < point) continue;
            if (link.path.empty()) return {};
            auto suffix = extract_range({link.first, link.last}, 4096);
            if (!suffix) return {};
            struct stat st{};
            auto literal = absolute_path(*suffix, line_at(link.first.line).cells[link.first.col].directory, true);
            if (!literal.empty() && (!lstat(literal.c_str(), &st) || errno != ENOENT)) break;
            link.address = link.path + suffix->substr(suffix->find(':'));
            return snapshot_document(std::make_shared<Hyperlink>(std::move(link)));
        }
    }
    auto cell = [&](TermCoord p) -> const Cell & { return line_at(p.line).cells[p.col]; };
    const auto &base = cell(point).directory;
    auto eligible = [&](TermCoord p) {
        const auto &c = cell(p);
        return c.printed && !c.link && c.directory == base && c.codepoint != 0xfffd &&
               c.codepoint != '"' && c.codepoint != '\'' && c.codepoint != '<' && c.codepoint != '>';
    };
    if (!eligible(point)) return {};

    // Walk graphics rather than bytes: skip wide-cell padding and never cross a
    // hard newline, an explicit link or a change of working directory.
    constexpr size_t limit = 2048;
    TermCoord start = point;
    for (size_t n = 0;; ++n) {
        auto prev = step_graphic(start, -1, false);
        if (prev == start || !eligible(prev)) break;
        if (n >= limit) return {};
        start = prev;
    }
    std::string text;
    std::vector<TermCoord> positions;
    size_t hit = 0;
    for (auto p = start;;) {
        if (p == point) hit = text.size();
        text += cell(p).utf8();
        if (text.size() > limit) return {};
        positions.resize(text.size(), p);
        auto next = step_graphic(p, 1, false);
        if (next == p || !eligible(next)) break;
        p = next;
    }
    auto left = step_graphic(start, -1, false);
    auto right = step_graphic(positions.back(), 1, false);
    auto quote = cell(left).codepoint;
    bool quoted = (quote == '"' || quote == '\'') && cell(right).codepoint == quote;

    // Spaces may separate fields or belong to the filename. Only accept a
    // unique regular file under the pointer. Bound filesystem probes even on
    // hostile output, failing closed rather than picking the first match.
    std::shared_ptr<Hyperlink> match;
    int budget = 32;
    for (size_t a = 0; a <= hit; ++a) {
        if (a && (quoted || text[a - 1] != ' ')) continue;
        if (!quoted && text[a] == ' ') continue;
        for (size_t b = text.size(); b > hit; --b) {
            if (b < text.size() && (quoted || text[b] != ' ')) continue;
            if (!quoted && text[b - 1] == ' ') continue;
            if (!budget--) return {};
            auto name = std::string_view(text).substr(a, b - a);
            auto path = absolute_path(name, base, true);
            if (path.empty()) continue;
            struct stat st{};
            size_t line = 0, column = 0;
            // lstat keeps even dangling literal symlinks from being treated
            // as positions. Try the compiler's message separator separately.
            int result = lstat(path.c_str(), &st);
            if (result && errno == ENOENT && name.back() == ':' && name.size() > 1) {
                name.remove_suffix(1);
                path.pop_back();
                result = lstat(path.c_str(), &st);
            }
            std::string address;
            if (result) {
                if (errno != ENOENT || !diagnostic_position(name, line, column)) continue;
                address = std::move(path);
                path = absolute_path(name, base, true);
                if (path.empty() || stat(path.c_str(), &st)) continue;
            } else if (S_ISLNK(st.st_mode) && stat(path.c_str(), &st)) continue;
            if (!S_ISREG(st.st_mode)) continue;
            if (match) return {};
            if (!line) address = path;
            match = std::make_shared<Hyperlink>(Hyperlink{std::move(address), {}, std::move(path),
                                                         positions[a], positions[b - 1], line, column});
        }
    }
    return snapshot_document(std::move(match));
}

std::pair<TermCoord, TermCoord> TerminalSession::logical_bounds(int line) const {
    int first = line, last = line;
    while (first && line_at(first - 1).wrapped) --first;
    while (last + 1 < total_lines() && line_at(last).wrapped) ++last;
    return {{first, 0}, {last, cols_ - 1}};
}

std::pair<TermCoord, TermCoord> TerminalSession::unit_at(TermCoord p, int clicks) const {
    p = graphic_at(p);
    if (clicks == 2) return word_bounds_at(p.line, p.col);
    if (clicks == 3) return logical_bounds(p.line);
    return {p, {p.line, p.col + line_at(p.line).cells[p.col].width - 1}};
}

std::pair<TermCoord, TermCoord> TerminalSession::word_bounds_at(int abs_line, int col) const {
    auto start = graphic_at({abs_line, col});
    auto word = [&](TermCoord p) { return is_word_char(line_at(p.line).cells[p.col].codepoint); };
    bool target = word(start);
    auto edge = [&](int direction) {
        auto p = start;
        for (;;) {
            auto next = step_graphic(p, direction, false);
            if (next == p || word(next) != target) return p;
            p = next;
        }
    };
    return {edge(-1), unit_at(edge(1), 1).second};
}

std::pair<int, int> SearchMatch::columns(int line, int extent) const {
    if (line < first.line || line > last.line) return {};
    return {line == first.line ? std::min(first.col, extent) : 0,
            line == last.line ? std::min(last.col + 1, extent) : extent};
}

// Compare Polish letters in decomposed form on both sides. The boundaries
// passed to emit still belong to the original terminal graphic.
template<class Emit>
static void search_units(uint32_t cp, bool exact, Emit emit) {
    if (cp < 128) {
        emit(!exact && cp >= 'A' && cp <= 'Z' ? cp + 32 : cp, true, true);
        return;
    }
    auto decompose = [&](uint32_t upper, char base, char32_t mark) {
        emit(exact && cp == upper ? base - ('a' - 'A') : base, true, false);
        emit(mark, false, true);
    };
    switch (cp) {
    case U'Ą': case U'ą': decompose(U'Ą', 'a', 0x328); break;
    case U'Ć': case U'ć': decompose(U'Ć', 'c', 0x301); break;
    case U'Ę': case U'ę': decompose(U'Ę', 'e', 0x328); break;
    case U'Ł': case U'ł': emit(exact ? cp : U'ł', true, true); break;
    case U'Ń': case U'ń': decompose(U'Ń', 'n', 0x301); break;
    case U'Ó': case U'ó': decompose(U'Ó', 'o', 0x301); break;
    case U'Ś': case U'ś': decompose(U'Ś', 's', 0x301); break;
    case U'Ź': case U'ź': decompose(U'Ź', 'z', 0x301); break;
    case U'Ż': case U'ż': decompose(U'Ż', 'z', 0x307); break;
    case 0x341: emit(0x301, true, true); break;
    default: emit(exact ? cp : towlower(cp), true, true); break;
    }
}

// Keep a Polish letter a single regex atom (including in ranges and before
// quantifiers), even when the input method supplied a combining accent.
static uint32_t compose_polish(uint32_t base, uint32_t mark) {
    if (mark == 0x341) mark = 0x301;
    constexpr std::u32string_view bases = U"acenoszz";
    constexpr std::u32string_view letters = U"ąćęńóśźż";
    constexpr std::u32string_view marks = U"\u0328\u0301\u0328\u0301\u0301\u0301\u0301\u0307";
    for (size_t i = 0; i < letters.size(); ++i)
        if (mark == marks[i] && towlower(base) == bases[i])
            return base == bases[i] ? letters[i] : towupper(letters[i]);
    return 0;
}

struct TerminalSession::SearchIndex::Regex {
    regex_t program{};
    ~Regex() { regfree(&program); }
    std::string message(int code) const {
        char buf[128];
        regerror(code, &program, buf, sizeof(buf));
        return buf;
    }

    struct Graphic { size_t byte; TermCoord pos; };
    std::vector<Graphic> graphics;
    std::string text;
    std::deque<int> wraps;
    uint64_t revision{};
    int next_line{};
    size_t offset{};
    bool ready{};
    bool mutable_tail{};

    void clear_line() {
        graphics.clear();
        text.clear();
        offset = 0;
        ready = false;
    }
    void append(const Cell &cell, TermCoord pos) {
        graphics.push_back({text.size(), pos});
        uint32_t cp = cell.codepoint;
        size_t i = 0;
        if (cell.suffix && !cell.suffix->empty()) {
            if (auto composed = compose_polish(cp, cell.suffix->front())) {
                cp = composed;
                ++i;
            }
        }
        if (cp < 128) text += char(cp);
        else text += SzpontUI::Utf8::encode(cp);
        if (cell.suffix)
            for (; i < cell.suffix->size(); ++i) text += SzpontUI::Utf8::encode((*cell.suffix)[i]);
    }
};

TerminalSession::SearchIndex::SearchIndex(std::string_view query, bool exact, bool words, bool use_regex)
    : case_sensitive(exact), whole_words(words) {
    if (query.empty() || !SzpontUI::Utf8::valid(query)) return;
    if (use_regex) {
        if (query.find('\0') != std::string_view::npos) {
            error = "NUL in regular expression";
            return;
        }
        std::string expression;
        for (size_t i = 0; i < query.size();) {
            auto cp = SzpontUI::StringUtils::decode_utf8(query, i);
            if (i < query.size() && (unsigned char)query[i] >= 128) {
                size_t next = i;
                if (auto composed = compose_polish(cp, SzpontUI::StringUtils::decode_utf8(query, next))) {
                    cp = composed;
                    i = next;
                }
            }
            expression += SzpontUI::Utf8::encode(cp);
        }
        regex = std::make_shared<Regex>();
        int rc = regcomp(&regex->program, expression.c_str(), REG_EXTENDED | (exact ? 0 : REG_ICASE));
        if (rc) error = regex->message(rc);
        return;
    }
    for (size_t i = 0; i < query.size();)
        search_units(SzpontUI::StringUtils::decode_utf8(query, i), case_sensitive,
                     [&](char32_t cp, bool, bool) { pattern += cp; });
    history.starts.resize(pattern.size());
    failure.resize(pattern.size());
    for (size_t i = 1, j = 0; i < pattern.size(); ++i) {
        while (j && pattern[i] != pattern[j]) j = failure[j - 1];
        if (pattern[i] == pattern[j]) ++j;
        failure[i] = j;
    }
}

bool TerminalSession::scan(SearchIndex &idx, int budget) const {
    if (!idx.error.empty()) return true;
    if (idx.regex) return scan_regex(idx, budget);
    const auto &pattern = idx.pattern;
    if (pattern.empty()) return true;
    // Keep coordinates relative to the original history head so eviction
    // removes a deque prefix without rewriting the surviving hits.
    const int stable = std::max(0, scrollback_count() - 1); // break_before can edit the last row
    const auto removed = dropped_rows_ - idx.dropped;
    idx.matches.resize(idx.history_matches);
    bool realign = false;
    if (removed <= uint64_t(idx.scanned) && int(removed) != idx.origin) {
        idx.origin = int(removed);
        while (!idx.matches.empty() && idx.matches.front().first.line < idx.origin) {
            // Cutting a self-overlapping hit can move subsequent hits.
            realign = idx.matches.front().last.line >= idx.origin && idx.failure.back();
            idx.matches.pop_front();
        }
        // Eviction can turn column zero of a continuation into a word start.
        while (!idx.head_candidates.empty() && idx.head_candidates.front().first.line <= idx.origin) {
            const auto &hit = idx.head_candidates.front();
            if (hit.first.line == idx.origin) {
                if (idx.failure.back()) realign = true;
                else idx.matches.push_front(hit);
            }
            idx.head_candidates.pop_front();
        }
        // Discard only the part of the pending prefix that was evicted.
        auto &cursor = idx.history;
        while (cursor.matched && cursor.starts[(cursor.next + pattern.size() - cursor.matched) %
                                               pattern.size()].line < idx.origin)
            cursor.matched = idx.failure[cursor.matched - 1];
    }
    if (idx.epoch != history_epoch_ || removed > uint64_t(idx.scanned) || realign) {
        idx.epoch = history_epoch_;
        idx.dropped = dropped_rows_;
        idx.scanned = idx.origin = 0;
        idx.history.matched = idx.history.next = 0;
        idx.history_matches = 0;
        idx.matches.clear();
        idx.head_candidates.clear();
    } else if (idx.origin > scrollback_limit_) {
        // Rebase surviving hits and the pending prefix together. A full turn
        // of the scrollback buffer need not restart a batched history scan.
        for (auto *hits : {&idx.matches, &idx.head_candidates}) {
            for (auto &hit : *hits) {
                hit.first.line -= idx.origin;
                hit.last.line -= idx.origin;
            }
        }
        for (auto &start : idx.history.starts) start.line -= idx.origin;
        idx.scanned -= idx.origin;
        idx.dropped = dropped_rows_;
        idx.origin = 0;
    }

    auto adjacent_word = [&](TermCoord p, int direction) {
        p.line -= idx.origin;
        auto next = step_graphic(p, direction, false);
        return next != p && is_word_char(line_at(next.line).cells[next.col].codepoint);
    };

    // Streaming KMP: carry only the query-sized ring across soft wraps. A
    // suffix unit cannot start a match, nor may a hit end inside a cluster.
    auto consume = [&](SearchIndex::Cursor &cursor, int line) {
        const auto &row = line_at(line - idx.origin);
        int end = row.extent();
        if (!row.wrapped)
            while (end && !row.cells[end - 1].printed && row.cells[end - 1].codepoint == ' ') --end;
        for (int x = 0; x < end; ++x) {
            const Cell &cell = row.cells[x];
            if (!cell.width) continue;
            const size_t count = cell.suffix ? cell.suffix->size() : 0;
            for (size_t i = 0; i <= count; ++i) {
                search_units(i ? (*cell.suffix)[i - 1] : cell.codepoint, idx.case_sensitive,
                             [&](char32_t cp, bool first, bool last) {
                    cursor.starts[cursor.next] = {line, !i && first ? x : -1};
                    if (++cursor.next == pattern.size()) cursor.next = 0;
                    auto &n = cursor.matched;
                    while (n && cp != pattern[n]) n = idx.failure[n - 1];
                    if (cp == pattern[n]) ++n;
                    if (n != pattern.size()) return;
                    const auto start = cursor.starts[cursor.next];
                    n = idx.failure[n - 1];
                    if (start.col < 0 || !last || i != count) return;
                    const SearchMatch hit{start, {line, x + cell.width - 1}};
                    if (idx.whole_words) {
                        if (adjacent_word({line, x}, 1)) return;
                        if (adjacent_word(start, -1)) {
                            if (!start.col && &cursor == &idx.history) idx.head_candidates.push_back(hit);
                            return;
                        }
                    }
                    idx.matches.push_back(hit);
                    n = 0;
                });
            }
        }
        if (!row.wrapped) cursor.matched = 0;
    };
    const int stop = std::min(idx.origin + stable, idx.scanned + budget);
    while (idx.scanned < stop) consume(idx.history, idx.scanned++);
    idx.history_matches = idx.matches.size();
    if (idx.scanned < idx.origin + stable) return false;
    // Revisit the mutable tail on each PTY dispatch, preserving the prefix
    // state even when a graphic spans the history/grid boundary.
    auto tail = idx.history;
    for (int line = idx.scanned; line < idx.origin + total_lines(); ++line) consume(tail, line);
    return true;
}

bool TerminalSession::scan_regex(SearchIndex &idx, int budget) const {
    auto &r = *idx.regex;
    // Only complete logical lines in immutable history are checkpoints. A
    // change to the grid can affect even the first hit of a greedy expression.
    const auto removed = dropped_rows_ - idx.dropped;
    if (idx.epoch != history_epoch_ || removed > uint64_t(idx.scanned) ||
        removed > uint64_t(scrollback_limit_) ||
        (removed && std::binary_search(r.wraps.begin(), r.wraps.end(), int(removed) - 1))) {
        // Evicting part of a logical line changes ^ and word boundaries.
        idx.epoch = history_epoch_;
        idx.dropped = dropped_rows_;
        idx.scanned = idx.origin = r.next_line = 0;
        idx.history_matches = 0;
        idx.matches.clear();
        r.wraps.clear();
        r.clear_line();
        r.mutable_tail = false;
    } else {
        if (r.revision != text_revision_ && r.mutable_tail) {
            idx.matches.resize(idx.history_matches);
            while (!r.wraps.empty() && r.wraps.back() >= idx.scanned) r.wraps.pop_back();
            r.next_line = idx.scanned;
            r.clear_line();
            r.mutable_tail = false;
        }
        idx.origin = int(removed);
        while (!r.wraps.empty() && r.wraps.front() < idx.origin) r.wraps.pop_front();
        while (!idx.matches.empty() && idx.matches.front().first.line < idx.origin) {
            idx.matches.pop_front();
            --idx.history_matches;
        }
    }
    r.revision = text_revision_;
    const int stable = idx.origin + std::max(0, scrollback_count() - 1);
    const int end = idx.origin + total_lines();
    auto cell_at = [&](TermCoord p) -> const Cell & { return line_at(p.line - idx.origin).cells[p.col]; };
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(4);
    bool ran = false;
    auto &g = r.graphics;
    while (r.ready || r.next_line < end) {
        if (budget-- <= 0) return false;
        if (!r.ready) {
            const int line = r.next_line++;
            const auto &row = line_at(line - idx.origin);
            if (line >= stable) r.mutable_tail = true;
            int stop = row.extent();
            if (!row.wrapped)
                while (stop && !row.cells[stop - 1].printed && row.cells[stop - 1].codepoint == ' ') --stop;
            for (int x = 0; x < stop; ++x)
                if (row.cells[x].width) r.append(row.cells[x], {line, x});
            if (row.wrapped && r.next_line < end) {
                if (!r.mutable_tail) r.wraps.push_back(line);
                continue;
            }
            r.ready = true;
        }
        // REG_STARTEND preserves context for anchors and word assertions.
        // Resume dense lines between calls, including runs of empty matches.
        while (r.offset < r.text.size()) {
            if (ran && std::chrono::steady_clock::now() >= deadline) return false;
            ran = true;
            regmatch_t m{regoff_t(r.offset), regoff_t(r.text.size())};
            int rc = regexec(&r.program, r.text.c_str(), 1, &m, REG_STARTEND | (r.offset ? REG_NOTBOL : 0));
            if (rc == REG_NOMATCH) break;
            if (rc) {
                idx.error = r.message(rc);
                idx.matches.clear();
                return true;
            }
            auto boundary = [&](size_t byte) {
                return std::lower_bound(g.begin(), g.end(), byte,
                    [](const auto &graphic, size_t n) { return graphic.byte < n; });
            };
            auto first = boundary(m.rm_so);
            if (first == g.end()) break;
            auto after = boundary(m.rm_eo);
            // Never split a graphic. Rejected matches advance just one
            // graphic so a later, overlapping whole word remains reachable.
            if (first->byte != size_t(m.rm_so) || m.rm_so == m.rm_eo ||
                (after != g.end() && after->byte != size_t(m.rm_eo)) ||
                (idx.whole_words && ((first != g.begin() && is_word_char(cell_at(first[-1].pos).codepoint)) ||
                                     (after != g.end() && is_word_char(cell_at(after->pos).codepoint))))) {
                if (first->byte == size_t(m.rm_so)) ++first;
                if (first == g.end()) break;
                r.offset = first->byte;
                continue;
            }
            auto last = after[-1].pos;
            last.col += cell_at(last).width - 1;
            idx.matches.push_back({first->pos, last});
            r.offset = m.rm_eo;
        }
        r.clear_line();
        if (!r.mutable_tail) {
            idx.scanned = r.next_line;
            idx.history_matches = idx.matches.size();
        }
    }
    return true;
}

std::vector<SearchMatch> TerminalSession::search(std::string_view query, bool case_sensitive,
                                                bool whole_words, bool regex) const {
    SearchIndex index(query, case_sensitive, whole_words, regex);
    while (!scan(index, total_lines())) {}
    return {index.matches.begin(), index.matches.end()};
}

} // namespace SzpontTerminal
