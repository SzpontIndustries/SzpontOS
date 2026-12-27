#pragma once

#include "XdgApp.hpp"
#include "Config.hpp"
#include <SzpontSession/SettingsJournal.hpp>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <dirent.h>
#include <unistd.h>

namespace SettingsCatalog {
using SzpontDesktop::XdgRegistry;
using Startup = std::vector<XdgRegistry::AutostartEntry>;

inline std::string environment() {
    std::string key = std::to_string(geteuid());
    for (auto name : {"HOME", "XDG_CONFIG_HOME", "XDG_CONFIG_DIRS", "XDG_DATA_HOME", "XDG_DATA_DIRS",
                      "XDG_CURRENT_DESKTOP", "PATH", "LANG", "LANGUAGE", "LC_ALL", "LC_MESSAGES", "LC_COLLATE"}) {
        key += '\0';
        if (auto value = getenv(name)) key += value;
    }
    return key;
}

// autostart_entries() is best effort. Verify both the effective path and
// the masked system path before accepting a potentially shorter snapshot.
inline int read_startup(Startup &entries) {
    int scan_error = 0;
    entries = XdgRegistry::autostart_entries(scan_error);
    if (scan_error) return scan_error;
    using Paths = std::pair<std::string, std::string>;
    std::map<std::string, Paths> expected;
    auto inspect = [&](const std::string &root, bool user) -> int {
        if (root.empty() || root.front() != '/') return 0;
        auto path = root + "/autostart";
        DIR *dir = opendir(path.c_str());
        if (!dir) return errno == ENOENT ? 0 : errno;
        int error = 0;
        for (;;) {
            errno = 0;
            auto item = readdir(dir);
            if (!item) {
                if (errno == EINTR) continue;
                error = errno;
                break;
            }
            std::string name(item->d_name);
            if (name.size() <= 8 || name.compare(name.size() - 8, 8, ".desktop")) continue;
            auto &paths = expected[name.substr(0, name.size() - 8)];
            auto &source = user ? paths.first : paths.second;
            if (source.empty()) source = path + "/" + name;
        }
        if (closedir(dir) && !error) error = errno;
        return error;
    };
    auto config = getenv("XDG_CONFIG_HOME"), home = getenv("HOME");
    if (config && *config == '/') {
        if (int error = inspect(config, true)) return error;
    } else if (home && *home == '/') {
        if (int error = inspect(std::string(home) + "/.config", true)) return error;
    }
    auto value = getenv("XDG_CONFIG_DIRS");
    std::string dirs = value && *value ? value : "/etc/xdg";
    for (size_t pos = 0; pos < dirs.size();) {
        auto end = dirs.find(':', pos);
        auto root = dirs.substr(pos, end - pos);
        auto first = root.find_first_not_of(" \t\r\n");
        if (first != std::string::npos) {
            root = root.substr(first, root.find_last_not_of(" \t\r\n") - first + 1);
            if (int error = inspect(root, false)) return error;
        }
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    for (const auto &entry : entries) {
        if (entry.skip_reason == "Unreadable or invalid file") return EIO;
        auto it = expected.find(entry.app.id);
        if (it == expected.end()) return EAGAIN;
        const auto &[local, system] = it->second;
        if (entry.user != !local.empty() || entry.app.desktop_file != (entry.user ? local : system) ||
            (entry.user && entry.system.desktop_file != system)) return EAGAIN;
        expected.erase(it);
    }
    return expected.empty() ? 0 : EAGAIN;
}

enum class View { Apps, Startup, Menu, Defaults };
struct Snapshot {
    std::vector<std::string> emulators;
    SzpontDesktop::TerminalChoice emulator;
    std::string inherited;
    bool emulator_readable{};
    std::vector<SzpontDesktop::XdgApp> apps;
    XdgRegistry::Versions versions;
    XdgRegistry::Audit issues;
    Startup startup;
};

struct Request {
    uint64_t id{}, transaction{};
    View view{};
    std::string mime, account;
    bool discard{};
    bool overview{};
    std::vector<std::string> discard_types;
    std::string desktop_path;
    struct Result;
    Result run();
};

struct Request::Result : Request {
    Snapshot data;
    int error{};
};

inline Request::Result Request::run() {
    Result result{*this, {}, 0};
    auto &data = result.data;
    if (account != environment()) result.error = EAGAIN;
    else if (view == View::Apps) {
        data.emulators = SzpontDesktop::TerminalChoice::installed();
        data.inherited = SzpontDesktop::DesktopConfig::load("/etc/szpontdesktop.conf").terminal;
        SzpontSession::FileSnapshot file;
        data.emulator_readable = !desktop_path.empty() &&
            settings_config_root(getenv("HOME"), desktop_path.substr(0, desktop_path.rfind('/')).c_str(), SETTINGS_OPTIONAL) &&
            file.capture(desktop_path, SzpontDesktop::TerminalChoice::limit) &&
            (!file.base.filesystem || (file.original.st_uid == geteuid() && !(file.original.st_mode & 0022))) &&
            data.emulator.parse(file.data);
        // Bracket the audit with profile versions so a concurrent xdg-mime
        // edit cannot pair an old diagnosis with a newer write token.
        const auto path = XdgRegistry::defaults_path();
        file_version_t profile{};
        if (szpont_lversion(path.c_str(), &profile) && errno != ENOENT) {
            result.error = errno;
            return result;
        }
        auto audit = XdgRegistry::audit_defaults(overview ? XdgRegistry::document_types() :
                                                std::vector<std::string>{mime}, data.issues);
        if (audit.error) {
            result.error = audit.error;
            return result;
        }
        // Keep the effective handler and its token from the same resolution.
        // Other rows only need a reset token, even for an orphaned override.
        auto &version = data.versions[mime];
        data.apps = XdgRegistry::scan_applications(mime, version, result.error);
        if (!result.error && !version.valid()) result.error = EIO;
        if (overview && !result.error) {
            for (const auto &type : XdgRegistry::document_types()) {
                if (type == mime) continue;
                auto &token = data.versions[type];
                result.error = XdgRegistry::read_version(type, token);
                if (!result.error && !token.valid()) result.error = EIO;
                if (result.error) break;
            }
        }
        if (!result.error && !settings_matches(path.c_str(), &profile)) result.error = EAGAIN;
    } else if (view == View::Startup) {
        result.error = read_startup(data.startup);
    } else {
        // scan_menu also returns an empty vector on traversal failure.
        data.apps = XdgRegistry::scan_menu({});
        if (data.apps.empty()) result.error = EIO;
    }
    if (account != environment()) result.error = EAGAIN;
    return result;
}
} // namespace SettingsCatalog
