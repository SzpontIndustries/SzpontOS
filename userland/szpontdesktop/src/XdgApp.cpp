#include "XdgApp.hpp"
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <set>
#include <signal.h>
#include <unistd.h>

namespace SzpontDesktop {

static std::string trim(std::string text) {
    size_t start = text.find_first_not_of(" \t\r\n");
    if (start == std::string::npos) return {};
    return text.substr(start, text.find_last_not_of(" \t\r\n") - start + 1);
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

static std::vector<std::string> arguments(const XdgApp &app) {
    std::vector<std::string> result;
    std::string token;
    bool quoted = false, started = false;
    auto finish = [&]() {
        if (!started) return;
        if (token == "%i") {
            if (!app.icon.empty()) {
                result.push_back("--icon");
                result.push_back(app.icon);
            }
        } else if (token != "%f" && token != "%F" && token != "%u" && token != "%U" &&
                   token != "%d" && token != "%D" && token != "%n" && token != "%N" &&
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
    if (result.empty() || result.front().empty()) return {};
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
    bool in_entry = false, application = true;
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
        else if (key == "StartupWMClass") app.startup_class = value;
        else if (key == "TryExec") app.try_exec = value;
        else if (key == "Type") application = value == "Application";
        else if (key == "Terminal") app.terminal = enabled(value);
        else if (key == "NoDisplay" || key == "Hidden") app.no_display |= enabled(value);
    }
    fclose(file);
    if (!application) { app.no_display = true; app.exec.clear(); }
    return app;
}

std::vector<XdgApp> XdgRegistry::scan_applications() {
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
            if (app.no_display || app.name.empty() || arguments(app).empty() ||
                (!app.try_exec.empty() && !executable(app.try_exec))) continue;
            apps.push_back(std::move(app));
        }
        closedir(dir);
    }
    std::sort(apps.begin(), apps.end(), [](const auto &a, const auto &b) { return a.name < b.name; });
    return apps;
}

const XdgApp *XdgRegistry::find_by_id(const std::vector<XdgApp> &apps, const std::string &id) {
    auto item = std::find_if(apps.begin(), apps.end(), [&](const auto &app) {
        return app.id == id || (!app.startup_class.empty() && app.startup_class == id);
    });
    return item == apps.end() ? nullptr : &*item;
}

pid_t XdgApp::launch(const std::string &terminal_bin) const {
    auto args = arguments(*this);
    if (args.empty()) return -1;
    if (terminal) {
        args.insert(args.begin(), "-e");
        args.insert(args.begin(), terminal_bin);
    }
    if (!executable(args.front())) return -1;
    std::vector<char *> argv;
    for (auto &arg : args) argv.push_back(arg.data());
    argv.push_back(nullptr);

    pid_t pid = fork();
    if (pid == 0) {
        setpgid(0, 0);
        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        execvp(argv.front(), argv.data());
        _exit(127);
    }
    if (pid > 0) setpgid(pid, pid);
    return pid;
}

} // namespace SzpontDesktop
