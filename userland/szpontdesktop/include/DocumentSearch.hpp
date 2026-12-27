#pragma once

#include "DocumentLaunch.hpp"
#include "XdgApp.hpp"
#include <SzpontUI/Theme/ProfileIO.hpp>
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
#include <set>
#include <string>
#include <string_view>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <tuple>
#include <unistd.h>
#include <vector>

namespace SzpontDesktop {

std::u32string search_key(std::string_view text);

enum class DocumentScope { Both, Standard, Bookmarks };
enum class DocumentKind { Any, Directory, File, Text, Image };

struct DocumentFilters {
    DocumentScope scope;
    DocumentKind kind;
    std::string location;
};

// A job owns its wakeup descriptor and never refers back to the popup. Only
// the worker writes results; the UI reads them after acquiring done.
class DocumentSearch {
public:
    struct Match {
        using Kind = DocumentKind;
        Kind kind;
        std::string directory, name;
        std::u32string key;
        size_t position;
        file_version_t version{}, parent{};

        std::string path() const { return directory == "/" ? directory + name : directory + '/' + name; }

        bool current(bool open_parent = false) const {
            auto target = path();
            bool folder = kind == Kind::Directory;
            struct stat st{};
            file_version_t now{}, dir{};
            // A folder can gain or lose entries without becoming a different object.
            return canonical(target) && !lstat(target.c_str(), &st) &&
                   (folder ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
                   !access(target.c_str(), folder ? R_OK | X_OK : R_OK) &&
                   (!open_parent || !access(directory.c_str(), R_OK | X_OK)) &&
                   !szpont_lversion(target.c_str(), &now) && DocumentLaunch::same_object(now, version) &&
                   (folder || now.changes == version.changes) &&
                   !szpont_lversion(directory.c_str(), &dir) && DocumentLaunch::same_object(dir, parent);
        }
    };

    int fd{eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC)};
    std::atomic<bool> cancelled{false}, done{false};
    bool failed{}, partial{};
    std::vector<Match> results;
    std::vector<std::string> locations;

    DocumentSearch(std::u32string query, DocumentFilters filters)
        : filters_(std::move(filters)), query_(std::move(query)) {}

    ~DocumentSearch() { if (fd >= 0) close(fd); }

    static std::shared_ptr<DocumentSearch> start(std::u32string query, DocumentFilters filters) {
        auto job = std::make_shared<DocumentSearch>(std::move(query), std::move(filters));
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
    const DocumentFilters filters_;
    const std::u32string query_;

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

    void consider(const std::string &dir, const std::string &name, Match::Kind kind,
                  const file_version_t &parent, ino_t inode, file_version_t version = {}) {
        const auto wanted = filters_.kind;
        if (wanted != DocumentKind::Any && (kind == DocumentKind::Directory) != (wanted == DocumentKind::Directory))
            return;
        auto key = search_key(name);
        auto pos = key.find(query_);
        if (pos == key.npos) return;
        Match match{kind, dir, name, std::move(key), pos, version, parent};
        if (wanted == DocumentKind::Text || wanted == DocumentKind::Image) {
            // Pin the version before probing; current() verifies it again after the read.
            auto path = match.path();
            if (szpont_lversion(path.c_str(), &match.version) || match.version.inode != inode) return;
            int error;
            auto mime = XdgRegistry::document_type(name, path, error);
            if (error) { partial = true; return; }
            if (mime == "text/plain" || XdgRegistry::document_parent(mime) == "text/plain")
                match.kind = DocumentKind::Text;
            else if (mime.compare(0, 6, "image/") == 0) match.kind = DocumentKind::Image;
            if (match.kind != wanted) return;
        }
        auto at = std::lower_bound(results.begin(), results.end(), match,
            [](const Match &a, const Match &b) {
                // Exact names come first, then prefixes and earlier infixes.
                if (a.position != b.position) return a.position < b.position;
                if (a.key.size() != b.key.size()) return a.key.size() < b.key.size();
                return std::tie(a.key, a.kind, a.directory, a.name) < std::tie(b.key, b.kind, b.directory, b.name);
            });
        constexpr size_t limit = 50;
        if (at != results.end() && at->directory == dir && at->name == name) return;
        if (results.size() == limit && at == results.end()) return;
        // Bind the candidate to the directory actually enumerated, even when
        // the same inode is hard-linked into a replacement directory.
        if (!version.filesystem && szpont_lversion(match.path().c_str(), &match.version)) return;
        if (match.version.inode != inode || !match.current()) return;
        results.insert(at, std::move(match));
        if (results.size() > limit) results.pop_back();
    }

    using Paths = std::set<std::string>;

    static bool load_bookmarks(int fd, Paths &paths) {
        constexpr size_t limit = 128;
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
            st.st_size < 0 || size_t(st.st_size) > limit * 256) return false;
        std::string data(st.st_size, '\0');
        for (size_t pos = 0; pos < data.size();) {
            auto n = read(fd, data.data() + pos, data.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        if (data.find_first_of("\r\0", 0, 2) != data.npos) return false;
        for (size_t pos = 0, rows = 0; pos < data.size(); ++rows) {
            auto end = data.find('\n', pos);
            if (end == data.npos || end - pos >= 256 || data[pos] != '/' || rows == limit) return false;
            paths.emplace(data, pos, end - pos);
            pos = end + 1;
        }
        return true;
    }

    static void add_root(Paths &roots, std::string path) {
        while (path.size() > 1 && path.back() == '/') path.pop_back();
        if (path.size() <= 1 || path.front() != '/' || path.find("/.") != path.npos ||
            (path + '/').find("/Trash/") != path.npos) return;
        roots.insert(std::move(path));
    }

    void standard_roots(Paths &roots, const std::string &home) {
        Roots dirs{{"DOCUMENTS", "Documents"}, {"DESKTOP", "Desktop"}, {"DOWNLOAD", "Downloads"},
                   {"PICTURES", "Pictures"}, {"MUSIC", "Music"}, {"VIDEOS", "Videos"},
                   {"PUBLICSHARE", "Public"}, {"TEMPLATES", "Templates"}};
        read_dirs(dirs, "/etc/xdg/user-dirs.defaults", false);
        auto env = getenv("XDG_CONFIG_HOME");
        read_dirs(dirs, (env && *env == '/' ? std::string(env) : home + "/.config") + "/user-dirs.dirs", true);

        // HOME contributes immediate entries only. A disabled XDG directory
        // ($HOME/) must not turn into a recursive scan of the entire account.
        add_root(roots, home);
        for (auto &[type, root] : dirs) {
            if (root.empty()) continue;
            if (root == "$HOME" || root.find("$HOME/") == 0) root.replace(0, 5, home);
            else if (root == "${HOME}" || root.find("${HOME}/") == 0) root.replace(0, 7, home);
            else if (root.front() != '/') root = home + '/' + root;
            if (root.find("//") == 0) root.erase(0, 1);
            add_root(roots, std::move(root));
        }
    }

    void scan() {
        auto env = getenv("HOME");
        std::string home = env && *env == '/' ? env : "";
        while (home.size() > 1 && home.back() == '/') home.pop_back();
        Paths roots;
        if (filters_.scope != DocumentScope::Bookmarks) {
            if (home.empty()) partial = true;
            else standard_roots(roots, home);
        }
        if (!cancelled && filters_.scope != DocumentScope::Standard) {
            using namespace SzpontUI;
            ProfileRead state;
            auto pins = ProfileIO::read_profile<Paths>("bookmarks-" + std::to_string(geteuid()),
                                                       {}, load_bookmarks, &state);
            if (state != ProfileRead::Loaded && state != ProfileRead::Missing) partial = true;
            for (const auto &pin : pins) add_root(roots, pin);
        }
        if (roots.empty() && partial) { failed = true; return; }
        // An empty query lists selectable roots only, without walking their contents.
        if (query_.empty()) {
            for (const auto &root : roots) {
                if (cancelled) return;
                struct stat st{};
                if (root.size() < 256 && canonical(root) && !lstat(root.c_str(), &st) &&
                    S_ISDIR(st.st_mode) && !access(root.c_str(), R_OK | X_OK)) locations.push_back(root);
            }
            return;
        }
        if (!filters_.location.empty()) {
            // A removed bookmark or remapped XDG folder must never widen the search.
            if (!roots.count(filters_.location)) { failed = true; return; }
            roots = {filters_.location};
        }
        // Schedule each explicit root once, even when its parent cannot be listed.
        // Recursive traversal stops at these boundaries, including loose-file HOME.
        std::vector<std::string> pending(roots.begin(), roots.end());
        size_t budget = 100000;
        while (!cancelled && !pending.empty()) {
            auto dir = std::move(pending.back());
            pending.pop_back();
            if (dir.size() >= 256) { partial = true; continue; }
            if (!canonical(dir) || access(dir.c_str(), R_OK | X_OK)) {
                if (dir == filters_.location) failed = true;
                continue;
            }
            int handle = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (handle < 0) {
                if (dir == filters_.location) failed = true;
                continue;
            }
            std::unique_ptr<DIR, decltype(&closedir)> stream(fdopendir(handle), closedir);
            if (!stream) { close(handle); partial = true; continue; }
            file_version_t parent{};
            if (fversion(handle, &parent)) { partial = true; continue; }
            // Explicit roots (including bookmarks outside HOME) may never be
            // seen by readdir. Rank their own names using the opened identity.
            if (dir != home && roots.count(dir)) {
                auto slash = dir.rfind('/');
                auto container = dir.substr(0, slash ? slash : 1);
                file_version_t outer{};
                if (!szpont_lversion(container.c_str(), &outer))
                    consider(container, dir.substr(slash + 1), Match::Kind::Directory, outer, parent.inode, parent);
            }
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
                if (S_ISREG(st.st_mode)) consider(dir, name, Match::Kind::File, parent, st.st_ino);
                else if (S_ISDIR(st.st_mode) && !roots.count(path)) {
                    consider(dir, name, Match::Kind::Directory, parent, st.st_ino);
                    if (dir == home) continue;
                    if (pending.size() < 2048) pending.push_back(std::move(path));
                    else partial = true;
                }
            }
        }
    }
};

} // namespace SzpontDesktop
