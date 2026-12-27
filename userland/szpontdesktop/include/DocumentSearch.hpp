#pragma once

#include "DocumentLaunch.hpp"
#include "DocumentContentSearch.hpp"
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
#include <optional>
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
enum class DocumentKind { Any, Directory, File, Text, Image, Content };

struct DocumentFilters {
    DocumentScope scope;
    DocumentKind kind;
    std::string location;
    std::optional<off_t> min_size{}, max_size{};
    std::optional<time_t> modified_from{}, modified_before{};
    file_version_t location_version{};

    bool has_range() const { return min_size || max_size || modified_from || modified_before; }

    bool accepts(const struct stat &st) const {
        // Directory inode sizes do not measure the contents of a folder.
        if ((min_size || max_size) && !S_ISREG(st.st_mode)) return false;
        return (!min_size || st.st_size >= *min_size) && (!max_size || st.st_size <= *max_size) &&
               (!modified_from || st.st_mtime >= *modified_from) &&
               (!modified_before || st.st_mtime < *modified_before);
    }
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
        off_t size{};
        time_t modified{};
        DocumentHit hit{};

        DocumentLaunch::File file() const { return {path(), version, parent, hit.line, hit.column}; }

        // Raw path components break ties even for Unicode-equivalent names.
        bool operator<(const Match &other) const {
            if (position != other.position) return position < other.position;
            if (key.size() != other.key.size()) return key.size() < other.key.size();
            return std::tie(key, kind, directory, name) <
                   std::tie(other.key, other.kind, other.directory, other.name);
        }

        std::string path() const { return directory == "/" ? directory + name : directory + '/' + name; }

        bool current(bool open_parent = false) const {
            auto target = path();
            bool folder = kind == Kind::Directory;
            struct stat st{};
            file_version_t now{}, dir{};
            // A folder can gain or lose entries without becoming a different object.
            return canonical(target) && !lstat(target.c_str(), &st) &&
                   (folder ? S_ISDIR(st.st_mode) : S_ISREG(st.st_mode)) &&
                   (folder || (st.st_size == size && st.st_mtime == modified)) &&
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
    bool has_previous{}, has_next{};
    size_t page{1};
    std::vector<Match> results;
    std::vector<std::string> locations;
    enum class HitState { Ready, Stale, Unopened, Opened };
    struct Selection {
        std::vector<DocumentLaunch::File> files;
        // Indexed in approval order, including off-page and rejected hits.
        std::vector<HitState> states;
    };
    Selection opening;

    DocumentSearch(std::u32string query, DocumentFilters filters)
        : filters_(std::move(filters)), query_(std::move(query)) {}

    ~DocumentSearch() { if (fd >= 0) close(fd); }

    static std::shared_ptr<DocumentSearch> start(std::u32string query, DocumentFilters filters) {
        return submit(std::make_shared<DocumentSearch>(std::move(query), std::move(filters)));
    }

    std::shared_ptr<DocumentSearch> verify(std::vector<DocumentLaunch::File> files) const {
        if (files.empty()) return {};
        auto job = std::make_shared<DocumentSearch>(query_, filters_);
        job->opening.files = std::move(files);
        return submit(std::move(job));
    }

    std::shared_ptr<DocumentSearch> adjacent(bool backward) const {
        if (!done || cancelled || failed || results.empty() || !(backward ? has_previous : has_next)) return {};
        auto job = std::make_shared<DocumentSearch>(query_, filters_);
        job->backward_ = backward;
        job->boundary_ = backward ? results.front() : results.back();
        job->page = backward ? page - 1 : page + 1;
        job->has_previous = !backward;
        job->has_next = backward;
        return submit(std::move(job));
    }

private:
    static std::shared_ptr<DocumentSearch> submit(std::shared_ptr<DocumentSearch> job) {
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

    const DocumentFilters filters_;
    const std::u32string query_;
    std::optional<DocumentContentSearch> content_;
    std::optional<Match> boundary_;
    bool backward_{};

    static void *run(void *arg) {
        std::unique_ptr<std::shared_ptr<DocumentSearch>> owner(static_cast<std::shared_ptr<DocumentSearch> *>(arg));
        auto &job = **owner;
        try {
            if (!job.opening.files.empty()) {
                auto &selection = job.opening;
                selection.states.assign(selection.files.size(), HitState::Stale);
                if (job.location_current()) {
                    for (size_t i = 0; i < selection.files.size() && !job.cancelled; ++i)
                        if (position_current(selection.files[i])) selection.states[i] = HitState::Ready;
                    if (!job.cancelled && !job.location_current())
                        std::fill(selection.states.begin(), selection.states.end(), HitState::Stale);
                }
            } else {
                if (!job.location_current()) job.failed = true;
                else job.scan();
                if (!job.cancelled && !job.location_current()) job.failed = true;
            }
            if (job.backward_) {
                std::reverse(job.results.begin(), job.results.end());
                // Insertions or removals before the cursor can shift the first page.
                job.page = job.has_previous ? std::max<size_t>(2, job.page) : 1;
            }
        }
        catch (const std::bad_alloc &) { job.failed = true; }
        job.done = true;
        while (eventfd_write(job.fd, 1) < 0 && errno == EINTR) {}
        return nullptr;
    }

    static bool canonical(const std::string &path) {
        char resolved[PATH_MAX];
        return realpath(path.c_str(), resolved) && path == resolved;
    }

    bool location_current() const {
        file_version_t now{};
        return filters_.location.empty() || (!szpont_lversion(filters_.location.c_str(), &now) &&
               DocumentLaunch::same_object(now, filters_.location_version));
    }

    static bool position_current(const DocumentLaunch::File &file) {
        if (!file.line || !file.column) return false;
        auto slash = file.path.rfind('/');
        auto directory = file.path.substr(0, slash ? slash : 1);
        file_version_t now{}, parent{};
        return canonical(file.path) && !access(file.path.c_str(), R_OK) &&
               !szpont_lversion(file.path.c_str(), &now) && DocumentLaunch::same_object(now, file.version) &&
               now.changes == file.version.changes && !szpont_lversion(directory.c_str(), &parent) &&
               DocumentLaunch::same_object(parent, file.parent);
    }

    bool search_content(Match &match) {
        if (match.size <= 0) return false;
        if (size_t(match.size) > DocumentContentSearch::max_bytes) { partial = true; return false; }
        int fd = open(match.path().c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
        if (fd < 0) { partial = true; return false; }
        struct Handle { int fd; ~Handle() { close(fd); } } handle{fd};
        struct stat st{};
        file_version_t version{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size != match.size ||
            fversion(fd, &version) || !DocumentLaunch::same_object(version, match.version) ||
            version.changes != match.version.changes) { partial = true; return false; }
        match.hit = content_->find(fd, match.size, cancelled, partial);
        return !cancelled && match.hit.line;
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
                  const file_version_t &parent, const struct stat &st, file_version_t version = {}) {
        if (!filters_.accepts(st)) return;
        const auto inode = st.st_ino;
        const auto wanted = filters_.kind;
        if (wanted != DocumentKind::Any && (kind == DocumentKind::Directory) != (wanted == DocumentKind::Directory))
            return;
        auto key = search_key(name);
        auto pos = content_ ? 0 : key.find(query_);
        if (pos == key.npos) return;
        Match match{kind, dir, name, std::move(key), pos, version, parent, st.st_size, st.st_mtime};
        if (content_ || wanted == DocumentKind::Text || wanted == DocumentKind::Image) {
            // Pin the version before probing; current() verifies it again after the read.
            auto path = match.path();
            if (szpont_lversion(path.c_str(), &match.version) || match.version.inode != inode) {
                partial = true;
                return;
            }
            int error;
            auto mime = XdgRegistry::document_type(name, path, error);
            if (error) { partial = true; return; }
            if (mime == "text/plain" || XdgRegistry::document_parent(mime) == "text/plain")
                match.kind = DocumentKind::Text;
            else if (mime.compare(0, 6, "image/") == 0) match.kind = DocumentKind::Image;
            if (content_) {
                if (match.kind != DocumentKind::Text || !search_content(match)) return;
            } else if (match.kind != wanted) return;
        }
        // Keep only the nearest page on the requested side of the exclusive
        // cursor. A backwards scan ranks in reverse until publication.
        auto before = [this](const Match &a, const Match &b) { return backward_ ? b < a : a < b; };
        if (boundary_ && !before(*boundary_, match)) return;
        auto at = std::lower_bound(results.begin(), results.end(), match, before);
        constexpr size_t limit = 50;
        if (at != results.end() && at->directory == dir && at->name == name) return;
        bool &more = backward_ ? has_previous : has_next;
        if (more && at == results.end()) return;
        // Bind the candidate to the directory actually enumerated, even when
        // the same inode is hard-linked into a replacement directory.
        if ((!match.version.filesystem && szpont_lversion(match.path().c_str(), &match.version)) ||
            match.version.inode != inode || !match.current()) { partial = true; return; }
        if (results.size() == limit) {
            more = true;
            if (at == results.end()) return;
        }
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

public:
    // Resolve portable identifiers and picker candidates with the same rules as scan().
    struct AccountRoots {
        Roots named;
        Paths standard, bookmarks;
        bool includes(DocumentScope scope, const std::string &path) const {
            return (scope != DocumentScope::Bookmarks && standard.count(path)) ||
                   (scope != DocumentScope::Standard && bookmarks.count(path));
        }
    };

    static AccountRoots account_roots() {
        AccountRoots out;
        for (auto scope : {DocumentScope::Standard, DocumentScope::Bookmarks}) {
            DocumentSearch picker({}, {scope, DocumentKind::Any, {}});
            picker.scan(&out.named);
            auto &paths = scope == DocumentScope::Standard ? out.standard : out.bookmarks;
            paths.insert(picker.locations.begin(), picker.locations.end());
        }
        return out;
    }

private:
    void standard_roots(Paths &roots, const std::string &home, Roots *named) {
        Roots dirs{{"DOCUMENTS", "Documents"}, {"DESKTOP", "Desktop"}, {"DOWNLOAD", "Downloads"},
                   {"PICTURES", "Pictures"}, {"MUSIC", "Music"}, {"VIDEOS", "Videos"},
                   {"PUBLICSHARE", "Public"}, {"TEMPLATES", "Templates"}};
        read_dirs(dirs, "/etc/xdg/user-dirs.defaults", false);
        auto env = getenv("XDG_CONFIG_HOME");
        read_dirs(dirs, (env && *env == '/' ? std::string(env) : home + "/.config") + "/user-dirs.dirs", true);

        // HOME contributes immediate entries only. A disabled XDG directory
        // ($HOME/) must not turn into a recursive scan of the entire account.
        add_root(roots, home);
        if (named) (*named)["HOME"] = home;
        for (auto &[type, root] : dirs) {
            if (named) (*named)[type] = {};
            if (root.empty()) continue;
            if (root == "$HOME" || root.find("$HOME/") == 0) root.replace(0, 5, home);
            else if (root == "${HOME}" || root.find("${HOME}/") == 0) root.replace(0, 7, home);
            else if (root.front() != '/') root = home + '/' + root;
            if (root.find("//") == 0) root.erase(0, 1);
            while (root.size() > 1 && root.back() == '/') root.pop_back();
            if (named && root != home) (*named)[type] = root;
            add_root(roots, std::move(root));
        }
    }

    void scan(Roots *named = nullptr) {
        auto env = getenv("HOME");
        std::string home = env && *env == '/' ? env : "";
        while (home.size() > 1 && home.back() == '/') home.pop_back();
        Paths roots;
        if (filters_.scope != DocumentScope::Bookmarks) {
            if (home.empty()) partial = true;
            else standard_roots(roots, home, named);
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
        // The location picker submits neither a name nor a metadata range.
        if (query_.empty() && !filters_.has_range()) {
            for (const auto &root : roots) {
                if (cancelled) return;
                struct stat st{};
                if (root.size() < 256 && canonical(root) && !lstat(root.c_str(), &st) &&
                    S_ISDIR(st.st_mode) && !access(root.c_str(), R_OK | X_OK)) locations.push_back(root);
            }
            return;
        }
        if (filters_.kind == DocumentKind::Content) {
            if (query_.empty() || query_.size() > DocumentContentSearch::max_query) { failed = true; return; }
            content_.emplace(query_);
        }
        if (!filters_.location.empty()) {
            // A removed bookmark or remapped XDG folder must never widen the search.
            if (!roots.count(filters_.location)) { failed = true; return; }
            roots = {filters_.location};
        }
        // Schedule each explicit root once, even when its parent cannot be listed.
        // Recursive traversal stops at these boundaries, including loose-file HOME.
        // Depth is bounded by the pathname limit. Keep one stream per level
        // rather than dropping siblings in wide trees or capping entry count.
        using Stream = std::unique_ptr<DIR, decltype(&closedir)>;
        struct Level { std::string path; Stream stream; file_version_t parent; };
        std::vector<Level> stack;
        auto descend = [&](const std::string &dir) {
            if (dir.size() >= 256) { partial = true; return; }
            errno = 0;
            if (!canonical(dir) || access(dir.c_str(), R_OK | X_OK)) {
                if (dir == filters_.location) failed = true;
                else if (errno != ENOENT || !roots.count(dir)) partial = true;
                return;
            }
            int handle = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
            if (handle < 0) {
                if (dir == filters_.location) failed = true;
                else partial = true;
                return;
            }
            Stream stream(fdopendir(handle), closedir);
            if (!stream) { close(handle); partial = true; return; }
            file_version_t parent{};
            if (fversion(handle, &parent)) { partial = true; return; }
            // Explicit roots (including bookmarks outside HOME) may never be
            // seen by readdir. Rank their own names using the opened identity.
            if (dir != home && roots.count(dir)) {
                auto slash = dir.rfind('/');
                auto container = dir.substr(0, slash ? slash : 1);
                file_version_t outer{};
                struct stat st{};
                if (!fstat(handle, &st) && !szpont_lversion(container.c_str(), &outer))
                    consider(container, dir.substr(slash + 1), Match::Kind::Directory, outer, st, parent);
                else partial = true;
            }
            stack.push_back({dir, std::move(stream), parent});
        };
        for (const auto &root : roots) {
            if (cancelled) return;
            descend(root);
            while (!cancelled && !stack.empty()) {
                const auto &[dir, stream, parent] = stack.back();
                errno = 0;
                auto *entry = readdir(stream.get());
                if (!entry) {
                    if (errno) partial = true;
                    stack.pop_back();
                    continue;
                }
                std::string name = entry->d_name;
                if (name.empty() || name.front() == '.' || name == "Trash") continue;
                auto path = dir + '/' + name;
                struct stat st{};
                // The kernel's version lookup takes a 256-byte pathname.
                if (path.size() >= 256) { partial = true; continue; }
                if (lstat(path.c_str(), &st)) { partial = true; continue; }
                if (S_ISREG(st.st_mode)) consider(dir, name, Match::Kind::File, parent, st);
                else if (S_ISDIR(st.st_mode) && !roots.count(path)) {
                    consider(dir, name, Match::Kind::Directory, parent, st);
                    if (dir != home) descend(path);
                }
            }
        }
    }
};

} // namespace SzpontDesktop
