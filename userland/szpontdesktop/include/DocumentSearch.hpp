#pragma once

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <climits>
#include <cstdio>
#include <cstdlib>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <memory>
#include <pthread.h>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace SzpontDesktop {

std::u32string search_key(std::string_view text);

// A job owns its wakeup descriptor and never refers back to the popup. Only
// the worker writes results; the UI reads them after acquiring done.
class DocumentSearch {
public:
    struct Match {
        std::string directory, name;
        std::u32string key;
        size_t position;
        file_version_t version{};

        std::string path() const { return directory + '/' + name; }

        bool current() const {
            auto file = path();
            struct stat st{};
            file_version_t now{};
            return canonical(file) && !lstat(file.c_str(), &st) && S_ISREG(st.st_mode) &&
                   !access(file.c_str(), R_OK) && !szpont_lversion(file.c_str(), &now) &&
                   now.filesystem == version.filesystem && now.inode == version.inode &&
                   now.generation == version.generation && now.changes == version.changes;
        }
    };

    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    std::atomic<bool> cancelled{false}, done{false};
    bool failed{}, partial{};
    std::vector<Match> results;

    ~DocumentSearch() { if (fd >= 0) close(fd); }

    static std::shared_ptr<DocumentSearch> start(std::u32string query) {
        auto job = std::make_shared<DocumentSearch>();
        job->query_ = std::move(query);
        pthread_attr_t attr;
        if (job->fd < 0 || pthread_attr_init(&attr)) return {};
        pthread_t thread;
        auto owner = std::make_unique<std::shared_ptr<DocumentSearch>>(job);
        int error = pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
        if (!error) error = pthread_create(&thread, &attr, run, owner.get());
        pthread_attr_destroy(&attr);
        if (error) return {};
        owner.release();
        return job;
    }

private:
    std::u32string query_;

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<DocumentSearch>> owner(static_cast<std::shared_ptr<DocumentSearch> *>(arg));
        auto &job = **owner;
        try { job.scan(); }
        catch (const std::bad_alloc &) { job.failed = true; }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }

    static bool canonical(const std::string &path) {
        char resolved[PATH_MAX];
        return realpath(path.c_str(), resolved) && path == resolved;
    }

    static std::string trim(std::string value) {
        value.erase(0, value.find_first_not_of(" \t"));
        value.erase(value.find_last_not_of(" \t\r\n") + 1);
        return value;
    }

    using Roots = std::map<std::string, std::string>;
    void read_dirs(Roots &dirs, const std::string &path, bool user) {
        struct stat st{};
        if (stat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_size > 65536) return;
        std::unique_ptr<FILE, decltype(&fclose)> file(fopen(path.c_str(), "r"), fclose);
        if (!file) return;
        char line[PATH_MAX + 64];
        while (!cancelled && fgets(line, sizeof(line), file.get())) {
            std::string row = trim(line);
            auto eq = row.find('=');
            if (eq == row.npos) continue;
            auto key = trim(row.substr(0, eq));
            auto value = trim(row.substr(eq + 1));
            if (value.size() >= 2 && value.front() == '"' && value.back() == '"')
                value = value.substr(1, value.size() - 2);
            for (auto &[type, root] : dirs)
                if (key == (user ? "XDG_" + type + "_DIR" : type)) root = value;
        }
    }

    void consider(const std::string &dir, const std::string &name, const struct stat &st) {
        auto key = search_key(name);
        auto pos = key.find(query_);
        if (pos == key.npos) return;
        Match match{dir, name, std::move(key), pos};
        auto at = std::lower_bound(results.begin(), results.end(), match,
            [](const Match &a, const Match &b) {
                // Exact names come first, then prefixes and earlier infixes.
                if (a.position != b.position) return a.position < b.position;
                if (a.key.size() != b.key.size()) return a.key.size() < b.key.size();
                return std::tie(a.key, a.directory, a.name) < std::tie(b.key, b.directory, b.name);
            });
        constexpr size_t limit = 50;
        if (results.size() == limit && at == results.end()) return;
        auto path = match.path();
        if (access(path.c_str(), R_OK) || szpont_lversion(path.c_str(), &match.version) ||
            match.version.inode != st.st_ino) return;
        results.insert(at, std::move(match));
        if (results.size() > limit) results.pop_back();
    }

    void scan() {
        const char *env = getenv("HOME");
        if (!env || *env != '/') { failed = true; return; }
        std::string home = env;
        while (home.size() > 1 && home.back() == '/') home.pop_back();
        Roots dirs{{"DOCUMENTS", "Documents"}, {"DESKTOP", "Desktop"}, {"DOWNLOAD", "Downloads"},
                   {"PICTURES", "Pictures"}, {"MUSIC", "Music"}, {"VIDEOS", "Videos"},
                   {"PUBLICSHARE", "Public"}, {"TEMPLATES", "Templates"}};
        read_dirs(dirs, "/etc/xdg/user-dirs.defaults", false);
        env = getenv("XDG_CONFIG_HOME");
        read_dirs(dirs, (env && *env == '/' ? std::string(env) : home + "/.config") + "/user-dirs.dirs", true);

        // HOME itself contributes loose files only. A disabled XDG directory
        // ($HOME/) must not turn into a recursive scan of the entire account.
        std::vector<std::string> pending;
        for (auto &[type, root] : dirs) {
            if (root.empty()) continue;
            if (root == "$HOME" || root.find("$HOME/") == 0) root.replace(0, 5, home);
            else if (root == "${HOME}" || root.find("${HOME}/") == 0) root.replace(0, 7, home);
            else if (root.front() != '/') root = home + '/' + root;
            while (root.size() > 1 && root.back() == '/') root.pop_back();
            if (root.find("//") == 0) root.erase(0, 1);
            if (root == home || root == "/" || root.find("/.") != root.npos ||
                (root + '/').find("/Trash/") != root.npos) continue;
            bool nested = false;
            for (auto &other : pending) if ((root + '/').find(other + '/') == 0) nested = true;
            if (nested) continue;
            pending.erase(std::remove_if(pending.begin(), pending.end(), [&](const auto &other) {
                return other.find(root + '/') == 0;
            }), pending.end());
            pending.push_back(root);
        }
        if (home != "/") pending.push_back(home);
        size_t budget = 100000;
        while (!cancelled && !pending.empty()) {
            auto dir = std::move(pending.back());
            pending.pop_back();
            if (!canonical(dir)) continue; // Also reject symlinks in intermediate components.
            int handle = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (handle < 0) continue;
            std::unique_ptr<DIR, decltype(&closedir)> stream(fdopendir(handle), closedir);
            if (!stream) { close(handle); partial = true; continue; }
            while (!cancelled) {
                auto *entry = readdir(stream.get());
                if (!entry) break;
                if (!budget--) { partial = true; return; }
                std::string name = entry->d_name;
                if (name.empty() || name.front() == '.' || name == "Trash") continue;
                auto path = dir + '/' + name;
                struct stat st{};
                // The kernel's version lookup takes a 256-byte pathname.
                if (path.size() >= 256) { partial = true; continue; }
                if (lstat(path.c_str(), &st)) continue;
                if (S_ISREG(st.st_mode)) consider(dir, name, st);
                else if (S_ISDIR(st.st_mode) && dir != home) {
                    if (pending.size() < 2048) pending.push_back(std::move(path));
                    else partial = true;
                }
            }
        }
    }
};

} // namespace SzpontDesktop
