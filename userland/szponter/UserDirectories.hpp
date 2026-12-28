#pragma once

#include "Locale.hpp"

#include <SzpontSession/settings_recovery.h>
#include <array>
#include <poll.h>
#include <pthread.h>
#include <set>
#include <string>
#include <sys/eventfd.h>
#include <sys/inotify.h>
#include <vector>

namespace Szponter::UserDirectories {

using Places = std::vector<std::pair<std::string, std::string>>;
struct Spec { const char *key, *label, *pl; };
inline constexpr Spec specs[] = {
    {"DESKTOP", "Desktop", "Pulpit"}, {"DOCUMENTS", "Documents", "Dokumenty"},
    {"DOWNLOAD", "Downloads", "Pobrane"}, {"MUSIC", "Music", "Muzyka"},
    {"PICTURES", "Pictures", "Obrazy"}, {"VIDEOS", "Videos", "Filmy"},
    {"TEMPLATES", "Templates", "Szablony"}, {"PUBLICSHARE", "Public", "Publiczne"}
};
using Paths = std::array<std::string, std::size(specs)>;

inline std::string strip(const std::string &s) {
    auto first = s.find_first_not_of(" \t\r");
    return first == s.npos ? "" : s.substr(first, s.find_last_not_of(" \t\r") - first + 1);
}

// Interpret only the HOME prefix and double-quote escapes, never shell code.
inline std::string resolve(std::string value, const std::string &home, bool defaults) {
    if (value.empty()) return {};
    bool quoted = value.front() == '"';
    if (quoted) value.erase(0, 1);
    else if (!defaults) return {};
    std::string path;
    if (value.rfind("$HOME", 0) == 0 || value.rfind("${HOME}", 0) == 0) {
        value.erase(0, value[1] == '{' ? 7 : 5);
        if (!value.empty() && value.front() != '/' && value.front() != '"') return {};
        path = home;
    } else if (defaults && !value.empty() && value.front() != '/') path = home + "/";
    bool closed = !quoted;
    for (size_t i = 0; i < value.size(); ++i) {
        char c = value[i];
        if (c == '"') {
            auto tail = strip(value.substr(i + 1));
            if (!quoted || (!tail.empty() && tail.front() != '#')) return {};
            closed = true;
            break;
        }
        if (c == '$' || c == '`' || static_cast<unsigned char>(c) < 32) return {};
        if (c == '\\' && i + 1 < value.size() && strchr("\\\"$`", value[i + 1])) c = value[++i];
        path += c;
    }
    if (!closed || path.empty() || path.front() != '/' || path.size() >= 256) return {};
    std::string clean;
    for (size_t start = 1; start < path.size();) {
        auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        if (part == "..") return {};
        if (!part.empty() && part != ".") clean += "/" + part;
        if (end == path.npos) break;
        start = end + 1;
    }
    return clean.empty() ? "/" : clean;
}

inline bool parse(const std::string &text, const std::string &home, bool defaults, Paths &paths) {
    bool valid = false;
    for (size_t start = 0; start < text.size();) {
        auto end = text.find('\n', start);
        auto line = strip(text.substr(start, end - start));
        start = end == text.npos ? text.size() : end + 1;
        auto eq = line.find('=');
        if (eq == line.npos || line.front() == '#') continue;
        auto key = strip(line.substr(0, eq));
        for (size_t i = 0; i < paths.size(); ++i) {
            if (key != (defaults ? specs[i].key : std::string("XDG_") + specs[i].key + "_DIR")) continue;
            auto path = resolve(strip(line.substr(eq + 1)), home, defaults);
            if (!path.empty()) {
                paths[i] = std::move(path);
                valid = true;
            }
            break;
        }
    }
    return valid;
}

struct Snapshot {
    settings_snapshot_t file{};
    Snapshot() = default;
    Snapshot(const Snapshot &) = delete;
    ~Snapshot() { free(file.bytes); }
    bool load(const std::string &path, const std::string &home, bool defaults, Paths &paths) {
        if (!settings_capture(path.c_str(), 65536, &file)) return false;
        if (!file.bytes) return true;
        return (defaults || file.st.st_uid == geteuid()) && !memchr(file.bytes, 0, file.st.st_size) &&
               parse(file.bytes, home, defaults, paths);
    }
};

class Monitor {
    std::string home_, dir_, path_;
    int stop_{-1}, ready_{-1};
    pthread_t thread_{};
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    Places latest_;
    std::string templates_;
    bool running_{};
    file_version_t pending_sync_{};

    bool attached(const file_version_t &parent) const {
        file_version_t now{};
        return !szpont_lversion(dir_.c_str(), &now) && session_same_object(&parent, &now);
    }

    bool publish(int dir, const file_version_t &parent, const Paths &paths, file_version_t &created) {
        std::string data = "# XDG user directories configuration\n";
        for (size_t i = 0; i < paths.size(); ++i) {
            const auto &path = paths[i];
            if (path.empty()) continue;
            data += std::string("XDG_") + specs[i].key + "_DIR=\"";
            bool local = path == home_ || path.rfind(home_ + "/", 0) == 0;
            if (local) data += "$HOME";
            for (char c : path.substr(local ? home_.size() : 0)) {
                if (strchr("\\\"$`", c)) data += '\\';
                data += c;
            }
            data += "\"\n";
        }
        unsigned char random[16];
        if (getentropy(random, sizeof(random))) return false;
        std::string leaf = ".xdg-";
        for (auto byte : random) leaf += "0123456789abcdef"[byte & 15];
        auto temp = dir_ + "/" + leaf;
        if (temp.size() >= 256) return false;
        int fd = openat(dir, leaf.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (fd < 0) return false;
        size_t pos = 0;
        while (pos < data.size()) {
            auto n = write(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) break;
            pos += n;
        }
        bool ok = pos == data.size() && !fsync(fd);
        file_version_t staged{};
        bool known = !fversion(fd, &staged);
        if (close(fd)) ok = false;
        if (!known) return false;
        // A null destination version is create-only under the VFS rename lock.
        auto commit = [&](const char *to) {
            for (int retry = 0; retry < 4; ++retry) {
                auto epoch = szpont_tree_epoch();
                file_version_t current{};
                if (!attached(parent) || fversion(dir, &current) || !session_same_object(&parent, &current)) break;
                if (!szpont_publish_sibling(temp.c_str(), to, &staged, nullptr, &current, epoch)) return true;
                if (errno != EAGAIN) break;
            }
            return false;
        };
        if (!ok || !commit(path_.c_str())) {
            commit(nullptr);
            return false;
        }
        created = staged;
        if (fsync(dir)) pending_sync_ = parent;
        return true;
    }

    bool refresh(int dir, bool initial, Places &out, std::string &templates) {
        file_version_t parent{};
        struct stat st{};
        if (fstat(dir, &st) || st.st_uid != geteuid() || (st.st_mode & 0022) ||
            fversion(dir, &parent) || !attached(parent)) return false;
        if (session_same_object(&pending_sync_, &parent) && !fsync(dir)) pending_sync_ = {};
        Paths paths{};
        Snapshot profile;
        if (!profile.load(path_, home_, false, paths) || !attached(parent)) return false;
        auto expected = profile.file.version;
        bool created = false;
        if (!profile.file.bytes && initial) {
            Snapshot defaults;
            if (!defaults.load("/etc/xdg/user-dirs.defaults", home_, true, paths)) return false;
            if (!defaults.file.bytes) {
                for (size_t i = 0; i < paths.size(); ++i) paths[i] = home_ + "/" + specs[i].label;
            }
            if (!publish(dir, parent, paths, expected)) return false;
            created = true;
        }
        std::set<std::string> disabled{home_, "/"}, seen;
        if (char *base = realpath(home_.c_str(), nullptr)) {
            disabled.insert(base);
            free(base);
        }
        for (size_t i = 0; i < paths.size(); ++i) {
            const auto &path = paths[i];
            if (path.empty() || disabled.count(path)) continue;
            // Only the winning initializer provisions folders, never a reload.
            if (created && path.rfind(home_ + "/", 0) == 0 && attached(parent) && settings_matches(path_.c_str(), &expected))
                settings_config_root(home_.c_str(), path.c_str(), SETTINGS_CREATE);
            char *resolved = realpath(path.c_str(), nullptr);
            if (!resolved) continue;
            std::string target(resolved);
            free(resolved);
            if (target.size() >= 256 || disabled.count(target) || stat(target.c_str(), &st) ||
                !S_ISDIR(st.st_mode) || access(target.c_str(), R_OK | X_OK)) continue;
            // Multiple XDG roles may share a single sidebar shortcut.
            if (!strcmp(specs[i].key, "TEMPLATES")) templates = target;
            if (seen.insert(target).second)
                out.emplace_back(polish() ? specs[i].pl : specs[i].label, std::move(target));
        }
        return settings_matches(path_.c_str(), &expected) && attached(parent);
    }

    void run() {
        bool initial = home_ != "/" && dir_ != "/";
        bool local = dir_.rfind(home_ + "/", 0) == 0;
        if (initial && local && !settings_config_root(home_.c_str(), dir_.c_str(), SETTINGS_CREATE)) initial = false;
        for (;;) {
            int watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
            if (watch >= 0 && inotify_add_watch(watch, dir_.c_str(), IN_ONLYDIR | IN_CREATE | IN_DELETE |
                    IN_MOVE | IN_ATTRIB | IN_MODIFY | IN_CLOSE_WRITE | IN_DELETE_SELF | IN_MOVE_SELF) < 0) {
                close(watch);
                watch = -1;
            }
            Places next;
            std::string templates;
            int dir = open(dir_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
            bool valid = dir < 0 ? errno == ENOENT : refresh(dir, initial, next, templates);
            if (dir >= 0 && close(dir)) valid = false;
            initial = false;
            if (!valid) templates.clear();
            if ((valid && next != latest_) || templates != templates_) {
                pthread_mutex_lock(&mutex_);
                if (valid) latest_ = std::move(next);
                templates_ = std::move(templates);
                pthread_mutex_unlock(&mutex_);
                signal(ready_);
            }
            // Re-arm after directory replacement. Periodic checks also catch
            // missed notifications and changes to the target folders themselves.
            pollfd fds[] = {{stop_, POLLIN, 0}, {watch, POLLIN, 0}};
            int rc;
            do rc = poll(fds, watch < 0 ? 1 : 2, 2000); while (rc < 0 && errno == EINTR);
            if (watch >= 0) close(watch);
            if (rc < 0 || fds[0].revents) break;
        }
    }

    static void signal(int fd) {
        uint64_t one = 1;
        while (write(fd, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }

public:
    Monitor(std::string home, std::string dir)
        : home_(std::move(home)), dir_(std::move(dir)), path_(dir_ + "/user-dirs.dirs") {
        if (path_.size() >= 256) return;
        stop_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        ready_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
        if (stop_ >= 0 && ready_ >= 0)
            running_ = !pthread_create(&thread_, nullptr, [](void *arg) -> void * {
                static_cast<Monitor *>(arg)->run();
                return nullptr;
            }, this);
    }
    Monitor(const Monitor &) = delete;
    ~Monitor() {
        if (running_) {
            signal(stop_);
            pthread_join(thread_, nullptr);
        }
        if (stop_ >= 0) close(stop_);
        if (ready_ >= 0) close(ready_);
        pthread_mutex_destroy(&mutex_);
    }
    int fd() const { return running_ ? ready_ : -1; }
    Places snapshot(std::string &templates) {
        uint64_t count;
        while (read(ready_, &count, sizeof(count)) < 0 && errno == EINTR) {}
        pthread_mutex_lock(&mutex_);
        auto result = latest_;
        templates = templates_;
        pthread_mutex_unlock(&mutex_);
        return result;
    }
};
} // namespace Szponter::UserDirectories
