#include "XdgApp.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <set>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace SzpontDesktop {

static std::string trim(std::string text) {
    size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
}

static bool is_known_text_name(const std::string &name) {
    static const char *const names[] = {
        "README", "Makefile", "LICENSE", "passwd", "group", "hosts",
        "hostname", "os-release", "shrc", "profile", "environment",
        "sudoers", "issue", "fstab", "shells", "nsswitch.conf", "resolv.conf"
    };
    for (const char *n : names) {
        if (name == n) return true;
    }
    return false;
}

static bool looks_like_text(const std::string &path) {
    int fd = open(path.c_str(), O_RDONLY);
    if (fd < 0) return false;
    unsigned char buf[512];
    ssize_t n = read(fd, buf, sizeof(buf));
    close(fd);
    if (n < 0) return false;
    if (n == 0) return true;
    for (ssize_t i = 0; i < n; ++i) {
        if (buf[i] == 0) return false;
    }
    return true;
}

const std::vector<std::string> &XdgRegistry::document_types() {
    static const std::vector<std::string> types{"text/plain", "image/png", "image/jpeg", "image/bmp"};
    return types;
}

std::string XdgRegistry::document_type(const std::string &name, const std::string &probe_path) {
    auto dot = name.find_last_of('.');
    auto ext = dot == std::string::npos ? std::string{} : name.substr(dot);
    for (char &c : ext) c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
    if (ext == ".desktop") return {};
    if (ext == ".png") return "image/png";
    if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
    if (ext == ".bmp") return "image/bmp";
    if (ext == ".txt" || ext == ".c" || ext == ".h" || ext == ".cc" || ext == ".cpp" || ext == ".cxx" ||
        ext == ".hpp" || ext == ".hh" || ext == ".py" || ext == ".sh" || ext == ".zsh" || ext == ".bash" ||
        ext == ".md" || ext == ".log" || ext == ".ini" || ext == ".conf" || ext == ".cfg" || ext == ".rc" ||
        ext == ".json" || ext == ".yaml" || ext == ".yml" || ext == ".toml" || ext == ".xml" ||
        ext == ".csv" || ext == ".dirs" || ext == ".defaults" || ext == ".list" || ext == ".mk" ||
        ext == ".asm" || ext == ".s" || ext == ".ld" || ext == ".diff" || ext == ".patch" ||
        ext == ".profile" || ext == ".shrc" || ext == ".bashrc" || ext == ".zshrc" ||
        is_known_text_name(name)) {
        return "text/plain";
    }
    if (!probe_path.empty() && looks_like_text(probe_path)) return "text/plain";
    return {};
}

static bool enabled(const std::string &value) {
    return value == "true" || value == "1" || value == "yes";
}

static std::string decode_value(const std::string &value) {
    std::string result;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '\\' && i + 1 < value.size()) {
            switch (value[i + 1]) {
                case '\\': ++i; break;
                case 's': c = ' '; ++i; break;
                case 'n': c = '\n'; ++i; break;
                case 't': c = '\t'; ++i; break;
                case 'r': c = '\r'; ++i; break;
                default: break;
            }
        }
        result += c;
    }
    return result;
}

static std::vector<std::string> split_list(const std::string &value) {
    std::vector<std::string> items;
    size_t start = 0;
    while (start < value.size()) {
        auto end = value.find(';', start);
        auto item = trim(value.substr(start, end - start));
        if (!item.empty()) items.push_back(std::move(item));
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return items;
}

static std::vector<std::string> arguments(const XdgApp &app, const std::string &document = {},
                                          bool require_file = false) {
    std::vector<std::string> result;
    std::string token;
    bool quoted = false, started = false, file_field = false;
    auto finish = [&]() {
        if (!started) return;
        if (token == "%f" || token == "%F" || token == "%u" || token == "%U") {
            // Expand local files only after tokenization, never as the executable.
            if (result.empty() || file_field) { result.clear(); return; }
            file_field = true;
            if (!document.empty()) result.push_back(document);
        } else if (token == "%i") {
            if (!app.icon.empty()) {
                result.push_back("--icon");
                result.push_back(app.icon);
            }
        } else if (token != "%d" && token != "%D" && token != "%n" && token != "%N" &&
                   token != "%v" && token != "%m") {
            std::string expanded;
            bool valid = true;
            for (size_t i = 0; i < token.size(); ++i) {
                if (token[i] != '%') expanded += token[i];
                else if (i + 1 == token.size()) { valid = false; break; }
                else switch (token[++i]) {
                    case '%': expanded += '%'; break;
                    case 'c': expanded += app.name; break;
                    case 'k': expanded += app.desktop_file; break;
                    default: valid = false; break;
                }
            }
            if (valid) result.push_back(std::move(expanded));
            else result.clear();
            if (!valid) return;
        }
        token.clear();
        started = false;
    };
    for (size_t i = 0; i < app.exec.size(); ++i) {
        char c = app.exec[i];
        if (c == '"') { quoted = !quoted; started = true; }
        else if (c == '\\' && i + 1 < app.exec.size()) { token += app.exec[++i]; started = true; }
        else if (!quoted && isspace(static_cast<unsigned char>(c))) {
            finish();
            if (started) return {};
        } else { token += c; started = true; }
    }
    if (quoted) return {};
    finish();
    if (result.empty() || result.front().empty() || ((!document.empty() || require_file) && !file_field)) return {};
    return result;
}

static bool executable(const std::string &name) {
    if (name.empty()) return false;
    if (name.find('/') != std::string::npos) return access(name.c_str(), X_OK) == 0;
    const char *path = getenv("PATH");
    std::string directories = path ? path : "/bin:/usr/bin";
    size_t start = 0;
    while (start <= directories.size()) {
        auto end = directories.find(':', start);
        auto dir = directories.substr(start, end - start);
        if (!dir.empty() && access((dir + "/" + name).c_str(), X_OK) == 0) return true;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return false;
}

XdgApp XdgRegistry::load_entry(const std::string &filepath) {
    XdgApp app;
    FILE *file = fopen(filepath.c_str(), "r");
    if (!file) return app;
    size_t start = filepath.find_last_of('/') + 1;
    app.id = filepath.substr(start, filepath.size() - start - 8);
    app.desktop_file = filepath;

    char line[2048];
    bool in_entry = false, application = true, hidden = false;
    while (fgets(line, sizeof(line), file)) {
        auto text = trim(line);
        if (text.empty() || text.front() == '#' || text.front() == ';') continue;
        if (text.front() == '[') {
            in_entry = text == "[Desktop Entry]";
            continue;
        }
        if (!in_entry) continue;
        auto eq = text.find('=');
        if (eq == std::string::npos) continue;
        auto key = trim(text.substr(0, eq));
        auto value = decode_value(trim(text.substr(eq + 1)));
        if (key == "Name") app.name = value;
        else if (key == "GenericName") app.generic_name = value;
        else if (key == "Comment") app.comment = value;
        else if (key == "Exec") app.exec = value;
        else if (key == "Icon") app.icon = value;
        else if (key == "Categories") app.categories = value;
        else if (key == "MimeType") app.mime_types = split_list(value);
        else if (key == "StartupWMClass") app.startup_class = value;
        else if (key == "TryExec") app.try_exec = value;
        else if (key == "Type") application = value == "Application";
        else if (key == "Terminal") app.terminal = enabled(value);
        else if (key == "NoDisplay") app.no_display = enabled(value);
        else if (key == "Hidden") hidden = enabled(value);
    }
    fclose(file);
    if (!application || hidden) { app.no_display = true; app.exec.clear(); }
    return app;
}

std::vector<XdgApp> XdgRegistry::scan_applications(const std::string &mime_type) {
    std::vector<XdgApp> apps;
    std::vector<std::string> directories;
    const char *data = getenv("XDG_DATA_HOME");
    const char *home = getenv("HOME");
    if (data && *data == '/') directories.emplace_back(std::string(data) + "/applications");
    else if (home && *home == '/') directories.emplace_back(std::string(home) + "/.local/share/applications");
    directories.emplace_back("/usr/local/share/applications");
    directories.emplace_back("/usr/share/applications");
    std::set<std::string> seen;
    for (const auto &directory : directories) {
        DIR *dir = opendir(directory.c_str());
        if (!dir) continue;
        while (auto *entry = readdir(dir)) {
            std::string name(entry->d_name);
            if (name.size() <= 8 || name.substr(name.size() - 8) != ".desktop") continue;
            auto app = load_entry(directory + "/" + name);
            if (app.id.empty() || !seen.insert(app.id).second) continue;
            if (app.name.empty() || (!app.try_exec.empty() && !executable(app.try_exec))) continue;
            if (mime_type.empty()) {
                if (app.no_display || arguments(app).empty()) continue;
            } else {
                const auto &types = app.mime_types;
                if (std::find(types.begin(), types.end(), mime_type) == types.end()) continue;
                auto args = arguments(app, {}, true);
                if (args.empty() || !executable(args.front())) continue;
            }
            apps.push_back(std::move(app));
        }
        closedir(dir);
    }
    std::sort(apps.begin(), apps.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
    return apps;
}

static std::string config_directory() {
    const char *config = getenv("XDG_CONFIG_HOME"), *home = getenv("HOME");
    if (config && *config == '/') return config;
    if (home && *home == '/') return std::string(home) + "/.config";
    return {};
}

static int read_list(const std::string &path, std::string &data) {
    int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW);
    if (fd < 0) return errno == ENOENT ? 0 : errno;
    struct stat st{};
    int error = fstat(fd, &st) ? errno : 0;
    if (!error && !S_ISREG(st.st_mode)) error = EINVAL;
    char buf[4096];
    while (!error) {
        ssize_t n = read(fd, buf, sizeof(buf));
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) error = errno;
        if (n <= 0) break;
        if (data.size() + n > 4 * 1024 * 1024) error = EFBIG;
        else if (memchr(buf, 0, n)) error = EINVAL;
        else data.append(buf, n);
    }
    if (!error && data.size() != static_cast<size_t>(st.st_size)) error = EIO;
    if (close(fd) && !error) error = errno;
    return error;
}

// Keep byte offsets so comments, unknown sections and line endings survive edits.
struct Association {
    size_t section{std::string::npos};
    std::vector<std::pair<size_t, size_t>> lines;
    std::vector<std::string> ids;
};

static Association lookup(const std::string &data, const std::string &mime) {
    Association match;
    bool defaults = false;
    for (size_t pos = 0, next; pos < data.size(); pos = next) {
        next = data.find('\n', pos);
        next = next == std::string::npos ? data.size() : next + 1;
        auto line = trim(data.substr(pos, next - pos));
        if (line.empty()) continue;
        if (line.front() == '[') {
            defaults = line == "[Default Applications]";
            if (defaults && match.section == std::string::npos) match.section = next;
        } else if (defaults) {
            auto eq = line.find('=');
            if (eq == std::string::npos || trim(line.substr(0, eq)) != mime) continue;
            if (match.lines.empty()) match.ids = split_list(line.substr(eq + 1));
            match.lines.emplace_back(pos, next - pos);
        }
    }
    return match;
}

XdgApp XdgRegistry::default_application(const std::string &mime_type) {
    if (mime_type.empty()) return {};
    return default_application(mime_type, scan_applications(mime_type));
}

XdgApp XdgRegistry::default_application(const std::string &mime_type, const std::vector<XdgApp> &apps,
                                        int *read_error) {
    if (read_error) *read_error = 0;
    if (mime_type.empty()) return {};
    if (apps.empty()) return {};
    std::vector<std::string> paths;
    auto config = config_directory();
    if (!config.empty()) paths.emplace_back(config + "/mimeapps.list");
    paths.emplace_back("/etc/xdg/mimeapps.list");
    for (const auto &path : paths) {
        std::string data;
        if (int error = read_list(path, data)) {
            if (read_error) *read_error = error;
            continue;
        }
        for (const auto &id : lookup(data, mime_type).ids) {
            for (const auto &app : apps) {
                if (app.id + ".desktop" == id) return app;
            }
        }
    }
    return apps.front();
}

static int replace_association(int dir, const std::string &path, const std::string &mime,
                               const std::string &id) {
    std::string original;
    if (int error = read_list(path, original)) return error;
    auto match = lookup(original, mime);
    std::string data = original;
    for (auto i = match.lines.rbegin(); i != match.lines.rend(); ++i)
        data.erase(i->first, i->second);
    if (!id.empty()) {
        size_t pos = match.section;
        if (pos == std::string::npos) {
            if (!data.empty() && data.back() != '\n') data += '\n';
            data += "[Default Applications]\n";
            pos = data.size();
        }
        if (pos && data[pos - 1] != '\n') data.insert(pos++, "\n");
        data.insert(pos, mime + "=" + id + ".desktop;\n");
    }
    if (data == original) return 0;
    if (data.size() > 4 * 1024 * 1024) return EFBIG;
    std::string temp = path + ".XXXXXX";
    int fd = mkstemp(temp.data());
    if (fd < 0) return errno;
    int error = 0;
    for (size_t done = 0; done < data.size();) {
        ssize_t n = write(fd, data.data() + done, data.size() - done);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : ENOSPC; break; }
        done += n;
    }
    if (!error && fsync(fd)) error = errno;
    if (close(fd) && !error) error = errno;
    // Also detect edits by programs that don't take our directory lock.
    std::string latest;
    if (!error) error = read_list(path, latest);
    if (!error && latest != original) error = EAGAIN;
    if (!error && rename(temp.c_str(), path.c_str())) error = errno;
    if (error) unlink(temp.c_str());
    else if (fsync(dir)) error = errno;
    return error;
}

static bool update_default(const std::string &mime, const std::string &id) {
    const auto &types = XdgRegistry::document_types();
    auto config = config_directory();
    if (config.empty() || std::find(types.begin(), types.end(), mime) == types.end()) {
        errno = EINVAL;
        return false;
    }
    for (size_t end = 1; end <= config.size(); ++end) {
        if (end != config.size() && config[end] != '/') continue;
        auto part = config.substr(0, end);
        struct stat st{};
        if (stat(part.c_str(), &st) && (errno != ENOENT || (mkdir(part.c_str(), 0700) && errno != EEXIST)))
            return false;
    }
    // Lock a stable inode across the entire read/modify/rename transaction.
    int dir = open(config.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir < 0) return false;
    int error = flock(dir, LOCK_EX) ? errno : replace_association(dir, config + "/mimeapps.list", mime, id);
    if (close(dir) && !error) error = errno;
    errno = error;
    return !error;
}

bool XdgRegistry::set_default(const std::string &mime, const std::string &id) {
    if (id.empty() || trim(id) != id || id.find_first_of(";\r\n/") != std::string::npos) {
        errno = EINVAL;
        return false;
    }
    for (const auto &app : scan_applications(mime))
        if (app.id == id) return update_default(mime, id);
    errno = ENOENT;
    return false;
}

bool XdgRegistry::reset_default(const std::string &mime) {
    return update_default(mime, {});
}

const XdgApp *XdgRegistry::find_by_id(const std::vector<XdgApp> &apps, const std::string &id) {
    auto item = std::find_if(apps.begin(), apps.end(), [&](const auto &app) {
        return app.id == id || (!app.startup_class.empty() && app.startup_class == id);
    });
    return item == apps.end() ? nullptr : &*item;
}

pid_t XdgApp::launch(const std::string &terminal_bin, const std::string &document,
                     const std::string &directory) const {
    auto args = arguments(*this, document);
    if (args.empty()) { errno = EINVAL; return -1; }
    if (!try_exec.empty() && !executable(try_exec)) { errno = ENOENT; return -1; }
    if (terminal) {
        if (!executable(args.front())) { errno = ENOENT; return -1; }
        args.insert(args.begin(), "-e");
        args.insert(args.begin(), terminal_bin);
    }
    return launch_command(std::move(args), directory);
}

pid_t XdgApp::launch_command(std::vector<std::string> args, const std::string &directory) {
    if (args.empty() || args.front().empty()) { errno = EINVAL; return -1; }
    if (!executable(args.front())) { errno = ENOENT; return -1; }
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    // EOF confirms exec closed the writer; a failed child sends its errno instead.
    int report[2];
    if (pipe2(report, O_CLOEXEC) < 0) return -1;
    errno = 0;
    pid_t pid = fork();
    if (pid == 0) {
        close(report[0]);
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        int error;
        if (directory.empty() || chdir(directory.c_str()) == 0) {
            errno = 0;
            int rc = execvp(argv.front(), argv.data());
            error = errno ? errno : -rc;
        } else error = errno;
        while (write(report[1], &error, sizeof(error)) < 0 && errno == EINTR) {}
        _exit(127);
    }
    // SzpontOS libc can return the negative syscall error directly.
    int error = errno ? errno : -pid;
    close(report[1]);
    if (pid < 0) {
        close(report[0]);
        errno = error;
        return -1;
    }
    setpgid(pid, pid);
    ssize_t count;
    do { count = read(report[0], &error, sizeof(error)); } while (count < 0 && errno == EINTR);
    if (count < 0) error = errno;
    close(report[0]);
    if (count == 0) return pid;
    if (count > 0) {
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        if (count != sizeof(error)) error = EIO;
    }
    errno = error;
    return -1;
}

} // namespace SzpontDesktop
