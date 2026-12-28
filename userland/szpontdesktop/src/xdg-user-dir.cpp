#include "xdg-utils.h"
extern "C" {
#include "xdg-user-dir-lookup.h"
}
#include <cerrno>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <map>
#include <string>
#include <strings.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/file.h>
#include <unistd.h>

namespace {
int canonicalize(int argc, char **argv) {
    bool options = true;
    int status = 0;
    for (int i = 1; i < argc; ++i) {
        if (options && !strcmp(argv[i], "--")) { options = false; continue; }
        if (options && !strcmp(argv[i], XDG_BACKEND_OPTION)) { puts("libc"); continue; }
        if (options && argv[i][0] == '-') return XDG_SYNTAX;
        char *path = realpath(argv[i], nullptr);
        if (!path) { printf("xdg-realpath: %s: %s\n", argv[i], strerror(errno)); status = XDG_FILE_MISSING; continue; }
        int result = puts(path);
        free(path);
        if (result < 0) return XDG_OPERATION_FAILED;
    }
    return status;
}

using Settings = std::map<std::string, std::string>;
using std::string;
constexpr size_t journalLimit = 16 * 1024 * 1024;

struct Descriptor {
    int fd;
    ~Descriptor() { if (fd >= 0) close(fd); }
};

string trim(const string &s) {
    auto start = s.find_first_not_of(" \t\r");
    return start == string::npos ? string{} : s.substr(start, s.find_last_not_of(" \t\r") - start + 1);
}

bool name_ok(const string &key) {
    return !key.empty() && key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_") == string::npos;
}

bool problem(const string &path, int error) {
    fprintf(stderr, "xdg-user-dirs-update: %s: %s\n", path.c_str(),
            error == ELOOP ? "symbolic link refused" : strerror(error));
    return false;
}

bool read_settings(const std::string &path, Settings &values) {
    struct stat st{};
    if (lstat(path.c_str(), &st)) return errno == ENOENT || problem(path, errno);
    if (!S_ISREG(st.st_mode) || st.st_size > 65536) return problem(path, S_ISLNK(st.st_mode) ? ELOOP : EINVAL);
    FILE *file = fopen(path.c_str(), "r");
    if (!file) return problem(path, errno);
    char line[512];
    bool valid = true;
    while (fgets(line, sizeof(line), file)) {
        if (!strchr(line, '\n') && !feof(file)) { valid = false; break; }
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq) continue;
        *eq++ = 0;
        auto key = trim(line);
        if (!key.empty() && key.front() != '#') values[key] = trim(eq);
    }
    valid = valid && !ferror(file);
    if (fclose(file)) return problem(path, errno);
    return valid || problem(path, EINVAL);
}

bool absolute(const string &path) {
    if (path.empty() || path.front() != '/' || path.size() >= 256) return false;
    for (unsigned char c : path) if (c < 32 || c == 127) return false;
    auto parts = path + '/';
    return parts.find("/../") == string::npos && parts.find("/./") == string::npos &&
           path.find("//") == string::npos;
}

string strip_slash(string path) {
    while (path.size() > 1 && path.back() == '/') path.pop_back();
    return path;
}

// Check each component, including ancestors of directories that already exist.
int directory(const string &path, bool create, bool private_dir = false) {
    if (!absolute(path)) return EINVAL;
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    Descriptor parent{open("/", flags)};
    if (parent.fd < 0) return errno;
    struct stat st{};
    for (size_t i = 1; i < path.size();) {
        auto end = path.find('/', i);
        auto part = path.substr(i, end - i);
        if (fstatat(parent.fd, part.c_str(), &st, AT_SYMLINK_NOFOLLOW)) {
            if (errno != ENOENT || !create) return errno;
            if (mkdirat(parent.fd, part.c_str(), 0700) && errno != EEXIST) return errno;
            if (fstatat(parent.fd, part.c_str(), &st, AT_SYMLINK_NOFOLLOW)) return errno;
        }
        if (S_ISLNK(st.st_mode)) return ELOOP;
        if (!S_ISDIR(st.st_mode)) return ENOTDIR;
        int child = openat(parent.fd, part.c_str(), flags);
        if (child < 0) return errno;
        close(parent.fd);
        parent.fd = child;
        if (end == string::npos) break;
        i = end + 1;
    }
    if (fstat(parent.fd, &st)) return errno;
    if (private_dir && (st.st_uid != geteuid() || (st.st_mode & 0022))) return EACCES;
    return access(path.c_str(), R_OK | X_OK) ? errno : 0;
}

struct Entry {
    string path;
    size_t begin{}, end{};
};

struct Profile {
    string data;
    file_version_t version{};
    std::map<string, Entry> entries;

    bool load(const string &file, const string &home, bool journal = false) {
        const size_t limit = journal ? journalLimit : 65536;
        Descriptor input{open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC)};
        if (input.fd < 0) return errno == ENOENT || problem(file, errno);
        struct stat st{};
        if (fversion(input.fd, &version) || fstat(input.fd, &st)) return problem(file, errno);
        if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_uid != geteuid() || (st.st_mode & 0022))
            return problem(file, EPERM);
        if (size_t(st.st_size) > limit) return problem(file, EFBIG);
        char block[4096];
        for (;;) {
            auto n = read(input.fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) return problem(file, errno);
            if (!n) break;
            if (data.size() + n > limit) return problem(file, EFBIG);
            if (memchr(block, 0, n)) return problem(file, EINVAL);
            data.append(block, n);
        }
        file_version_t after{};
        if (szpont_lversion(file.c_str(), &after)) return problem(file, errno);
        if (memcmp(&version, &after, sizeof(after)) || data.size() != size_t(st.st_size))
            return problem(file, EAGAIN);
        if (!journal) index(home);
        return true;
    }

    void index(const string &home) {
        entries.clear();
        for (size_t pos = 0; pos < data.size();) {
            auto end = data.find('\n', pos);
            auto line = data.substr(pos, end - pos);
            parse(line, pos, home);
            pos += line.size() + 1;
        }
    }

    // Keep byte offsets for the last assignment (the freedesktop lookup winner).
    // Invalid assignments still reserve their keys; never silently reset them.
    void parse(const string &line, size_t pos, const string &home) {
        auto eq = line.find('=');
        if (eq == string::npos) return;
        auto key = trim(line.substr(0, eq));
        if (key.size() <= 8 || key.compare(0, 4, "XDG_") || key.compare(key.size()-4, 4, "_DIR")) return;
        auto name = key.substr(4, key.size()-8);
        if (!name_ok(name)) return;
        auto &entry = entries[name];
        entry = {};
        auto start = line.find_first_not_of(" \t", eq + 1);
        if (start == string::npos || line[start] != '"') return;
        string value;
        size_t i = start + 1;
        if (!line.compare(i, 8, "${HOME}/") || !line.compare(i, 8, "${HOME}\"")) {
            value = home;
            i += 7;
        } else if (!line.compare(i, 6, "$HOME/") || !line.compare(i, 6, "$HOME\"")) {
            value = home;
            i += 5;
        }
        for (; i < line.size() && line[i] != '"'; ++i) {
            if (line[i] == '$' || line[i] == '`') return;
            if (line[i] == '\\' && (++i == line.size() || !strchr("\\\"$`", line[i]))) return;
            value += line[i];
        }
        if (i == line.size()) return;
        auto tail = trim(line.substr(i + 1));
        if (!tail.empty() && tail.front() != '#') return;
        entry = {strip_slash(value), pos + start, pos + i + 1};
    }

    static string quote(const string &path, const string &home) {
        string value = "\"";
        size_t start = 0;
        if (path == home || !path.compare(0, home.size() + 1, home + '/')) {
            value += "$HOME/";
            start = home.size() + 1;
        }
        for (size_t i = start; i < path.size(); ++i) {
            if (strchr("\\\"$`", path[i])) value += '\\';
            value += path[i];
        }
        value += '"';
        return value;
    }

    bool assign(const Settings &paths, const string &home) {
        // Splice in file order using only offsets into the original image.
        std::map<size_t, std::pair<size_t, string>> edits;
        string extra;
        for (const auto &[name, path] : paths) {
            auto value = quote(path, home);
            auto it = entries.find(name);
            if (it == entries.end()) {
                if (name.size() + 9 + value.size() > 510) return problem(name, EFBIG);
                extra += "XDG_" + name + "_DIR=" + value + '\n';
                continue;
            }
            const auto &e = it->second;
            if (!e.end) return problem(name, EINVAL);
            auto line = data.rfind('\n', e.begin);
            if (e.begin - (line == string::npos ? 0 : line + 1) + value.size() > 510)
                return problem(name, EFBIG);
            edits.emplace(e.begin, std::make_pair(e.end, value));
        }
        string image;
        size_t pos = 0;
        for (const auto &[begin, edit] : edits) {
            image.append(data, pos, begin - pos);
            image += edit.second;
            pos = edit.first;
        }
        image.append(data, pos, string::npos);
        if (!extra.empty() && !image.empty() && image.back() != '\n') image += '\n';
        image += extra;
        if (image.size() > 65536) return problem("user-dirs.dirs", EFBIG);
        data.swap(image);
        index(home);
        return true;
    }
};

int sync_fd(int fd) {
    while (fsync(fd)) if (errno != EINTR) return errno;
    return 0;
}

bool stage(const string &config, const string &data, string &tmp, file_version_t &staged) {
    tmp = config + "/.user-dirs.XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return problem(tmp, errno);
    int error = 0;
    for (size_t offset = 0; offset < data.size();) {
        ssize_t n = write(fd, data.data() + offset, data.size() - offset);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) { error = n ? errno : EIO; break; }
        offset += n;
    }
    struct stat st{};
    if (!error && fstat(fd, &st)) error = errno;
    if (!error && size_t(st.st_size) != data.size()) error = EIO;
    if (!error) error = sync_fd(fd);
    if (fversion(fd, &staged) && !error) error = errno;
    if (close(fd) && !error) error = errno;
    if (!error) return true;
    if (staged.filesystem) szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr);
    return problem(tmp, error);
}

bool publish(const string &config, int dir, const Profile &profile) {
    auto file = config + "/user-dirs.dirs";
    string tmp;
    file_version_t staged{};
    if (!stage(config, profile.data, tmp, staged)) return false;
    int error = 0;
    // Retry unrelated namespace activity, never refresh the destination token.
    for (int attempt = 0; attempt < 5; ++attempt) {
        auto epoch = szpont_tree_epoch();
        file_version_t parent{};
        if (fversion(dir, &parent)) { error = errno; break; }
        if (!szpont_publish_sibling(tmp.c_str(), file.c_str(), &staged,
                profile.version.filesystem ? &profile.version : nullptr, &parent, epoch)) {
            if (int rc = sync_fd(dir)) return problem(file + " published but directory sync failed", rc);
            return true;
        }
        error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) break;
    }
    if (staged.filesystem) szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr);
    return problem(error == EAGAIN || error == EEXIST ? file + " changed concurrently" : file, error);
}

struct Request {
    bool inspect{}, force{}, move{}, retarget{}, preview{}, resume{}, rollback{}, status{}, tsv{};
    string name, path;
};

bool same(const file_version_t &a, const file_version_t &b, bool exact = true) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation && (!exact || a.changes == b.changes);
}

string parent_of(const string &path) {
    auto slash = path.rfind('/');
    return slash ? path.substr(0, slash) : "/";
}

bool contains(const string &root, const string &path) {
    return root == "/" || root == path || !path.compare(0, root.size() + 1, root + '/');
}

#include "UserDirectoryCopyJournal.hpp"

// The tree's location and the version installed at user-dirs.dirs are the
// two commit points, so no phase flag can lag a rename.
struct Migration {
    string name, from, to, tmp;
    Settings suffixes;
    bool legacy{};
    CopyJournal copy;
    file_version_t tree{}, sourceParent{}, targetParent{}, account{}, configDir{}, before{}, after{};

    bool report(const char *state, bool tsv) const {
        // absolute() and name_ok() exclude tabs and record separators.
        if (tsv) {
            if (printf("state\t%s\t%s\n", state, name.c_str()) < 0) return false;
        } else if (strcmp(state, "preview") && printf("%s: %s\n", name.c_str(), state) < 0) return false;
        for (const auto &[key, suffix] : suffixes)
            if (printf(tsv ? "change\t%s\t%s\t%s\n" : "%s\t%s -> %s\n", key.c_str(),
                       (from + suffix).c_str(), (to + suffix).c_str()) < 0) return false;
        return !fflush(stdout);
    }

    string encode() const {
        const char *magic = !copy.retired.empty() ? "xdg-user-dirs-move-v4\n" :
                            copy.active ? "xdg-user-dirs-move-v3\n" : "xdg-user-dirs-move-v2\n";
        string text = magic + name + '\n' + from + '\n' + to + '\n' + tmp + '\n';
        for (auto v : {tree, sourceParent, targetParent, account, configDir, before, after})
            for (auto n : {v.filesystem, v.inode, v.generation, v.changes}) text += std::to_string(n) + '\n';
        text += std::to_string(suffixes.size()) + '\n';
        for (const auto &[key, suffix] : suffixes) text += key + '\t' + suffix + '\n';
        if (copy.active) copy.append(text);
        return text;
    }

    bool decode(const string &text, const string &config) {
        size_t pos = 0;
        auto line = [&]() {
            size_t end = text.find('\n', pos);
            if (end == string::npos) return string{};
            auto value = text.substr(pos, end - pos);
            pos = end + 1;
            return value;
        };
        auto magic = line();
        legacy = magic == "xdg-user-dirs-move-v1";
        bool redirected = magic == "xdg-user-dirs-move-v4";
        copy.active = redirected || magic == "xdg-user-dirs-move-v3";
        if (!legacy && !copy.active && magic != "xdg-user-dirs-move-v2") return false;
        name = line(); from = line(); to = line(); tmp = line();
        auto prefix = config + "/.user-dirs.";
        if (!absolute(tmp) || tmp.size() != prefix.size() + 6 || tmp.compare(0, prefix.size(), prefix) ||
            parent_of(tmp) != config || tmp == from || tmp == to) return false;
        for (auto v : {&tree, &sourceParent, &targetParent, &account, &configDir, &before, &after}) {
            for (auto n : {&v->filesystem, &v->inode, &v->generation, &v->changes}) {
                auto value = line();
                if (value.empty() || value.size() > 20) return false;
                errno = 0;
                *n = strtoul(value.c_str(), nullptr, 10);
                if (errno || std::to_string(*n) != value) return false;
            }
            if (!v->filesystem) return false;
        }
        if (legacy) suffixes[name] = "";
        else {
            auto count = line();
            while (pos < text.size() && count != std::to_string(suffixes.size())) {
                auto row = line();
                auto tab = row.find('\t');
                if (tab == string::npos || !name_ok(row.substr(0, tab))) return false;
                auto suffix = row.substr(tab + 1);
                if ((!suffix.empty() && (suffix.front() != '/' || suffix.back() == '/')) ||
                    !absolute(from + suffix) || !absolute(to + suffix) ||
                    !suffixes.emplace(row.substr(0, tab), suffix).second) return false;
            }
            if (count != std::to_string(suffixes.size()) || !suffixes.count(name) || !suffixes.at(name).empty()) return false;
        }
        if (copy.active && !copy.decode(text, pos, from, to, tree, targetParent, tmp, redirected)) return false;
        return pos == text.size() && !same(before, after, false);
    }
};

#include "UserDirectoryMigration.hpp"

bool migrate(const string &home, const string &config, int dir, const string &journal,
             Profile &profile, const Request &request) {
    Migration m;
    Profile record;
    const string file = config + "/user-dirs.dirs";
    if (journal.size() >= 256 || home.size() + 18 >= 256) return problem(home, ENAMETOOLONG);
    if (int rc = directory(home, false, true)) return problem(home, rc);
    if (request.move) {
        auto it = profile.entries.find(request.name);
        if (it == profile.entries.end()) return problem(request.name, ENOENT);
        m.name = request.name; m.from = it->second.path; m.to = request.path;
        m.before = profile.version;
    } else {
        if (!record.load(journal, home, true)) return false;
        if (!record.version.filesystem && request.status)
            return puts(request.tsv ? "state\tidle" : "idle") >= 0 && !fflush(stdout);
        if (!record.version.filesystem) return problem(journal, ENOENT);
        if (!m.decode(record.data, config)) return problem(journal, EINVAL);
    }
    if (!name_ok(m.name) || !absolute(m.from) || !absolute(m.to) ||
        strip_slash(m.from) != m.from || strip_slash(m.to) != m.to ||
        contains(m.from, home) || contains(m.to, home) || contains(m.from, config) ||
        contains(m.to, config) || contains(m.from, m.to) || contains(m.to, m.from) ||
        m.to == journal || m.from == journal)
        return problem("unsafe migration paths", EINVAL);

    const bool committed = same(profile.version, m.after);
    if (request.retarget) {
        if (committed) return problem("profile already committed; use --resume", EPERM);
        if (!m.copy.active) return problem("no copy manifest for retarget", ENOTSUP);
        if (!request.name.empty() && request.name != m.name) return problem(request.name, EINVAL);
    }
    // A v1 staged image only changed its primary key. Never reinterpret it
    // using new migration rules during recovery.
    if (!committed && !m.legacy) {
        Settings related;
        for (const auto &[key, entry] : profile.entries) {
            if (!contains(m.from, entry.path)) continue;
            auto suffix = entry.path.substr(m.from.size());
            if (!absolute(entry.path) || !absolute(m.to + suffix)) return problem(key, EINVAL);
            related.emplace(key, suffix);
        }
        if (request.move) m.suffixes.swap(related);
        else if (m.suffixes != related) return problem(file + " changed assignments", EAGAIN);
    }
    auto matches = [&](const Profile &image, const string &base) {
        for (const auto &[key, suffix] : m.suffixes) {
            auto entry = image.entries.find(key);
            if (entry == image.entries.end() || entry->second.path != base + suffix) return false;
        }
        return true;
    };
    // Rollback can tolerate unrelated edits; it never publishes a profile.
    if ((!committed && !request.rollback && !same(profile.version, m.before)) ||
        !matches(profile, committed ? m.to : m.from)) return problem(file + " changed concurrently", EAGAIN);
    if (committed && request.rollback) return problem("profile already committed; use --resume", EPERM);
    if (!committed && !request.rollback) {
        Settings paths;
        for (const auto &[key, suffix] : m.suffixes) paths.emplace(key, m.to + suffix);
        if (!profile.assign(paths, home)) return false;
    }

    const auto src = parent_of(m.from), dst = parent_of(request.retarget ? request.path : m.to);
    constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    Descriptor root{open(home.c_str(), flags)}, left{open(src.c_str(), flags)}, right{open(dst.c_str(), flags)};
    auto bind = [&](const string &path, int fd, file_version_t &id, bool fresh = false) {
        if (int rc = directory(path, false, path == home || path == config)) return problem(path, rc);
        file_version_t live{};
        if (fd < 0 || fversion(fd, &live)) return problem(path, fd < 0 ? ENOENT : errno);
        if (request.move || fresh) id = live;
        return same(id, live, false) || problem(path + " replaced", EAGAIN);
    };
    const auto priorParent = m.targetParent;
    if (!bind(home, root.fd, m.account) || !bind(config, dir, m.configDir) ||
        !bind(src, left.fd, m.sourceParent) || !bind(dst, right.fd, m.targetParent, request.retarget)) return false;
    if (m.sourceParent.filesystem != m.targetParent.filesystem || !m.copy.retired.empty() || request.retarget) {
        if (!request.move && !m.copy.active) return problem(journal, EINVAL);
        if (flock(root.fd, LOCK_EX | LOCK_NB)) return problem(journal, errno);
        return migrate_copy(m, request, profile, record, home, config, journal, root.fd, dir,
                            left.fd, right.fd, committed, priorParent);
    }
    if (m.copy.active) return problem(journal, EINVAL);

    bool moved = false;
    struct stat st{};
    if (lstat(m.from.c_str(), &st)) {
        if (errno != ENOENT || request.move) return problem(m.from, errno);
        moved = true;
    }
    if (committed && !moved) return problem(m.from, EEXIST);
    if (request.move) {
        if (int rc = directory(m.from, false)) return problem(m.from, rc);
        if (szpont_lversion(m.from.c_str(), &m.tree)) return problem(m.from, errno);
        if (m.tree.filesystem != m.sourceParent.filesystem) return problem(m.from, EXDEV);
        if (access(src.c_str(), W_OK) || access(dst.c_str(), W_OK)) return problem("migration parents", errno);
    }
    auto sync = [](int fd, const string &path) {
        int rc = sync_fd(fd);
        return !rc || problem(path, rc);
    };
    auto check = [](const string &path, const file_version_t &expected, bool exact = true) {
        file_version_t live{};
        if (szpont_lversion(path.c_str(), &live)) return problem(path, errno);
        return same(live, expected, exact) || problem(path + " changed concurrently", EAGAIN);
    };
    auto absent = [](const string &path) {
        struct stat info{};
        if (!lstat(path.c_str(), &info)) return problem(path, S_ISLNK(info.st_mode) ? ELOOP : EEXIST);
        return errno == ENOENT || problem(path, errno);
    };
    bool installed = committed;
    auto validate = [&]() {
        const auto &live = moved ? m.to : m.from;
        for (auto path : {&home, &config, &src, &dst, &live})
            if (int rc = directory(*path, false, *path == home || *path == config)) return problem(*path, rc);
        return check(home, m.account, false) && check(config, m.configDir, false) &&
               check(src, m.sourceParent, false) && check(dst, m.targetParent, false) &&
               check(live, m.tree, false) && ((!moved && request.rollback) || absent(moved ? m.from : m.to)) &&
               check(file, installed ? m.after : profile.version) &&
               (installed || !m.after.filesystem || check(m.tmp, m.after)) &&
               (record.version.filesystem ? check(journal, record.version) : absent(journal));
    };
    // Take the epoch BEFORE checking all names. Retry only namespace churn;
    // never adopt replacement objects or refresh the saved profile version.
    auto guarded = [&](const string &label, auto operation) {
        for (int attempt = 0; attempt < 6; ++attempt) {
            auto epoch = szpont_tree_epoch();
            if (!validate()) return false;
            if (epoch != szpont_tree_epoch()) continue;
            if (!operation(epoch)) return true;
            int rc = errno;
            if (rc != EAGAIN || epoch == szpont_tree_epoch()) return problem(label, rc);
        }
        return problem(label, EAGAIN);
    };
    if (request.move) {
        if (!validate()) return false;
        if (request.preview) return m.report("preview", request.tsv);
        if (!stage(config, profile.data, m.tmp, m.after)) return false;
        string temp;
        file_version_t token{};
        if (!sync(dir, config) || !stage(home, m.encode(), temp, token) ||
            !guarded(journal, [&](unsigned long epoch) {
                file_version_t parent{};
                if (fversion(root.fd, &parent)) return -1;
                return szpont_publish_sibling(temp.c_str(), journal.c_str(), &token, nullptr, &parent, epoch);
            })) {
            if (token.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &token, nullptr);
            szpont_publish_file(m.tmp.c_str(), nullptr, 0, &m.after, nullptr);
            return false;
        }
        record.version = token;
    } else if (!committed) {
        Profile staged;
        if (!staged.load(m.tmp, home)) return false;
        if (!same(staged.version, m.after) || !matches(staged, m.to) || (!request.rollback && staged.data != profile.data))
            return problem(m.tmp, EAGAIN);
    }
    if (request.status) {
        auto epoch = szpont_tree_epoch();
        if (!validate() || epoch != szpont_tree_epoch()) return false;
        return m.report(committed ? "committed" : moved ? "moved" : "prepared", request.tsv);
    }
    if (!sync(root.fd, home)) return false;
    if (request.rollback ? moved : !moved) {
        const auto &oldPath = moved ? m.to : m.from, &newPath = moved ? m.from : m.to;
        if (!guarded(newPath, [&](unsigned long epoch) {
            file_version_t tree{}, parent{};
            if (szpont_lversion(oldPath.c_str(), &tree) || fversion(moved ? left.fd : right.fd, &parent)) return -1;
            if (!same(tree, m.tree, false)) { errno = EAGAIN; return -1; }
            return szpont_publish_tree(oldPath.c_str(), newPath.c_str(), &tree, &parent, epoch);
        })) return false;
        moved = !moved;
    }
    if (!sync(left.fd, src) || !sync(right.fd, dst)) return false;
    if (!installed && !request.rollback) {
        if (!guarded(file, [&](unsigned long epoch) {
            file_version_t parent{};
            if (fversion(dir, &parent)) return -1;
            return szpont_publish_sibling(m.tmp.c_str(), file.c_str(), &m.after, &m.before, &parent, epoch);
        })) return false;
        installed = true;
    }
    if (!sync(dir, config) || !guarded(journal, [&](unsigned long epoch) {
        file_version_t parent{};
        if (fversion(root.fd, &parent)) return -1;
        return szpont_publish_sibling(journal.c_str(), nullptr, &record.version, nullptr, &parent, epoch);
    }) || !sync(root.fd, home)) return false;
    if (request.rollback) {
        if (szpont_publish_file(m.tmp.c_str(), nullptr, 0, &m.after, nullptr)) return problem(m.tmp, errno);
        return sync(dir, config);
    }
    return true;
}

bool initialize(const string &home, const string &config, const Request &request = {}) {
    if (!absolute(home) || !absolute(config) || config.size() + 18 >= 256) return problem(config, EINVAL);
    int status = directory(config, false, true);
    if (status && status != ENOENT) return problem(config, status);
    const string journal = home + "/.xdg-user-dirs.move";
    if (request.status) {
        Descriptor dir{open(config.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
        Profile profile;
        if (profile.load(config + "/user-dirs.dirs", home) && migrate(home, config, dir.fd, journal, profile, request))
            return true;
        if (request.tsv) puts("state\tconflict");
        return false;
    }
    Settings defaults, options;
    const char *dirs = getenv("XDG_CONFIG_DIRS");
    std::string roots = dirs && *dirs ? dirs : "/etc/xdg";
    for (;;) {
        auto split = roots.rfind(':');
        auto dir = roots.substr(split == roots.npos ? 0 : split + 1);
        if (!dir.empty() && dir.front() == '/' &&
            (!read_settings(dir + "/user-dirs.conf", options) ||
             !read_settings(dir + "/user-dirs.defaults", defaults))) return false;
        if (split == roots.npos) break;
        roots.resize(split);
    }
    if (!read_settings(config + "/user-dirs.conf", options)) return false;
    bool disabled = !strcasecmp(options["enabled"].c_str(), "false") || options["enabled"] == "0";
    const bool migration = request.move || request.retarget || request.resume || request.rollback;
    if (disabled && !request.inspect && !request.rollback)
        return (!migration && request.name.empty()) || problem("updates disabled by user-dirs.conf", EPERM);
    if (!migration && !request.inspect && journal.size() < 256) {
        struct stat st{};
        if (!lstat(journal.c_str(), &st)) return problem("pending migration: use --resume or --rollback", EBUSY);
        if (errno != ENOENT) return problem(journal, errno);
    }
    if (migration && status) return problem(config, status);
    if (!request.inspect && status == ENOENT) {
        if (int rc = directory(config, true, true)) return problem(config, rc);
    }
    Descriptor dir{open(config.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (dir.fd < 0 && !(request.inspect && errno == ENOENT)) return problem(config, errno);
    Profile profile;
    auto file = config + "/user-dirs.dirs";
    if (!profile.load(file, home)) return false;
    if (migration) return migrate(home, config, dir.fd, journal, profile, request);
    if (request.inspect) {
        if (printf("%s (updates %s)\n", file.c_str(), disabled ? "disabled" : "enabled") < 0) return false;
        for (const auto &[name, entry] : profile.entries) {
            int rc = directory(entry.path, false);
            const char *state = entry.path == home ? "disabled" : !rc ? "ready" :
                rc == ENOENT ? "missing" : rc == ELOOP ? "symbolic link" :
                rc == EINVAL ? "invalid" : strerror(rc);
            if (printf("%s\t%s\t%s\n", name.c_str(), state, rc == EINVAL ? "-" : entry.path.c_str()) < 0) return false;
        }
        for (const auto &[name, value] : defaults)
            if (!profile.entries.count(name) && printf("%s\tunconfigured\t%s/%s\n", name.c_str(), home.c_str(), value.c_str()) < 0)
                return false;
        return !fflush(stdout);
    }
    if (!request.name.empty()) {
        if (!profile.assign({{request.name, request.path}}, home)) return false;
        if (request.path != home) {
            if (int rc = directory(request.path, true)) return problem(request.path, rc);
        }
        return publish(config, dir.fd, profile);
    }

    Settings additions;
    bool healthy = true;
    for (const auto &[name, value] : defaults) {
        auto fallback = strip_slash(home + '/' + value);
        if (!name_ok(name) || value.empty() || value.front() == '/' || !absolute(fallback))
            return problem("invalid default: " + name, EINVAL);
        auto it = profile.entries.find(name);
        bool missing = it == profile.entries.end();
        const auto &path = missing ? fallback : it->second.path;
        if (path == home) continue;
        // A missing custom path may be an unmounted volume. Only recreate
        // custom locations on explicit request and within the user's home.
        bool create = path == fallback || (request.force && !path.compare(0, home.size() + 1, home + '/'));
        if (int rc = directory(path, create)) {
            problem(name + ": " + path, rc);
            if (rc == ENOSPC || rc == EIO) return false;
            if (rc != ENOENT || create || request.force) healthy = false;
            continue;
        }
        if (missing) additions.emplace(name, path);
    }
    if (!additions.empty() && (!profile.assign(additions, home) || !publish(config, dir.fd, profile))) return false;
    return healthy;
}
} // namespace

int main(int argc, char **argv) {
    const char *slash = strrchr(argv[0], '/');
    const char *tool = slash ? slash + 1 : argv[0];
    bool paths = !strcmp(tool, "xdg-realpath"), update = !strcmp(tool, "xdg-user-dirs-update");
    if (paths && argc == 2 && !strcmp(argv[1], "--manual"))
        return puts(XDG_REALPATH_MANUAL) < 0 ? XDG_OPERATION_FAILED : 0;
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        printf("%s (SzpontOS, xdg-utils %s)\n", tool, XDG_VERSION);
        return 0;
    }
    bool help = argc == 2 && !strcmp(argv[1], "--help");
    Request request;
    bool syntax = paths ? argc < 2 : !update && argc != 2;
    if (update && argc > 1) {
        if (argc > 2 && !strcmp(argv[1], "--tsv")) {
            request.tsv = true;
            ++argv;
            --argc;
        } else if (argc > 2 && !strcmp(argv[argc - 1], "--tsv")) {
            request.tsv = true;
            --argc;
        }
        if (argc == 2 && !strcmp(argv[1], "--status")) request.status = true;
        else if (argc == 2 && (!strcmp(argv[1], "--inspect") || !strcmp(argv[1], "--list"))) request.inspect = true;
        else if (argc == 2 && !strcmp(argv[1], "--force")) request.force = true;
        else if (argc == 2 && !strcmp(argv[1], "--resume")) request.resume = true;
        else if (argc == 2 && !strcmp(argv[1], "--rollback")) request.rollback = true;
        else if (argc >= 3 && (!strcmp(argv[1], "--retarget") ||
                 ((!strcmp(argv[1], "--dry-run") || !strcmp(argv[1], "--preview")) && !strcmp(argv[2], "--retarget")))) {
            int first = !strcmp(argv[1], "--retarget") ? 2 : 3;
            if (first == 2 && !strcmp(argv[first], "--dry-run")) ++first;
            request.retarget = true;
            request.preview = first == 3;
            if (argc - first == 2) {
                request.name = argv[first++];
                syntax = !name_ok(request.name);
            }
            syntax = syntax || argc - first != 1 || !absolute(argv[first]);
            if (!syntax) request.path = strip_slash(argv[first]);
        }
        else if ((argc == 4 && !strcmp(argv[1], "--move")) ||
                 (argc == 5 && (!strcmp(argv[1], "--dry-run") || !strcmp(argv[1], "--preview")) &&
                  !strcmp(argv[2], "--move"))) {
            request.move = true;
            request.preview = argc == 5;
            request.name = argv[argc - 2];
            syntax = !name_ok(request.name) || !absolute(argv[argc - 1]);
            request.path = strip_slash(argv[argc - 1]);
        }
        else if (argc == 4 && !strcmp(argv[1], "--set") && name_ok(argv[2]) && absolute(argv[3])) {
            request.name = argv[2];
            request.path = strip_slash(argv[3]);
        } else syntax = true;
        if (request.tsv && !request.status && !request.preview) syntax = true;
    }
    if (help || syntax) {
        fprintf(help ? stdout : stderr, "Usage: %s%s\n", tool,
                paths ? " [--get-backend] [--] PATH..." : update ? " [--inspect | --force | --set NAME ABSOLUTE_PATH | [[--tsv] --dry-run] --move NAME ABSOLUTE_PATH | [[--tsv] --dry-run] --retarget [NAME] ABSOLUTE_PATH | [--tsv] --status | --resume | --rollback]" : " NAME");
        if (help && update) puts("  --inspect, --list  Show locations and their state without writing\n"
                                 "  --force            Also recreate missing custom directories under HOME\n"
                                 "  --set NAME PATH    Set one location without moving files; HOME disables it\n"
                                 "  --move NAME PATH   Move to an unused path, verifying copies across volumes\n"
                                 "  --retarget [NAME] PATH  Redirect a pending unpublished copy; run --resume to finish\n"
                                 "  --dry-run, --preview  List assignments and cross-volume resource needs without writing\n"
                                 "  --status           Inspect a pending move (idle, prepared, moved, committed or conflict)\n"
                                 "  --tsv              Preview/status records: state TAB PHASE [TAB NAME], then change TAB NAME TAB OLD TAB NEW\n"
                                 "  --resume           Finish the pending move recorded in $HOME/.xdg-user-dirs.move\n"
                                 "  --rollback         Undo a pending move before profile publication");
        return help ? 0 : XDG_SYNTAX;
    }
    if (paths) return canonicalize(argc, argv);
    const char *home = getenv("HOME"), *base = getenv("XDG_CONFIG_HOME");
    if (!home || *home != '/') return XDG_OPERATION_FAILED;
    if (base && *base != '/') { unsetenv("XDG_CONFIG_HOME"); base = nullptr; }
    auto root = strip_slash(home);
    auto config = base ? strip_slash(base) : root + "/.config";
    if (update) {
        if (initialize(root, config, request)) return 0;
        return XDG_OPERATION_FAILED;
    }
    if (!*argv[1] || strspn(argv[1], "ABCDEFGHIJKLMNOPQRSTUVWXYZ_") != strlen(argv[1])) return XDG_SYNTAX;
    struct stat st{};
    auto profile = config + "/user-dirs.dirs";
    if (lstat(profile.c_str(), &st)) {
        // A console login may precede the first graphical autostart.
        if (errno != ENOENT || !initialize(root, config)) return XDG_OPERATION_FAILED;
    } else if (!S_ISREG(st.st_mode) || st.st_size > 65536) return XDG_OPERATION_FAILED;
    // Szponter also writes bare "$HOME" for disabled locations. Upstream
    // would ignore that spelling and synthesize a Desktop path instead.
    Profile current;
    if (!current.load(profile, root)) return XDG_OPERATION_FAILED;
    auto found = current.entries.find(argv[1]);
    if (found != current.entries.end() && absolute(found->second.path))
        return puts(found->second.path.c_str()) < 0 ? XDG_OPERATION_FAILED : 0;
    char *dir = xdg_user_dir_lookup(argv[1]);
    if (!dir) return XDG_OPERATION_FAILED;
    int result = puts(dir);
    free(dir);
    return result < 0 ? XDG_OPERATION_FAILED : 0;
}
