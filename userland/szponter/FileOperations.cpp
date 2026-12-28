#include "Locale.hpp"
#include "FileOperations.hpp"
#include "ConflictComparison.hpp"
#include "DuplicateSearch.hpp"
#include "ClipboardDocument.hpp"

#include <cerrno>
#include <cstdlib>
#include <sys/file.h>
#include <sys/random.h>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <time.h>
#include <unistd.h>
#include <vector>
#include <algorithm>
#include <map>
#include <set>
#include <tuple>

namespace Szponter::FileOperations {

std::string relative_link(const std::string &link, const std::string &target) {
    // Compare whole components, including the separator after a common prefix.
    auto folder = link.substr(0, link.rfind('/') + 1);
    auto directory = target == "/" ? target : target + "/";
    size_t common = 0;
    while (common < folder.size() && common < directory.size() && folder[common] == directory[common]) ++common;
    while (common && folder[common - 1] != '/') --common;
    std::string result;
    for (size_t i = common; i < folder.size(); ++i) if (folder[i] == '/') result += "../";
    if (common < target.size()) result += target.substr(common);
    else if (!result.empty()) result.pop_back();
    return result.empty() ? "." : result;
}

std::string encode_path(const std::string &path) {
    constexpr char hex[] = "0123456789ABCDEF";
    std::string uri;
    for (unsigned char c : path) {
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
            strchr("/-._~", c)) uri += c;
        else {
            uri += '%';
            uri += hex[c >> 4];
            uri += hex[c & 15];
        }
    }
    return uri;
}

bool decode_path(const std::string &encoded, std::string &path) {
    auto digit = [](char c) {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    if (encoded.empty() || encoded.front() != '/' || !path.empty()) return false;
    for (size_t i = 0; i < encoded.size(); ++i) {
        unsigned char c = encoded[i];
        if (c == '%') {
            if (i + 2 >= encoded.size()) return false;
            int hi = digit(encoded[i+1]), lo = digit(encoded[i+2]);
            if (hi < 0 || lo < 0) return false;
            c = hi * 16 + lo;
            if (!c || c == '/') return false;
            i += 2;
        } else if (c <= ' ' || c == 127 || c == '?' || c == '#') return false;
        path += c;
        if (path.size() >= 256) return false;
    }
    for (size_t start = 1; start <= path.size();) {
        auto end = path.find('/', start);
        auto part = path.substr(start, end - start);
        if (part.empty() || part == "." || part == ".." || part.size() >= 128) return false;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    return true;
}

namespace {

Result fail(int error, const char *where) {
    const char *reason = error == EAGAIN ? tr("file or folder changed", "plik lub katalog zmieniony") :
                         error == EACCES ? tr("permission denied", "brak uprawnień") : error == EPERM ? tr("operation not permitted", "operacja niedozwolona") :
                         error == EROFS ? tr("read-only filesystem", "system plików tylko do odczytu") :
                         error == ENOSPC ? tr("no space left on device", "brak miejsca na urządzeniu") :
                         error == ELOOP ? tr("unexpected symbolic link", "nieoczekiwane dowiązanie symboliczne") : error_text(error);
    return {false, error, std::string(where) + ": " + reason,
            error == EAGAIN || error == EEXIST || error == ENOTEMPTY || error == ELOOP ||
            error == ENOENT || error == ENOTDIR};
}

Result ok() { return {true, 0, {}}; }
Result cancelled() { return {false, ECANCELED, tr("Operation cancelled.", "Operacja anulowana.")}; }

bool descendant(const std::string &source, const std::string &destination) {
    char source_real[4096];
    if (!realpath(source.c_str(), source_real)) return false;
    std::string dst_parent = destination;
    auto slash = dst_parent.find_last_of('/');
    std::string leaf = slash == std::string::npos ? dst_parent : dst_parent.substr(slash + 1);
    dst_parent = slash == std::string::npos ? "." : (slash == 0 ? "/" : dst_parent.substr(0, slash));
    char parent_real[4096];
    if (!realpath(dst_parent.c_str(), parent_real)) return false;
    std::string target = std::string(parent_real) + (std::string(parent_real) == "/" ? "" : "/") + leaf;
    std::string root(source_real);
    return root == "/" || target == root || (target.size() > root.size() && target.compare(0, root.size(), root) == 0 && target[root.size()] == '/');
}

template<class F> auto retry(F fn) {
    auto n = fn();
    while (n < 0 && errno == EINTR) n = fn();
    return n;
}

// close consumes the descriptor even on error. Never retry a recycled number.
void finish(int fd, Result &r) {
    if (close(fd) && r.ok) r = fail(errno, tr("close", "zamknięcie"));
}

void flush(int fd, Result &r) {
    if (r.ok && retry([&] { return fsync(fd); })) r = fail(errno, tr("sync destination", "synchronizacja celu"));
}

bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation && a.changes == b.changes;
}

bool same_object(file_version_t expected, const file_version_t &current) {
    expected.changes = current.changes;
    return same(expected, current);
}

Result check(const std::string &path, const file_version_t &expected, int fd = -1) {
    file_version_t actual{};
    if (retry([&] { return fd < 0 ? szpont_lversion(path.c_str(), &actual) : fversion(fd, &actual); }))
        return fail(errno == ENOENT ? EAGAIN : errno, tr("verify object", "kontrola obiektu"));
    return same(actual, expected) ? ok() : fail(EAGAIN, tr("object changed", "obiekt zmieniony"));
}

// Szpont VFS limits exclude the terminating NUL.
constexpr size_t path_limit = 255, component_limit = 127;
constexpr int depth_limit = 64;

bool fits(const std::string &path) {
    if (path.empty() || path.size() > path_limit || std::count(path.begin(), path.end(), '/') > depth_limit) return false;
    auto leaf = path.substr(path.find_last_of('/') + 1);
    return !leaf.empty() && leaf.size() <= component_limit && leaf != "." && leaf != "..";
}

Result create_from_template(Progress &, const Request &, const std::string &);

Result create_entry(Progress &progress, const Request &request, mode_t folder_mode = 0755) {
    if (progress.cancelled()) return cancelled();
    const auto &parent = request.destination;
    const auto &name = request.name;
    if (parent.empty() || parent.front() != '/' || parent.find('\0') != std::string::npos ||
        name.empty() || name == "." || name == ".." || name.find('/') != std::string::npos ||
        name.find('\0') != std::string::npos) return fail(EINVAL, tr("invalid name", "błędna nazwa"));
    auto path = (parent == "/" ? "" : parent) + "/" + name;
    if (!fits(path)) return fail(ENAMETOOLONG, tr("destination", "cel"));
    if (reserved_trash_path(path)) return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));
    if (request.operation == Operation::CreateDocument && !request.document_template.file.path.empty())
        return create_from_template(progress, request, path);

    progress.phase = Phase::Verifying;
    constexpr int directory_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int dir = retry([&] { return open(parent.c_str(), directory_flags); });
    if (dir < 0) return fail(errno, tr("open parent folder", "otwarcie katalogu nadrzędnego"));
    file_version_t actual{};
    const auto &expected = request.directory;
    Result result = ok();
    // Unrelated entries can change while the user types. Only pin the parent
    // identity; the exclusive syscall arbitrates conflicts on the leaf.
    if (retry([&] { return fversion(dir, &actual); })) result = fail(errno, tr("identify parent folder", "identyfikacja katalogu nadrzędnego"));
    else if (!same_object(expected, actual))
        result = fail(EAGAIN, tr("parent folder replaced", "katalog nadrzędny podmieniony"));
    else if (!progress.commit()) result = cancelled();
    if (!result.ok) { finish(dir, result); return result; }

    progress.phase = Phase::Publishing;
    const bool folder = request.operation == Operation::CreateDirectory;
    int published = folder ? retry([&] { return mkdirat(dir, name.c_str(), folder_mode); }) :
        retry([&] { return openat(dir, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0666); });
    if (published < 0) {
        result = fail(errno, folder ? tr("create folder", "tworzenie katalogu") : tr("create document", "tworzenie dokumentu"));
        finish(dir, result);
        return result;
    }

    // Publication is irreversible. Attempt both syncs even when identification
    // or the first sync fails, and retain the identity across close errors.
    progress.phase = Phase::Syncing;
    int fd = folder ? retry([&] { return openat(dir, name.c_str(), directory_flags); }) : published;
    file_version_t created{};
    if (fd < 0 || retry([&] { return fversion(fd, &created); })) {
        result = fail(errno, tr("identify created item", "identyfikacja utworzonego elementu"));
    } else if (folder) {
        // mkdirat returns no handle. Ext2 and tmpfs increment the parent once
        // per insertion. Another mutation before openat makes attribution unsafe.
        ++actual.changes;
        result = check(parent, actual, dir);
        if (result.ok && created.filesystem != actual.filesystem)
            result = fail(EAGAIN, tr("created folder replaced", "utworzony katalog podmieniony"));
    }
    if (!result.ok) created = {};
    Result sync = fd < 0 ? result : ok();
    if (fd >= 0) {
        flush(fd, sync);
        finish(fd, sync);
    }
    Result parent_sync = ok();
    flush(dir, parent_sync);
    finish(dir, parent_sync);
    if (!sync.ok || !parent_sync.ok) {
        result = sync.ok ? parent_sync : sync;
        result.sync_failed = true;
    }
    result.published = true;
    result.published_name = name;
    result.created = created;
    return result;
}

// Preorder: parent indices survive vector growth. Reverse order is safe for
// both directory finalization and removal, without enumerating a live tree.
} // namespace

struct Entry {
    std::string suffix, link;
    size_t parent, first, staged_owner;
    struct stat st{};
    file_version_t source{}, staged{};
    std::string merged_suffix{}; // Keep Both may rename a complete branch.
    bool shared_parent{}; // Also required by the deferred projection.
    const std::string &destination_suffix() const { return merged_suffix.empty() ? suffix : merged_suffix; }
};
using Tree = std::vector<Entry>;

struct Receipt {
    std::string published, original; // Empty original means remove a new copy.
    file_version_t parent{}, original_parent{};
    Tree tree;
    bool retained{};
    // Undo recreates merged source directories before moving children back.
    std::shared_ptr<Receipt> container{};
    file_version_t recreated{};
    mode_t folder_mode{};
    bool empty_container{};
    struct LinkRepair {
        file_version_t version{};
        std::string before, after;
    } repair{};
    file_version_t independent{}, shared{};
};

namespace {

std::string parent_of(const std::string &path);
Result pin_parent(const std::string &path, Source &parent, const file_version_t &expected = {});

size_t payload(const Entry &e) {
    return S_ISREG(e.st.st_mode) ? e.st.st_size : e.link.size();
}

struct PendingEntry { std::string suffix; size_t parent; };

Result inspect_entry(Progress &progress, Tree &tree, const std::string &root, const PendingEntry &item,
                     std::vector<PendingEntry> &pending) {
    const auto &[suffix, parent] = item;
    if (progress.cancelled()) return cancelled();
    std::string path = root + suffix;
    if (!fits(path)) return fail(ENAMETOOLONG, tr("source path", "ścieżka źródła"));
    size_t index = tree.size();
    Entry e{suffix, {}, parent, index, index};
    auto epoch = szpont_tree_epoch();
    if (retry([&] { return szpont_lversion(path.c_str(), &e.source); }) ||
        retry([&] { return lstat(path.c_str(), &e.st); }))
        return fail(errno == ENOENT ? EAGAIN : errno, tr("inspect source", "kontrola źródła"));
    if (e.st.st_ino != e.source.inode) return fail(EAGAIN, tr("source replaced", "źródło podmienione"));
    if (index && tree.front().source.filesystem != e.source.filesystem) return fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
    std::vector<std::string> names;
    Result r = ok();
    if (S_ISDIR(e.st.st_mode)) {
        int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); });
        if (fd < 0) return fail(errno, tr("open directory", "otwarcie katalogu"));
        DIR *dir = fdopendir(fd);
        if (!dir) { r = fail(errno ? errno : ENOMEM, tr("open directory stream", "otwarcie strumienia katalogu")); finish(fd, r); return r; }
        r = check(path, e.source, fd);
        while (r.ok) {
            if (progress.cancelled()) { r = cancelled(); break; }
            errno = 0;
            auto *d = readdir(dir);
            if (!d) {
                if (errno == EINTR) continue;
                if (errno) r = fail(errno, tr("read directory", "odczyt katalogu"));
                break;
            }
            if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
            if (!d->d_name[0] || strchr(d->d_name, '/')) { r = fail(EIO, tr("invalid directory entry", "błędny wpis katalogu")); break; }
            names.emplace_back(d->d_name);
        }
        if (closedir(dir) && r.ok) r = fail(errno, tr("close directory", "zamknięcie katalogu"));
        if (!r.ok) return r;
    } else if (S_ISLNK(e.st.st_mode)) {
        char target[256];
        auto n = retry([&] { return readlink(path.c_str(), target, sizeof(target)); });
        if (n < 0) return fail(errno, tr("read link", "odczyt dowiązania"));
        if (n >= (ssize_t)sizeof(target)) return fail(ENAMETOOLONG, tr("link target", "cel dowiązania"));
        // Unlike file/directory reads, readlink is path-based. Reject even a
        // temporary substitution followed by restoration of the original link.
        if (!n || n != e.st.st_size || epoch != szpont_tree_epoch()) return fail(EAGAIN, tr("link changed", "dowiązanie zmienione"));
        e.link.assign(target, n);
    } else if (!S_ISREG(e.st.st_mode)) return fail(EOPNOTSUPP, tr("special file", "plik specjalny"));
    else if (e.st.st_size < 0) return fail(EIO, tr("invalid file length", "błędna długość pliku"));
    r = check(path, e.source);
    if (!r.ok) return r;
    tree.push_back(e);
    ++progress.total_entries;
    progress.total_bytes += payload(e);
    for (auto it = names.rbegin(); it != names.rend(); ++it)
        pending.push_back({suffix + "/" + *it, index});
    return ok();
}

Result snapshot(Progress &progress, Tree &tree, const std::string &root, bool project = false,
                std::vector<PendingEntry> pending = {{{}, 0}}) {
    while (!pending.empty()) {
        auto item = std::move(pending.back());
        pending.pop_back();
        if (!tree.empty()) {
            const auto &parent = tree[item.parent];
            auto r = check(root + parent.suffix, parent.source);
            if (!r.ok) return r;
        }
        auto r = inspect_entry(progress, tree, root, item, pending);
        if (!r.ok) return r;
        if (project) {
            const auto &e = tree.back();
            if (tree.size() + pending.size() > 65536) return fail(E2BIG, tr("project template", "szablon projektu"));
            if (e.st.st_uid != geteuid() || (e.st.st_mode & 0022) || S_ISLNK(e.st.st_mode) ||
                (S_ISREG(e.st.st_mode) && e.st.st_nlink != 1) ||
                std::any_of(e.suffix.begin(), e.suffix.end(), [](unsigned char c) { return c < 32 || c == 127; }))
                return fail(EACCES, tr("unsafe project template", "niebezpieczny szablon projektu"));
        }
    }
    return ok();
}

Result finalize(Entry &e, const std::string &path, int fd, mode_t initial) {
    auto r = check(path, e.staged, fd);
    if (!r.ok) return r;
    const mode_t mode = e.st.st_mode & 0777;
    if (mode != (initial & 0777)) {
        if (retry([&] { return fchmod(fd, mode); })) return fail(errno, tr("set permissions", "ustawianie uprawnień"));
        ++e.staged.changes;
    }
    const timespec times[] = {e.st.st_atim, e.st.st_mtim};
    if (retry([&] { return futimens(fd, times); })) return fail(errno, tr("set timestamps", "ustawianie czasu"));
    ++e.staged.changes;
    flush(fd, r);
    return r.ok ? check(path, e.staged, fd) : r;
}

constexpr char zeros[4096]{};

size_t sparse_unit(const struct statfs &fs) {
    // Tmpfs reserves the complete length even for an unwritten gap.
    return fs.f_type == 0xef53 && (fs.f_bsize == 1024 || fs.f_bsize == 2048 || fs.f_bsize == 4096)
        ? fs.f_bsize : 0;
}

// Both the space probe and staging consume aligned runs, even on short reads.
// A zero block size selects an ordinary sequential copy.
template<class Consume>
Result scan_runs(Progress &p, int fd, size_t size, const size_t &block, Consume consume) {
    char buffer[32768];
    for (size_t pos = 0; pos < size;) {
        size_t count = std::min(size - pos, sizeof(buffer));
        for (size_t used = 0; used < count;) {
            if (p.cancelled()) return cancelled();
            auto n = retry([&] { return read(fd, buffer + used, count - used); });
            if (n < 0) return fail(errno, tr("read file", "odczyt pliku"));
            if (!n) return fail(EAGAIN, tr("source size changed", "rozmiar źródła zmieniony"));
            used += n;
        }
        for (size_t i = 0; i < count;) {
            size_t start = i;
            auto zero_block = [&] { return !memcmp(buffer + i, zeros, std::min(block, count - i)); };
            bool hole = block && zero_block();
            if (!block) i = count;
            else do {
                i += std::min(block, count - i);
            } while (i < count && zero_block() == hole);
            auto r = consume(pos + start, hole ? nullptr : buffer + start, i - start);
            if (!r.ok) return r;
        }
        pos += count;
    }
    if (p.cancelled()) return cancelled();
    auto extra = retry([&] { return read(fd, buffer, 1); });
    if (extra < 0) return fail(errno, tr("read file", "odczyt pliku"));
    return extra ? fail(EAGAIN, tr("source size changed", "rozmiar źródła zmieniony")) : ok();
}

Result copy_stream(Progress &p, Entry &e, int in, int out) {
    size_t block = p.sparse_block, written = 0;
    auto write_data = [&](const char *data, size_t count) {
        while (count) {
            if (p.cancelled()) return cancelled();
            auto n = retry([&] { return write(out, data, count); });
            if (n <= 0) return fail(n ? errno : EIO, tr("write file", "zapis pliku"));
            ++e.staged.changes;
            written += n;
            data += n;
            count -= n;
        }
        return ok();
    };
    // Defer gaps across buffers. Only a trailing gap changes the inode size
    // explicitly; seeking to the next data run does not change its revision.
    auto gap = [&](size_t end) {
        if (written == end) return ok();
        if (end == payload(e)) {
            if (!retry([&] { return ftruncate(out, end); })) {
                ++e.staged.changes;
                p.staged_holes = true;
                return ok();
            }
        } else {
            auto offset = retry([&] { return lseek(out, end, SEEK_SET); });
            if (offset >= 0) {
                if (size_t(offset) != end) return fail(EIO, tr("seek staged file", "pozycjonowanie pliku tymczasowego"));
                written = end;
                p.staged_holes = true;
                return ok();
            }
        }
        int error = errno;
        if (error != ESPIPE && error != EINVAL && error != ENOTSUP && error != ENOSYS)
            return fail(error, tr("extend staged file", "rozszerzenie pliku tymczasowego"));
        block = 0;
        while (written < end) {
            auto r = write_data(zeros, std::min(end - written, sizeof(zeros)));
            if (!r.ok) return r;
        }
        return ok();
    };
    auto r = scan_runs(p, in, payload(e), block, [&](size_t pos, const char *data, size_t count) {
        if (data) {
            auto result = gap(pos);
            if (result.ok) result = write_data(data, count);
            if (!result.ok) return result;
        }
        p.bytes += count;
        return ok();
    });
    return r.ok ? gap(payload(e)) : r;
}

Result copy_file(Progress &progress, Entry &e, const std::string &src, const std::string &dst,
                 int document_dir = -1) {
    int in = retry([&] { return open(src.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC); });
    if (in < 0) return fail(errno, tr("open source", "otwarcie źródła"));
    Result r = check(src, e.source, in);
    int out = -1;
    if (r.ok) {
        auto leaf = dst.substr(dst.find_last_of('/') + 1);
        constexpr int flags = O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC;
        out = retry([&] { return document_dir < 0 ? open(dst.c_str(), flags, 0600) :
                                                  openat(document_dir, leaf.c_str(), flags, 0600); });
        if (out < 0) r = fail(errno, tr("create file", "tworzenie pliku"));
    }
    if (r.ok && retry([&] { return fversion(out, &e.staged); })) r = fail(errno, tr("identify file", "identyfikacja pliku"));
    struct stat initial{};
    if (r.ok && retry([&] { return fstat(out, &initial); })) r = fail(errno, tr("inspect staged file", "kontrola pliku tymczasowego"));
    if (r.ok && (e.staged.changes || initial.st_size || initial.st_nlink != 1)) {
        e.staged = {};
        r = fail(EAGAIN, tr("staging file changed", "plik tymczasowy zmieniony"));
    }
    if (r.ok) r = copy_stream(progress, e, in, out);
    if (r.ok) r = check(src, e.source, in);
    finish(in, r);
    if (out >= 0) {
        // New documents keep their own timestamps and private creation mode.
        if (r.ok && document_dir >= 0) {
            flush(out, r);
            if (r.ok) r = check(dst, e.staged, out);
        } else if (r.ok) r = finalize(e, dst, out, initial.st_mode);
        finish(out, r);
    }
    return r;
}

Result validate(Progress &progress, const Tree &tree, const std::string &root, bool staged) {
    for (const auto &e : tree) {
        if (progress.cancelled()) return cancelled();
        auto r = check(root + (staged ? e.destination_suffix() : e.suffix), staged ? tree[e.staged_owner].staged : e.source);
        if (!r.ok) return r;
    }
    return ok();
}

// A short read on one volume need not coincide with a short read on the other.
Result read_block(Progress &p, int fd, char *buffer, size_t size) {
    while (size) {
        if (p.cancelled()) return cancelled();
        auto n = read(fd, buffer, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(errno, tr("verification read", "odczyt kontrolny"));
        if (!n) return fail(EIO, tr("unexpected EOF during verification", "nieoczekiwany koniec pliku podczas kontroli"));
        buffer += n;
        size -= n;
    }
    return ok();
}

Result compare_file(Progress &p, const Entry &e, const std::string &src, const std::string &copy,
                    bool *different = nullptr, int left_parent = AT_FDCWD, int right_parent = AT_FDCWD) {
    int input = -1, output = -1;
    auto open_checked = [&](int parent, const std::string &path, const file_version_t &version, int &fd) {
        fd = retry([&] { return openat(parent, path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK); });
        if (fd < 0) return fail(errno, tr("open for verification", "otwarcie do kontroli"));
        auto r = check(path, version, fd);
        if (!r.ok) return r;
        struct stat st{};
        if (retry([&] { return fstat(fd, &st); })) return fail(errno, tr("verify length", "kontrola długości"));
        if (!S_ISREG(st.st_mode) || st.st_size != e.st.st_size) return fail(EIO, tr("file type or length mismatch", "niezgodny typ lub długość pliku"));
        return ok();
    };
    auto r = open_checked(left_parent, src, e.source, input);
    if (r.ok) r = open_checked(right_parent, copy, e.staged, output);
    char a[16384], b[16384];
    for (size_t left = payload(e); r.ok && left;) {
        size_t n = std::min(left, sizeof(a));
        r = read_block(p, input, a, n);
        if (r.ok) r = read_block(p, output, b, n);
        if (r.ok && different) p.total_bytes += n;
        if (r.ok && memcmp(a, b, n)) {
            if (different) { *different = true; break; }
            r = fail(EIO, tr("file contents differ", "różna zawartość plików"));
        }
        if (r.ok && !different) p.verified_bytes += n;
        left -= n;
    }
    for (int fd : {input, output}) {
        if (different && *different) break;
        while (r.ok) {
            if (p.cancelled()) { r = cancelled(); break; }
            auto n = read(fd, a, 1);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) r = fail(errno, tr("verify EOF", "kontrola końca pliku"));
            else if (n) r = fail(EIO, tr("data beyond expected EOF", "dane poza spodziewanym końcem pliku"));
            break;
        }
    }
    if (r.ok) r = check(src, e.source, input);
    if (r.ok) r = check(copy, e.staged, output);
    if (input >= 0) finish(input, r);
    if (output >= 0) finish(output, r);
    return r;
}

Result compare_tree(Progress &p, const Tree &tree, const std::string &src, const std::string &copy, Phase phase) {
    size_t bytes = 0;
    for (const auto &e : tree) {
        if (p.cancelled()) return cancelled();
        if (payload(e) > SIZE_MAX - bytes) return fail(EOVERFLOW, tr("verification size", "rozmiar weryfikacji"));
        bytes += payload(e);
    }
    p.verify_entries = tree.size();
    p.verify_bytes = bytes;
    p.verified_entries = p.verified_bytes = 0;
    p.phase = phase;
    for (size_t i = 0; i < tree.size(); ++i) {
        if (p.cancelled()) return cancelled();
        const auto &e = tree[i];
        const auto &owner = tree[e.staged_owner];
        auto a = src + e.suffix, b = copy + e.destination_suffix();
        const auto epoch = S_ISLNK(e.st.st_mode) ? szpont_tree_epoch() : 0;
        auto r = check(a, e.source);
        if (r.ok) r = check(b, owner.staged);
        if (r.ok && S_ISREG(e.st.st_mode) && i == e.staged_owner) {
            r = compare_file(p, e, a, b);
        } else if (r.ok) {
            // Only aliases actually linked during staging share a comparison.
            if (!same(e.source, owner.source)) r = fail(EAGAIN, tr("hard link changed", "dowiązanie twarde zmienione"));
            if (S_ISLNK(e.st.st_mode)) {
                for (auto path : {&a, &b}) {
                    char target[256];
                    auto n = retry([&] { return readlink(path->c_str(), target, sizeof(target)); });
                    if (n < 0) { r = fail(errno, tr("verify symbolic link", "kontrola dowiązania symbolicznego")); break; }
                    if (size_t(n) != e.link.size() || memcmp(target, e.link.data(), n)) {
                        r = fail(EIO, tr("symbolic link targets differ", "różne cele dowiązań")); break;
                    }
                }
                if (r.ok && epoch != szpont_tree_epoch()) r = fail(EAGAIN, tr("link changed during verification", "dowiązanie zmienione podczas kontroli"));
            }
            if (r.ok) p.verified_bytes += payload(e);
        }
        if (!r.ok) { r.detail = a + ": " + r.detail; return r; }
        ++p.verified_entries;
    }
    return ok();
}

Result check_removal(Progress &progress, const Tree &tree, size_t index, const std::string &root,
                     const std::string &folder, const file_version_t &directory) {
    int fd = retry([&] { return open(folder.c_str(), O_RDONLY | O_DIRECTORY); });
    if (fd < 0) return fail(errno, tr("open parent", "otwarcie katalogu nadrzędnego"));
    auto r = check(folder, directory, fd);
    finish(fd, r);
    if (!r.ok) return r;
    // Before the first unlink, verify every accepted entry. Afterwards only
    // the ancestors remain relevant to resolving each guarded path.
    if (index + 1 == tree.size()) return validate(progress, tree, root, false);
    while (index) {
        index = tree[index].parent;
        r = check(root + tree[index].suffix, tree[index].source);
        if (!r.ok) return r;
    }
    return ok();
}

Result removal_checkpoint(TransferLog &, size_t remaining);
Result check_split_parents(const TransferLog &);
Result sync_folder(const std::string &, const file_version_t &);
void advance_copies(TransferLog &, const Entry &, file_version_t);
using VersionKey = std::tuple<unsigned long, unsigned long, unsigned long, unsigned long>;
VersionKey version_key(const file_version_t &v) {
    return {v.filesystem, v.inode, v.generation, v.changes};
}
using UndoLinks = std::map<VersionKey, std::vector<Entry *>>;

Result manifest_fence(const TransferLog &log);

Result erase(Progress &progress, Tree &tree, const std::string &root, bool staged, const std::string &published = {},
             const file_version_t *directory = nullptr, bool contents_only = false, size_t *remaining = nullptr,
             const file_version_t *published_parent = nullptr, UndoLinks *undo_links = nullptr,
             const Source *sidecar = nullptr) {
    if (staged) progress.phase = Phase::Cleanup;
    Result result = ok();
    const auto folder = root.substr(0, root.find_last_of('/') + 1);
    if (!staged && progress.log) {
        result = removal_checkpoint(*progress.log, tree.size());
        if (!result.ok) return result;
    }
    for (size_t i = tree.size(); i-- > (contents_only ? 1u : 0u);) {
        auto &e = tree[i];
        if (!staged && progress.log && e.shared_parent) {
            auto synced = sync_folder(root + e.suffix, e.source);
            if (!synced.ok) { synced.partial = true; return synced; }
            if (!i) return removal_checkpoint(*progress.log, 0);
            continue;
        }
        auto &v = staged ? tree[e.staged_owner].staged : e.source;
        if (!v.filesystem) continue;
        auto &parent = staged ? tree[e.parent].staged : tree[e.parent].source;
        std::string path = root + e.suffix;
        Result removed = ok();
        for (int pass = 0; pass < 8; ++pass) {
            // Fence path validation against the conditional unlink.
            unsigned long epoch = 0;
            if (directory) {
                epoch = szpont_tree_epoch();
                removed = check_removal(progress, tree, i, root, folder, *directory);
                if (removed.ok && sidecar) removed = check(sidecar->path, sidecar->version);
                if (!removed.ok) break;
            }
            if (!published.empty()) {
                if (!directory) epoch = szpont_tree_epoch();
                Source current;
                if (published_parent) removed = pin_parent(published, current, *published_parent);
                if (removed.ok && progress.log) removed = check_split_parents(*progress.log);
                if (removed.ok && progress.log) removed = manifest_fence(*progress.log);
                if (removed.ok && directory) removed = pin_parent(root, current, *directory);
                // Fence both complete snapshots against the very first unlink.
                if (removed.ok) removed = i + 1 == tree.size() ? validate(progress, tree, published, true) :
                    check(published + e.destination_suffix(), tree[e.staged_owner].staged);
                if (!removed.ok) break;
            }
            // Once the first unlink starts, cancellation must not split a tree.
            // Rollback of staged objects always runs, even after cancellation.
            if (!staged && !progress.commit()) return cancelled();
            if (!staged) progress.phase = Phase::Removing;
            if (!retry([&] { return szpont_publish_tree(path.c_str(), nullptr, &v, i ? &parent : directory, epoch); })) {
                removed = ok();
                break;
            }
            removed = fail(errno, tr("conditional removal", "usuwanie warunkowe"));
            if (!staged && (removed.error == EIO || removed.error == ENOSPC)) {
                file_version_t actual{};
                if (retry([&] { return szpont_lversion(path.c_str(), &actual); }) && errno == ENOENT) {
                    removed.published = !i;
                    removed.partial = i != 0;
                }
            }
            if (!epoch || removed.error != EAGAIN || epoch == szpont_tree_epoch()) break;
        }
        if (!removed.ok) {
            if (!staged && !removed.published && i + 1 < tree.size()) removed.partial = true;
            if (result.ok) result = removed;
            if (!staged) break;
            continue;
        }
        if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1) {
            if (staged && progress.log) advance_copies(*progress.log, e, v);
            if (undo_links) {
                // The guarded unlink accounts for exactly one change on
                // every surviving name, including earlier undo receipts.
                auto group = undo_links->extract(version_key(v));
                if (!group.empty()) {
                    auto &aliases = group.mapped();
                    aliases.erase(std::remove(aliases.begin(), aliases.end(), &e), aliases.end());
                    if (!aliases.empty()) {
                        for (auto *alias : aliases) ++alias->source.changes;
                        group.key() = version_key(aliases.front()->source);
                        undo_links->insert(std::move(group));
                    }
                }
            }
        }
        if (!staged) {
            if (remaining) *remaining = i;
            ++progress.entries;
            progress.bytes += payload(e);
            if (progress.log && (!i || !(i % 128))) {
                result = removal_checkpoint(*progress.log, i);
                if (!result.ok) {
                    result.partial = i != 0;
                    result.published = !i;
                    break;
                }
            }
        }
        if (i) {
            ++parent.changes;
            // Both backends bump the inode version when a hard link goes away.
            if (staged && e.staged_owner != i) ++v.changes;
            if (!staged && !undo_links && S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
                for (size_t j = 0; j < i; ++j)
                    if (same(tree[j].source, v)) ++tree[j].source.changes;
        }
    }
    return result;
}

Result staged_prefix(TransferLog &, const Tree &, const std::string &, size_t, size_t finalized = 0);
Result stage_intent(TransferLog &, const std::string &, const file_version_t &);
Result stage_mutation(TransferLog &, size_t index, mode_t initial, size_t owner);
std::string pending_document(TransferLog &);

// Keep an interruptible file write outside a checkpointed directory.
// Only the final guarded rename changes its recorded parent counter.
Result stage_entry(Progress &p, Tree &tree, size_t i, const std::string &src,
                   const std::string &tmp, const std::string &dst) {
    auto &e = tree[i];
    auto create = [&](const std::string &path) {
        if (S_ISREG(e.st.st_mode)) return copy_file(p, e, src, path);
        if (retry([&] { return szpont_stage(path.c_str(), e.link.empty() ? nullptr : e.link.c_str(), &e.staged); }))
            return fail(errno, tr("create directory or link", "tworzenie katalogu lub dowiązania"));
        return ok();
    };
    if (!p.log || !i) return create(dst);
    auto scratch = pending_document(*p.log);
    auto r = ok();
    if (scratch.empty()) {
        unsigned long nonce;
        if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("temporary document name", "nazwa dokumentu tymczasowego"));
        scratch = parent_of(tmp);
        if (scratch != "/") scratch += '/';
        scratch += ".szp-part-" + std::to_string(nonce);
        if (!fits(scratch)) return create(dst);
        r = create(scratch);
        if (r.ok) r = stage_intent(*p.log, scratch, e.staged);
    } else {
        r = check(scratch, e.staged);
        if (r.ok && S_ISREG(e.st.st_mode)) p.bytes += payload(e);
    }
    auto &parent = tree[e.parent].staged;
    for (int attempt = 0; r.ok && attempt < 8; ++attempt) {
        auto epoch = szpont_tree_epoch();
        r = check(parent_of(dst), parent);
        if (!r.ok) break;
        if (!szpont_publish_tree(scratch.c_str(), dst.c_str(), &e.staged, &parent, epoch)) return r;
        int error = errno;
        if (error != EAGAIN || attempt == 7 || epoch == szpont_tree_epoch()) r = fail(error, tr("stage document", "przygotowanie dokumentu"));
    }
    if (pending_document(*p.log).empty() && e.staged.filesystem &&
        szpont_publish_tree(scratch.c_str(), nullptr, &e.staged, nullptr, 0)) {
        r.cleanup_failed = true;
        r.detail += tr("; check temporary document: ", "; sprawdź dokument tymczasowy: ") + scratch;
    }
    e.staged = {};
    return r;
}

Result stage_file(Progress &progress, Tree &tree, size_t i, const std::string &src,
                  const std::string &tmp, const std::string &dst);

Result stage(Progress &progress, Tree &tree, const std::string &src, const std::string &tmp, size_t ready,
             size_t finalized = 0) {
    progress.phase = Phase::Copying;
    // Even an empty project has a recoverable root and metadata intent.
    const bool journal_tree = progress.log && S_ISDIR(tree.front().st.st_mode);
    for (size_t i = 0; i < tree.size(); ++i) {
        if (progress.cancelled()) return cancelled();
        auto &e = tree[i];
        std::string path = tmp + e.suffix;
        if (!fits(path)) return fail(ENAMETOOLONG, tr("temporary path", "ścieżka tymczasowa"));
        if (i < ready) {
            auto r = check(path, tree[e.staged_owner].staged);
            if (!r.ok) return r;
            ++progress.entries;
            progress.bytes += payload(e);
            continue;
        }
        if (i) {
            auto &parent = tree[e.parent];
            auto r = check(tmp + parent.suffix, parent.staged);
            if (!r.ok) return r;
        }
        Result r = ok();
        if (S_ISREG(e.st.st_mode)) r = stage_file(progress, tree, i, src + e.suffix, tmp, path);
        else r = stage_entry(progress, tree, i, src + e.suffix, tmp, path);
        if (i && tree[e.staged_owner].staged.filesystem) ++tree[e.parent].staged.changes;
        if (!r.ok) return r;
        ++progress.entries;
        progress.bytes += e.link.size();
        if (journal_tree || (progress.log && S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)) {
            r = staged_prefix(*progress.log, tree, tmp, i + 1);
            if (!r.ok) return r;
        }
    }
    for (auto it = tree.rbegin() + finalized; it != tree.rend(); ++it) {
        if (progress.cancelled()) return cancelled();
        if (!S_ISDIR(it->st.st_mode)) continue;
        std::string path = tmp + it->suffix;
        int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); });
        if (fd < 0) return fail(errno, tr("open staged directory", "otwarcie katalogu tymczasowego"));
        struct stat initial{};
        auto r = retry([&] { return fstat(fd, &initial); }) ? fail(errno, tr("inspect staged directory", "kontrola katalogu tymczasowego")) : ok();
        if (r.ok && journal_tree)
            r = stage_mutation(*progress.log, &*it - tree.data(), initial.st_mode, 0);
        if (r.ok) r = finalize(*it, path, fd, initial.st_mode);
        finish(fd, r);
        if (journal_tree) {
            // A failed fsync can follow successful mode and timestamp changes.
            // Persist the predicted counters, but retry this directory's sync.
            auto saved = staged_prefix(*progress.log, tree, tmp, tree.size(), it - tree.rbegin() + r.ok);
            if (!saved.ok) return saved;
        }
        if (!r.ok) return r;
    }
    return ok();
}

struct MergeCursor {
    struct Folder { Source source, destination; size_t end; };
    Source source_parent, destination_parent;
    std::vector<Folder> folders;
    Tree entries;
    size_t index{}, end{};

    void moved(const file_version_t &source_parent_version) {
        auto &parent = folders.back();
        parent.source.version = entries[entries[index].parent].source = source_parent_version;
        ++parent.destination.version.changes;
    }

    Result verify() const;
};

std::string duplicate_name(const std::string &name, bool folder, unsigned number, size_t limit);
Decision ask_conflict(Progress &p, Conflict conflict);

enum class Naming { Fixed, Ask, Alternate };

} // namespace

// One step per independent publication, or per existing merge container.
// Local merges advance source container versions at each committed rename.
struct TransferPlan {
    struct Step {
        size_t index{}, end{};
        file_version_t folder{}, replace{};
        Naming naming{Naming::Ask};
        bool skipped{}, done{}, uncertain{}, sync_failed{};
        size_t reclaim_sectors{}, target_links{};
        std::string published_name{};
        std::shared_ptr<Receipt> receipt{};
        std::string temporary{}, scratch{};
        size_t ready{}, finalized{};
        // One in-place change can straddle the next durable staged prefix.
        size_t mutation{}, alias_owner{}; // one-based absolute tree indices
        mode_t initial_mode{};
        bool review_target{};
        std::string backup{};
        bool protected_target{};
        enum class Cleanup : unsigned { Pending, Removing, Removed, Retained } cleanup{};
    };
    Tree tree;
    std::vector<Step> steps;
    Tree later; // Moved into the second journal item at admission.
    bool subset{}, continuation{};
    bool split_origin{}, split_tail{};
    Source source_parent{}, destination_parent{};
    int deferred{}; // Explicitly excluded from this admission, still pending in the journal.
    bool local_merge(bool moving) const {
        return moving && !subset && !split_tail && !steps.empty() && steps.front().folder.filesystem &&
               tree.front().source.filesystem == destination_parent.version.filesystem;
    }
    bool has_publications() const {
        return std::any_of(steps.begin(), steps.end(), [](const auto &s) { return s.done; });
    }
    bool unfinished() const {
        return std::any_of(steps.begin(), steps.end(), [](const auto &s) {
            return !s.folder.filesystem && !s.skipped && !s.done;
        });
    }
};

namespace { struct UndoJournal; }

struct TransferLog {
    using CopyKey = std::pair<unsigned long, VersionKey>;
    struct Copy { Entry *entry; std::string path; };
    std::map<CopyKey, std::vector<Copy>> copies;
    struct Item {
        Source source;
        std::string target;
        std::shared_ptr<TransferPlan> plan{std::make_shared<TransferPlan>()};
        bool skipped{}, removing{};
        size_t remaining{};
        std::string issue{};
        std::shared_ptr<TransferPlan> replacement{};
        std::vector<Source> changed_leaves{};
    };
    UndoJournal *owner{};
    unsigned long id{}, revision{};
    unsigned long boot_cookie{};
    Operation operation{};
    bool batch{}, project{};
    std::shared_ptr<ManifestTransfer> manifest;
    size_t split{}; // One-based origin index; the continuation is always last.
    std::vector<Item> items;
    Item *current{};
    TransferPlan::Step *step{};
    int error{};
};

namespace {

Result checkpoint(TransferLog &log);
Result before_publish(TransferLog &log, const Tree &tree, const std::string &dst,
                      const std::string &temporary, Naming naming);
Result published_step(TransferLog &log, bool renamed);
Result awaiting_sync(TransferLog &log);

// Only confirmed publications enter this index. Staging trees keep local
// owners so rollback never traverses into a previously published tree.
void advance_copies(TransferLog &log, const Entry &e, file_version_t before) {
    auto it = log.copies.find({before.filesystem, version_key(e.source)});
    if (it == log.copies.end()) return;
    for (auto &copy : it->second)
        if (same(copy.entry->staged, before)) ++copy.entry->staged.changes;
}

Result stage_file(Progress &p, Tree &tree, size_t i, const std::string &src,
                  const std::string &tmp, const std::string &dst) {
    auto &e = tree[i];
    auto &first = tree[e.first];
    const bool external = e.first == i;
    std::string from;
    file_version_t before = first.staged;
    if (p.log && !pending_document(*p.log).empty()) return stage_entry(p, tree, i, src, tmp, dst);
    if (external) {
        if (!p.log || e.st.st_nlink < 2) return stage_entry(p, tree, i, src, tmp, dst);
        auto &log = *p.log;
        auto fs = log.current->plan->destination_parent.version.filesystem;
        auto it = log.copies.find({fs, version_key(e.source)});
        if (it == log.copies.end()) return stage_entry(p, tree, i, src, tmp, dst);
        const auto &copy = it->second.front();
        from = copy.path;
        before = copy.entry->staged;
        if (same_object(before, e.source)) return fail(EAGAIN, tr("unsafe hard link target", "niebezpieczny cel dowiązania twardego"));
    } else from = tmp + first.suffix;
    auto r = check(src, e.source);
    if (r.ok) r = check(from, before);
    if (!r.ok) return r;
    if (p.cancelled()) return cancelled();
    if (p.log) {
        auto &s = *p.log->step;
        if (external) {
            s.temporary = tmp;
            p.log->current->plan->tree[s.index + i].staged = before;
        }
        r = stage_mutation(*p.log, i, 0, e.first);
        if (!r.ok) return r;
    }
    if (retry([&] { return link(from.c_str(), dst.c_str()); })) {
        const int error = errno;
        if (p.log) {
            auto &s = *p.log->step;
            s.mutation = s.alias_owner = 0;
            if (external) p.log->current->plan->tree[s.index + i].staged = {};
            if (!i) s.temporary.clear();
            r = checkpoint(*p.log);
            if (!r.ok) return r;
        }
        if (error == EOPNOTSUPP || error == ENOSYS || error == EPERM || error == EXDEV || error == EMLINK)
            return stage_entry(p, tree, i, src, tmp, dst);
        return fail(error, tr("create hard link", "tworzenie dowiązania twardego"));
    }
    e.staged_owner = e.first;
    first.staged = before;
    ++first.staged.changes;
    if (p.log) advance_copies(*p.log, e, before);
    p.bytes += payload(e);
    r = check(dst, first.staged);
    return r.ok ? check(from, first.staged) : r;
}
bool comparison_reserved(TransferLog &log, const std::string &destination);
Result check_comparison_fence(TransferLog &log, const std::string &destination);

void show_capacity(Progress &p, Capacity value) {
    p.capacity = value;
    p.required = value.required;
    p.available = value.available;
    p.nodes = value.nodes;
    p.free_nodes = value.free_nodes;
    p.nodes_known = value.nodes_known;
    p.blocks_known = value.blocks_known;
    p.space = value.state;
}

Result measure_blocks(Progress &p, const Entry &e, const std::string &path, size_t unit, size_t &blocks) {
    int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK); });
    if (fd < 0) return fail(errno, tr("open source for space estimate", "otwarcie źródła do oszacowania miejsca"));
    auto r = check(path, e.source, fd);
    blocks = 0;
    // Runs arrive in order. Count each populated indirect block once, without
    // charging for the empty branches before a distant data block.
    size_t last[] = {SIZE_MAX, SIZE_MAX, SIZE_MAX};
    if (r.ok) r = scan_runs(p, fd, payload(e), unit, [&](size_t pos, const char *data, size_t count) {
        if (data) for (size_t i = 0; i < count; i += unit) {
            ++blocks;
            size_t index = (pos + i) / unit;
            if (index < 12) continue;
            index -= 12;
            for (auto &previous : last) {
                index /= unit / sizeof(uint32_t);
                if (index == previous) break;
                previous = index;
                ++blocks;
                if (!index) break;
                --index; // Skip the root of the preceding level.
            }
        }
        return ok();
    });
    if (r.ok) r = check(path, e.source, fd);
    finish(fd, r);
    return r;
}

// Keep the live allocation separate from the high-water mark: space freed by
// replacing a last link can help later stages, never the stage replacing it.
struct VolumeBudget {
    Capacity peak{SpaceState::Estimate};
    size_t peak_blocks{};
    size_t minimum{}, estimated{}, live_nodes{}, live_bytes{}, reclaim{};
    std::map<std::pair<unsigned long, unsigned long>, size_t> replaced_links;
    std::set<VersionKey> files;
};

bool rename_only(const TransferPlan &plan, bool moving) {
    return moving && !plan.subset && plan.tree.front().source.filesystem == plan.destination_parent.version.filesystem &&
           !plan.steps.front().folder.filesystem && !plan.steps.front().replace.filesystem && !plan.steps.front().ready;
}

Result plan_capacity(Progress &p, const TransferPlan &plan, const std::string &source, bool moving,
                     bool measure = false, bool synchronization = false, VolumeBudget *group = nullptr) {
    const auto &parent = plan.destination_parent;
    const bool rename = rename_only(plan, moving);
    if (rename && !group) return ok(); // Collections also display zero-cost volumes.
    struct statvfs stats{};
    // statvfs has no type field. Ext2 allocates a block for '.' and '..';
    // memory-backed mounts instead report a shared pool of free pages.
    struct statfs type{};
    bool known = false, ext2 = false;
    auto sample = [&](bool identify_type) {
        int fd = retry([&] { return open(parent.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
        if (fd < 0) return fail(errno, tr("open destination directory", "otwarcie katalogu docelowego"));
        file_version_t version{};
        auto r = ok();
        if (retry([&] { return fversion(fd, &version); })) r = fail(errno, tr("identify destination", "identyfikacja celu"));
        else if (!same_object(version, parent.version)) r = fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
        known = r.ok && !retry([&] { return fstatvfs(fd, &stats); });
        if (identify_type) ext2 = known && !retry([&] { return fstatfs(fd, &type); }) && type.f_type == 0xef53;
        finish(fd, r);
        return r;
    };
    auto r = sample(true);
    if (!r.ok) return r;
    size_t unit = stats.f_frsize ? stats.f_frsize : stats.f_bsize;
    VolumeBudget local;
    auto &[c, peak_blocks, minimum, estimated, live_nodes, live_bytes, reclaim, replaced_links, files] = group ? *group : local;
    if (group && c.state == SpaceState::Unavailable) return ok();
    if (c.unit && c.unit != unit) known = false;
    c.blocks_known = known && unit && stats.f_blocks && stats.f_bavail <= stats.f_blocks;
    c.nodes_known = known && stats.f_files && stats.f_favail <= stats.f_files;
    if (!c.blocks_known && !c.nodes_known) {
        c.state = SpaceState::Unavailable;
        show_capacity(p, c);
        return ok();
    }
    if (!unit) unit = 1; // Inode-only reports never display the byte estimate.
    auto bytes = [unit](size_t blocks) { return blocks > SIZE_MAX / unit ? SIZE_MAX : blocks * unit; };
    auto add = [](size_t &total, size_t n) { total += std::min(n, SIZE_MAX - total); };
    c.unit = unit;
    c.free_blocks = stats.f_bavail;
    c.available = bytes(stats.f_bavail);
    c.free_nodes = stats.f_favail;
    bool shortage = false;
    for (const auto &step : plan.steps) {
        if (rename) break;
        if (step.done || step.skipped || step.folder.filesystem) continue;
        if (plan.local_merge(moving)) {
            // Both files keep their inodes. A protected replacement keeps
            // an extra directory record; never credit the old file's blocks.
            if (step.replace.filesystem) {
                add(estimated, 1);
                peak_blocks = std::max(peak_blocks, estimated);
                shortage |= c.blocks_known && estimated > c.free_blocks;
            }
            continue;
        }
        if ((!p.log && !group) || (moving && !plan.subset && !plan.continuation)) files.clear();
        // New Ext2 directories start with '.' and '..'. Account for name
        // records even when the file itself reuses a hard-link owner.
        std::map<size_t, size_t> directory_used;
        for (size_t i = step.index; i < step.end; ++i) {
            if (p.stop) return cancelled();
            const auto &e = plan.tree[i];
            const bool staged = i - step.index < step.ready + !step.scratch.empty();
            if (ext2 && group && i != step.index) {
                auto &used = directory_used[e.parent];
                if (!used) used = 24;
                auto length = e.suffix.size() - e.suffix.find_last_of('/') - 1;
                auto record = (8 + length + 3) & ~size_t(3);
                if (used + record > unit) {
                    if (!staged) add(estimated, 1);
                    used = 0;
                }
                used += record;
            }
            if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1 &&
                (!files.insert(version_key(e.source)).second ||
                 (p.log && p.log->copies.count({parent.version.filesystem, version_key(e.source)})))) continue;
            if (staged) continue;
            ++live_nodes;
            size_t n = payload(e);
            size_t blocks = n / unit + (n % unit != 0);
            if (S_ISREG(e.st.st_mode)) {
                add(live_bytes, n);
                if (measure && ext2 && sparse_unit(type) == unit && n) {
                    r = measure_blocks(p, e, source + e.suffix, unit, blocks);
                    if (!r.ok) return r;
                } else if (ext2 && unit >= 1024) {
                    // Bound the dense estimate (including indirect blocks) by
                    // allocated source sectors. Different block sizes and
                    // materialized zeros make this a hint, not a rejection.
                    const size_t fanout = unit / sizeof(uint32_t);
                    for (size_t left = blocks > 12 ? blocks - 12 : 0; left;) {
                        size_t pointers = left / fanout + (left % fanout != 0);
                        add(blocks, pointers);
                        left = pointers - 1;
                    }
                    const size_t sectors = unit / 512;
                    blocks = std::min(blocks, e.st.st_blocks / sectors + (e.st.st_blocks % sectors != 0));
                }
                add(minimum, blocks);
            }
            if (ext2 && S_ISDIR(e.st.st_mode)) add(minimum, 1);
            if (ext2 && S_ISLNK(e.st.st_mode) && n < 60) blocks = 0;
            add(estimated, S_ISDIR(e.st.st_mode) ? 1 : blocks);
        }
        // Measure the peak *before* publication. A replacement can release
        // at most one inode. Credit allocated sectors only for earlier
        // replacements, never the current stage. An open descriptor can
        // delay reclamation, so actual writes must still handle ENOSPC.
        size_t budget = c.available;
        add(budget, reclaim);
        shortage |= c.blocks_known && (ext2 ? minimum > budget / unit : live_bytes > budget);
        c.nodes = std::max(c.nodes, live_nodes);
        peak_blocks = std::max(peak_blocks, estimated - std::min(estimated, reclaim / unit));
        if (!step.review_target && step.replace.filesystem &&
            ++replaced_links[{step.replace.filesystem, step.replace.inode}] == step.target_links) {
            if (live_nodes) --live_nodes;
            add(reclaim, step.reclaim_sectors > SIZE_MAX / 512 ? SIZE_MAX : step.reclaim_sectors * 512);
        }
    }
    // One transient staging name for the entire serial publication stream.
    c.blocks = peak_blocks;
    if (c.nodes) add(c.blocks, 1);
    c.required = bytes(c.blocks);
    if (synchronization || group) {
        // Sparse scans can take a long time. Sample the pool again after the
        // last read, and include rounded allocations and the staging name.
        r = sample(false);
        if (!r.ok) return r;
        c.blocks_known &= known && unit == (stats.f_frsize ? stats.f_frsize : stats.f_bsize) &&
                          stats.f_blocks && stats.f_bavail <= stats.f_blocks;
        c.nodes_known &= known && stats.f_files && stats.f_favail <= stats.f_files;
        if (!c.blocks_known && !c.nodes_known) c.state = SpaceState::Unavailable;
        c.free_blocks = stats.f_bavail;
        c.available = bytes(c.free_blocks);
        c.free_nodes = stats.f_favail;
        shortage = c.blocks_known && c.blocks > c.free_blocks;
    }
    c.node_shortage = c.nodes_known && c.nodes > c.free_nodes;
    if (shortage && !c.node_shortage && !measure && ext2 && sparse_unit(type) == unit)
        return plan_capacity(p, plan, source, moving, true);
    if (shortage || c.node_shortage) c.state = SpaceState::Shortage;
    else if (c.state != SpaceState::Unavailable) c.state = SpaceState::Estimate;
    show_capacity(p, c);
    // A collection is admitted against the final sample and the peak of
    // the entire selected stream, not a shortage observed mid-scan.
    return !group && c.state == SpaceState::Shortage ? fail(ENOSPC, tr("before staging", "przed przygotowaniem kopii")) : ok();
}

// Keep the snapshot private to the worker. The UI receives an immutable
// preview only after both paths and open descriptors have been checked.
Result decide_document(Progress &p, Conflict &c, const file_version_t &source_parent,
                       const file_version_t &destination_parent, Decision &choice, bool &stale) {
    Source parents[2];
    const auto &a = c.incoming.file, &b = c.existing.file;
    auto r = pin_parent(a.path, parents[0], source_parent);
    if (r.ok) r = pin_parent(b.path, parents[1], destination_parent);
    if (!r.ok) return r;
    auto validate = [&]() {
        auto result = check(a.path, a.version);
        if (!result.ok) return result; // Never adopt a new source on retry.
        result = check(b.path, b.version);
        for (auto &parent : parents) {
            if (!result.ok) break;
            result = check(parent.path, parent.version);
        }
        stale = result.error == EAGAIN;
        return result;
    };
    r = validate();
    if (!r.ok) return r;
    p.verify_bytes = c.incoming.size + c.existing.size;
    p.verified_bytes = 0;
    p.phase = Phase::ComparingConflict;
    auto open_file = [](const Source &file) {
        return retry([&] { return open(file.path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK); });
    };
    int left = open_file(a), right = open_file(b);
    auto pinned = [&] {
        return left >= 0 && right >= 0 && check(a.path, a.version, left).ok && check(b.path, b.version, right).ok;
    };
    if (pinned()) {
        ConflictComparison::compare(p, c, left, right);
        if (!pinned()) r = fail(EAGAIN, tr("document changed during comparison", "dokument zmieniony podczas porównania"));
    }
    if (left >= 0) finish(left, r);
    if (right >= 0) finish(right, r);
    p.phase = Phase::Scanning;
    if (p.stop) return cancelled();
    auto current = validate();
    if (!current.ok) return current;
    if (!r.ok) return r;
    bool identical = c.content == Content::Identical;
    choice = identical && p.skip_identical && !c.changed ? Decision::Skip : ask_conflict(p, c);
    if (p.stop) return cancelled();
    r = validate();
    if (!r.ok) return r;
    if (choice == Decision::SkipIdentical) {
        if (!identical) return fail(EINVAL, tr("not byte-identical", "różne bajty"));
        p.skip_identical = true;
        choice = Decision::Skip;
    }
    return ok();
}

struct Publication {
    std::string path, prefix, original;
    Naming naming;
    bool folder{};
    bool saving_template{};
    size_t limit = component_limit;
    unsigned number{};

    Publication(const std::string &target, Naming policy)
        : path(target), prefix(target.substr(0, target.find_last_of('/') + 1)),
          original(target.substr(prefix.size())), naming(policy) {}

    Result check_directory(int fd, const file_version_t &expected) const {
        if (naming == Naming::Fixed) return check(prefix, expected, fd);
        file_version_t current{};
        if (retry([&] { return fversion(fd, &current); })) return fail(errno, tr("identify destination", "identyfikacja celu"));
        return same_object(current, expected) ? ok() : fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
    }

    Result next(Progress &p, const std::string &src, const Transfer &expected, bool regular) {
        if (naming == Naming::Ask) {
            // The original name was free before staging. A late arrival never
            // authorizes replacement, and needs consent before choosing a sibling.
            Conflict conflict{};
            conflict.existing.file.path = path;
            Decision choice{};
            struct stat incoming{}, existing{};
            if (regular && !lstat(src.c_str(), &incoming) && S_ISREG(incoming.st_mode) &&
                !szpont_lversion(path.c_str(), &conflict.existing.file.version) &&
                !lstat(path.c_str(), &existing) && S_ISREG(existing.st_mode)) {
                conflict.keep_only = true;
                conflict.incoming = {{src, expected.source}, static_cast<unsigned long>(incoming.st_size), incoming.st_mtime};
                conflict.existing.size = existing.st_size;
                conflict.existing.modified = existing.st_mtime;
                bool stale = false;
                auto r = decide_document(p, conflict, expected.source_parent, expected.directory, choice, stale);
                if (!r.ok) return r;
            } else {
                conflict.existing.file.version = {};
                choice = ask_conflict(p, conflict);
            }
            if (p.stop) return cancelled();
            if (choice != Decision::KeepBoth) {
                auto r = ok();
                r.skipped = true;
                return r;
            }
            naming = Naming::Alternate;
        }
        return alternate(p);
    }

    Result alternate(Progress &p) {
        while (number < 9999) {
            if (p.stop || p.cancelled()) return cancelled();
            auto leaf = duplicate_name(original, folder, ++number, limit);
            if (leaf.empty()) return fail(ENAMETOOLONG, tr("no room for alternate name and descendants", "brak miejsca na inną nazwę i ścieżki podrzędne"));
            path = prefix + leaf;
            if (p.log && comparison_reserved(*p.log, path)) continue;
            if (reserved_trash_path(path)) return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));
            struct stat st{};
            if (retry([&] { return lstat(path.c_str(), &st); }))
                return errno == ENOENT ? ok() : fail(errno, tr("inspect alternate name", "kontrola innej nazwy"));
        }
        return fail(EEXIST, tr("no free copy name", "brak wolnej nazwy kopii"));
    }

    Result prepare(Progress &p, const Tree &tree, size_t start = 0, size_t end = SIZE_MAX) {
        folder = S_ISDIR(tree[start].st.st_mode);
        const auto offset = tree[start].suffix.size();
        const auto depth = std::count(prefix.begin(), prefix.end(), '/');
        for (size_t i = start; i < std::min(end, tree.size()); ++i) {
            if (p.cancelled()) return cancelled();
            const auto &suffix = tree[i].suffix;
            const size_t used = prefix.size() + suffix.size() - offset;
            if (used >= path_limit || depth + std::count(suffix.begin() + offset, suffix.end(), '/') > depth_limit)
                return fail(ENAMETOOLONG, tr("destination subtree path", "ścieżka poddrzewa docelowego"));
            limit = std::min(limit, path_limit - used);
        }
        if (naming == Naming::Alternate) return alternate(p);
        return original.size() <= limit ? ok() : fail(ENAMETOOLONG, tr("destination subtree path", "ścieżka poddrzewa docelowego"));
    }

    // Ext2 checks the epoch before looking up the new name; tmpfs checks it afterwards.
    bool occupied(int error) const {
        if (naming == Naming::Fixed) return false;
        struct stat st{};
        return error == EEXIST || (error == EAGAIN && !retry([&] { return lstat(path.c_str(), &st); }));
    }
};

Result publish_copy(Progress &progress, const std::string &src, Publication &target, const Transfer &expected,
                    MergeCursor *merge = nullptr, Receipt *undo = nullptr, const std::string &link_text = {},
                    const Tree *planned = nullptr, const DocumentTemplate *document = nullptr) {
    const auto &dst = target.path;
    Tree tree;
    auto r = ok();
    Source from;
    if (expected.moving || expected.source_parent.filesystem) {
        r = pin_parent(src, from, undo ? undo->parent : expected.source_parent);
        if (!r.ok) return r;
    }
    if (document) {
        r = pin_parent(src, from, document->directory);
        if (!r.ok) return r;
        Entry entry{};
        entry.source = document->file.version;
        if (lstat(src.c_str(), &entry.st)) return fail(errno, tr("inspect template", "kontrola szablonu"));
        if (!S_ISREG(entry.st.st_mode) || entry.st.st_uid != geteuid() || (entry.st.st_mode & 0022) ||
            entry.st.st_size < 0 || size_t(entry.st.st_size) != document->size) return fail(EAGAIN, tr("template changed", "szablon zmieniony"));
        r = check(src, entry.source);
        if (!r.ok) return r;
        tree.push_back(std::move(entry));
        progress.total_entries = 1;
        progress.total_bytes = document->size;
    } else if (!link_text.empty()) {
        // Validate the selected inode up to publication, but stage and journal
        // just one link, even when the selection is a large directory.
        Entry entry{{}, link_text, 0, 0, 0};
        entry.st.st_mode = S_IFLNK;
        entry.source = expected.source;
        tree.push_back(std::move(entry));
        progress.total_entries = 1;
        progress.total_bytes = link_text.size();
    } else if (undo) {
        // Stage exactly the recorded tree, never a fresh selection of descendants.
        tree = undo->tree;
        for (size_t i = 0; i < tree.size(); ++i) {
            auto &e = tree[i];
            e.staged = {};
            e.first = e.staged_owner = i;
            progress.total_bytes += payload(e);
        }
        progress.total_entries = tree.size();
        r = validate(progress, tree, src, false);
    } else if (merge) {
        // Rebase one contiguous preorder subtree for independent staging and rollback.
        const size_t start = merge->index, offset = merge->entries[start].suffix.size();
        for (size_t i = start; i < merge->end; ++i) {
            if (progress.cancelled()) return cancelled();
            tree.push_back(merge->entries[i]);
            auto &e = tree.back();
            e.suffix.erase(0, offset);
            e.parent = i == start ? 0 : e.parent - start;
            e.first = e.staged_owner = i - start;
        }
        r = merge->verify();
    } else if (planned) tree = *planned;
    else r = snapshot(progress, tree, src);
    if (!r.ok) return r;
    if (!same(tree.front().source, expected.source)) return fail(EAGAIN, tr("source replaced", "źródło podmienione"));
    if (expected.replace.filesystem && !S_ISREG(tree.front().st.st_mode))
        return fail(EAGAIN, tr("not a regular document", "to nie jest zwykły dokument"));
    r = target.prepare(progress, tree);
    if (!r.ok) return r;
    std::map<std::pair<unsigned long, unsigned long>, size_t> files;
    for (auto &entry : tree) {
        if (progress.cancelled()) return cancelled();
        if (S_ISREG(entry.st.st_mode) && entry.st.st_nlink > 1) {
            const auto &v = entry.source;
            auto first = files.emplace(std::make_pair(v.filesystem, v.inode), entry.first).first->second;
            if (!same(tree[first].source, v)) return fail(EAGAIN, tr("hard link changed", "dowiązanie twarde zmienione"));
            entry.first = first;
        }
    }
    const auto &prefix = target.prefix;
    std::string parent = prefix.empty() ? "." : prefix;
    int fd = retry([&] { return open(parent.c_str(), O_RDONLY | O_DIRECTORY); });
    if (fd < 0) return fail(errno, tr("open destination directory", "otwarcie katalogu docelowego"));
    r = target.check_directory(fd, expected.directory);
    if (!r.ok) { finish(fd, r); return r; }
    struct statfs fs{};
    progress.sparse_block = retry([&] { return fstatfs(fd, &fs); }) ? 0 : sparse_unit(fs);
    progress.staged_holes = false;
    std::string tmp;
    auto *step = progress.log ? progress.log->step : nullptr;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        auto leaf = ".szp-" + std::to_string(getpid()) + "-" + std::to_string(attempt);
        if (leaf.size() > target.limit) {
            // A hidden sibling still fits when only three bytes remain.
            leaf = "." + std::to_string(100 + attempt).substr(1);
            if (leaf.size() > target.limit) leaf.erase(0, leaf.size() - target.limit);
        }
        tmp = prefix + leaf;
        if (step && step->ready) {
            tmp = step->temporary;
            progress.staged_holes = true; // Always compare resumed bytes before publication.
            for (size_t i = 0; i < step->ready + !step->scratch.empty(); ++i) {
                auto &saved = progress.log->current->plan->tree[step->index + i];
                tree[i].staged = saved.staged;
                tree[i].staged_owner = saved.staged_owner - step->index;
            }
            r = stage(progress, tree, src, tmp, step->ready, step->finalized);
            break;
        }
        if (tmp == dst) { r = fail(EEXIST, tr("temporary name", "nazwa tymczasowa")); continue; }
        if (document) {
            progress.phase = Phase::Copying;
            r = copy_file(progress, tree.front(), src, tmp, fd);
            if (r.ok) ++progress.entries;
        } else r = stage(progress, tree, src, tmp, 0);
        if (r.ok || tree.front().staged.filesystem || (r.error != EEXIST && r.error != ELOOP)) break;
    }
    flush(fd, r);
    if (r.ok && target.saving_template && same_object(tree.front().source, expected.directory))
        ++tree.front().source.changes; // Selected siblings in Templates: our hidden staging root.
    if (r.ok && (target.saving_template || document || expected.moving || progress.staged_holes || (progress.log && progress.log->project))) {
        Source current;
        if (document || expected.moving) r = pin_parent(src, current, from.version);
        if (r.ok) r = pin_parent(tmp, current, expected.directory);
        if (r.ok) r = compare_tree(progress, tree, src, tmp, Phase::ComparingStage);
    }
    bool published = false;
    if (r.ok) {
        progress.phase = Phase::Verifying;
        // The backend checks this fence while holding the rename lock. A
        // concurrent unrelated write may require another validation pass.
        for (int pass = 0; pass < 8; ++pass) {
            if (progress.log && !pass) {
                r = before_publish(*progress.log, tree, dst, tmp, target.naming);
                if (!r.ok) break;
            }
            auto epoch = szpont_tree_epoch();
            file_version_t directory{};
            if (retry([&] { return fversion(fd, &directory); })) { r = fail(errno, tr("identify destination", "identyfikacja celu")); break; }
            Source current;
            r = pin_parent(dst, current, expected.directory);
            if (r.ok && target.saving_template) {
                auto staged_parent = expected.directory;
                ++staged_parent.changes;
                if (!same(directory, staged_parent)) r = fail(EAGAIN, tr("template folder changed", "katalog szablonów zmieniony"));
            }
            if (r.ok && from.version.filesystem) r = pin_parent(src, current, from.version);
            if (r.ok && progress.log) r = check_comparison_fence(*progress.log, dst);
            if (r.ok && progress.log) r = manifest_fence(*progress.log);
            if (!r.ok) break;
            if (merge) {
                r = merge->verify();
                if (!r.ok) break;
            }
            r = validate(progress, tree, src, false);
            if (r.ok) r = validate(progress, tree, tmp, true);
            if (r.ok && progress.log) {
                for (auto &e : tree) {
                    if (!S_ISREG(e.st.st_mode) || e.st.st_nlink < 2) continue;
                    auto &copies = progress.log->copies;
                    auto it = copies.find({expected.directory.filesystem, version_key(e.source)});
                    if (it == copies.end()) continue;
                    const auto &anchor = it->second.front();
                    r = check(anchor.path, anchor.entry->staged);
                    if (!r.ok) break;
                }
            }
            if (r.ok && expected.replace.filesystem) r = check(dst, expected.replace);
            if (!r.ok) break;
            if (!progress.commit()) { r = cancelled(); break; }
            progress.phase = Phase::Publishing;
            if (!retry([&] {
                if (expected.replace.filesystem)
                    return szpont_publish_sibling(tmp.c_str(), dst.c_str(), &tree.front().staged,
                                                  &expected.replace, &directory, epoch);
                return szpont_publish_tree(tmp.c_str(), dst.c_str(), &tree.front().staged, &directory, epoch);
            })) {
                published = true;
                break;
            }
            r = fail(errno, tr("publish destination", "publikacja celu"));
            const bool collision = target.occupied(r.error);
            if (!collision && r.error != EAGAIN) {
                // A failed final flush may follow a successful rename. Never
                // remove the source on this ambiguous durability path.
                file_version_t actual{};
                published = !r.conflict && !szpont_lversion(dst.c_str(), &actual) &&
                            same(actual, tree.front().staged) &&
                            szpont_lversion(tmp.c_str(), &actual) && errno == ENOENT;
                break;
            }
            progress.gate = Gate::Open;
            // A stop requested during the failed commit could not close the gate.
            if (progress.stop) { r = cancelled(); break; }
            if (collision) {
                if (step && progress.log->current->plan->subset && progress.log->current->plan->tree[step->index].shared_parent) {
                    r = fail(EAGAIN, tr("shared destination appeared", "pojawił się wspólny cel"));
                    break;
                }
                r = target.next(progress, src, expected, S_ISREG(tree.front().st.st_mode) && link_text.empty());
                if (!r.ok || r.skipped) break;
                pass = -1; // The new candidate has its own bounded epoch retries.
            }
            progress.phase = Phase::Verifying;
        }
    }
    if (published) {
        progress.phase = Phase::Syncing;
        if (progress.log && r.ok) r = awaiting_sync(*progress.log);
        flush(fd, r);
    }
    finish(fd, r);
    if (!published) {
        if (r.skipped && merge) {
            // The merge cursor accounts for skipped branches separately.
            progress.entries -= tree.size();
            for (const auto &e : tree) progress.bytes -= payload(e);
        }
        if (step && step->ready && !r.skipped) {
            r.detail += tr("; staging retained: ", "; zachowano kopię tymczasową: ") + tmp;
            return r;
        }
        auto cleanup = erase(progress, tree, tmp, true);
        if (cleanup.ok && step && !progress.log->error && !step->temporary.empty()) {
            step->temporary.clear();
            step->published_name.clear();
            step->mutation = step->alias_owner = step->initial_mode = 0;
            step->ready = 0;
            step->finalized = 0;
            for (size_t i = step->index; i < step->end; ++i) {
                auto &entry = progress.log->current->plan->tree[i];
                entry.staged = {};
                entry.staged_owner = i;
                entry.merged_suffix.clear();
            }
            auto saved = checkpoint(*progress.log);
            if (!saved.ok) return saved;
        }
        if (!cleanup.ok) {
            if (r.skipped) r = cleanup;
            r.cleanup_failed = true;
            r.detail += tr("; temporary data retained: ", "; zachowano dane tymczasowe: ") + tmp;
        }
        return r;
    }
    if (r.ok && progress.log) r = published_step(*progress.log, false);
    const bool sync_failed = !r.ok;
    size_t remaining = tree.size();
    if (expected.moving) {
        // Publication and source removal are distinct commit points. A stop
        // during rename or fsync must still veto the first unlink.
        progress.gate = Gate::Open;
        if (r.ok && progress.stop) r = cancelled();
        Source current;
        if (r.ok) r = pin_parent(src, current, from.version);
        if (r.ok) r = pin_parent(dst, current, expected.directory);
        if (r.ok) r = compare_tree(progress, tree, src, dst, Phase::ComparingPublished);
        progress.phase = Phase::Verifying;
        if (r.ok) r = validate(progress, tree, dst, true);
        if (r.ok) r = validate(progress, tree, src, false);
        if (r.ok && merge) {
            const auto branch = dst.substr(merge->folders.front().destination.path.size());
            for (size_t i = 0; i < tree.size(); ++i) {
                auto &saved = merge->entries[merge->index + i];
                saved.staged = tree[tree[i].staged_owner].staged;
                if (branch != merge->entries[merge->index].suffix) saved.merged_suffix = branch + tree[i].suffix;
            }
        }
        if (r.ok && !merge) {
            progress.entries = 0;
            progress.bytes = 0;
            r = pin_parent(src, current, from.version);
            if (r.ok) r = erase(progress, tree, src, false, dst, &current.version, false, &remaining, &expected.directory);
        }
        r.source_retained = merge || (!r.ok && !r.partial && !r.published);
    }
    r.sync_failed = sync_failed;
    r.published = true;
    r.created = tree.front().staged;
    r.published_name = dst.substr(prefix.size());
    if (expected.replace.filesystem) {
        progress.irreversible = true;
        auto &journal = progress.journal;
        journal.erase(std::remove_if(journal.begin(), journal.end(), [&](const auto &item) {
            return item->published == dst;
        }), journal.end());
    } else if (undo && (r.source_retained || r.partial)) {
        // Cross-volume undo has published the original. Retry only cleanup,
        // fencing the remaining prefix against the exact restored versions.
        tree.resize(remaining);
        undo->tree = std::move(tree);
        undo->retained = true;
    } else if (!undo) {
        // Publication preserves staged versions. Reading them back now could
        // accidentally authorize deletion of a concurrent writer's changes.
        for (size_t i = tree.size(); i-- > 0;) {
            auto &e = tree[i];
            auto original = e.source;
            e.source = tree[e.staged_owner].staged;
            if (r.source_retained) e.staged = original;
        }
        progress.journal.push_back(std::make_shared<Receipt>(Receipt{
            dst, expected.moving ? src : "", expected.directory, from.version, std::move(tree), r.source_retained}));
    }
    return r;
}

bool persistent_volume(const file_version_t &v) { return v.filesystem >> 63; }

file_version_t renamed_version(const Entry &entry, bool changed_parent) {
    auto version = entry.source;
    // Ext2 edits '..' and the inode on cross-parent directory moves.
    // tmpfs changes only the two containing directories.
    if (changed_parent && S_ISDIR(entry.st.st_mode) && persistent_volume(version)) ++version.changes;
    return version;
}

// The guarded rename checks the source, destination parent and epoch under
// the filesystem lock. Ext2 can still fail writing parent inodes after the
// old name is gone, and a successful rename is not a device flush.
Result publish_move(Progress &progress, const std::string &src, Publication &target,
                    const Transfer &expected, const Source &from, const Tree &tree, MergeCursor *merge) {
    const auto &dst = target.path;
    for (int pass = 0; pass < 8; ++pass) {
        progress.phase = Phase::Verifying;
        if (progress.log && !pass) {
            auto saved = before_publish(*progress.log, tree, dst, {}, target.naming);
            if (!saved.ok) return saved;
        }
        auto epoch = szpont_tree_epoch();
        Source current;
        auto r = pin_parent(src, current, from.version);
        if (r.ok && progress.log) r = manifest_fence(*progress.log);
        if (r.ok && merge) r = merge->verify();
        if (r.ok && merge && progress.log->step->protected_target)
            r = check(progress.log->step->backup, progress.log->step->replace);
        if (r.ok) r = pin_parent(dst, current, expected.directory);
        if (r.ok && target.naming == Naming::Fixed && !same(current.version, expected.directory))
            return fail(EAGAIN, tr("destination directory changed", "katalog docelowy zmieniony"));
        if (r.ok) r = validate(progress, tree, src, false);
        if (!r.ok) return r;
        if (!progress.commit()) return cancelled();
        progress.phase = Phase::Publishing;
        if (!szpont_publish_tree(src.c_str(), dst.c_str(), &expected.source, &current.version, epoch)) {
            r.published = true;
            return r;
        }
        const int error = errno;
        r = fail(error, tr("move source", "przenoszenie źródła"));
        const bool collision = target.occupied(error);
        if (!r.conflict) {
            // Never replay an interrupted rename without accounting for a
            // possible commit. Check both names under the pinned parents.
            file_version_t actual{};
            int rc = retry([&] { return szpont_lversion(src.c_str(), &actual); });
            if (rc && errno == ENOENT) {
                r.published = check(dst, renamed_version(tree.front(), !same_object(from.version, expected.directory))).ok &&
                              pin_parent(src, current, from.version).ok &&
                              pin_parent(dst, current, expected.directory).ok;
                return r;
            }
            if (error != EINTR || rc || !same(actual, expected.source)) return r;
        } else if (!collision && (error != EAGAIN || epoch == szpont_tree_epoch())) return r;
        progress.gate = Gate::Open;
        if (progress.stop) return cancelled();
        if (collision) {
            r = target.next(progress, src, expected, S_ISREG(tree.front().st.st_mode));
            if (!r.ok || r.skipped) return r;
            pass = -1;
        }
    }
    return fail(EAGAIN, tr("move interrupted by filesystem changes", "przenoszenie przerwane przez zmiany systemu plików"));
}

Result transfer(Progress &progress, const std::string &src, const std::string &path, const Transfer &expected,
                Receipt *undo = nullptr, Naming naming = Naming::Fixed, MergeCursor *merge = nullptr,
                Tree *planned = nullptr) {
    Publication target(path, naming);
    const auto &dst = target.path;
    if (!fits(src) || !fits(dst)) return fail(ENAMETOOLONG, tr("invalid path", "błędna ścieżka"));
    struct stat st{};
    if (retry([&] { return lstat(src.c_str(), &st); })) return fail(errno, tr("inspect source", "kontrola źródła"));
    if (S_ISDIR(st.st_mode) && !(naming == Naming::Alternate && src == dst) && descendant(src, dst))
        return fail(EINVAL, tr("destination is inside source", "cel wewnątrz źródła"));
    const bool staged_copy = progress.log && (progress.log->step->ready || progress.log->current->plan->subset);
    if (expected.moving && !staged_copy && !expected.replace.filesystem &&
        expected.source.filesystem == expected.directory.filesystem) {
        Source from;
        auto r = pin_parent(src, from, undo ? undo->parent : expected.source_parent);
        if (!r.ok) return r;
        Tree snapshot_tree;
        if (!planned && !undo) {
            r = snapshot(progress, snapshot_tree, src);
            if (!r.ok) return r;
            if (!same(snapshot_tree.front().source, expected.source)) return fail(EAGAIN, tr("source replaced", "źródło podmienione"));
        }
        const auto &tree = undo ? undo->tree : planned ? *planned : snapshot_tree;
        r = target.prepare(progress, tree);
        if (!r.ok) return r;
        const auto to = parent_of(dst);
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        int destination = retry([&] { return open(to.c_str(), flags); });
        if (destination < 0) return fail(errno, tr("open destination directory", "otwarcie katalogu docelowego"));
        r = target.check_directory(destination, expected.directory);
        int source = -1;
        if (r.ok && !same_object(from.version, expected.directory)) {
            source = retry([&] { return open(from.path.c_str(), flags); });
            r = source < 0 ? fail(errno, tr("open source directory", "otwarcie katalogu źródłowego")) : check(from.path, from.version, source);
        }
        if (r.ok) r = publish_move(progress, src, target, expected, from, tree, merge);

        // Flush both descriptors even after a late publication error or a
        // failed first fsync. Never resolve either directory again for sync.
        auto sync = ok();
        if (r.published) {
            progress.phase = Phase::Syncing;
            if (progress.log && r.ok) r = awaiting_sync(*progress.log);
            flush(destination, sync);
            if (source >= 0 && retry([&] { return fsync(source); }) && sync.ok)
                sync = fail(errno, tr("sync source directory", "synchronizacja katalogu źródłowego"));
        }
        finish(destination, sync);
        if (source >= 0) finish(source, sync);
        if (!r.published) return r;
        if (r.ok && !sync.ok) r = std::move(sync);
        if (r.ok && progress.log) r = published_step(*progress.log, true);
        r.published = true;
        r.sync_failed = !r.ok;
        r.conflict = false;
        r.published_name = dst.substr(target.prefix.size());
        if (!undo && !merge) progress.journal.push_back(std::make_shared<Receipt>(Receipt{
            dst, src, expected.directory, from.version, planned ? *planned : std::move(snapshot_tree)}));
        return r;
    }
    return publish_copy(progress, src, target, expected, merge, undo, {}, planned);
}

std::string parent_of(const std::string &path) {
    return path.substr(0, std::max<size_t>(1, path.find_last_of('/')));
}

bool inside(const std::string &path, const std::string &root) {
    return path == root || path.rfind(root + "/", 0) == 0;
}

using GuardedPath = Source;

// Walk components without following links. For restore, remember the deepest
// existing directory at confirmation time, including its mutation counter.
Result directories(const std::string &path, GuardedPath &last, const std::string &private_root = {},
                   bool create = false, bool allow_missing = false, Request *moving = nullptr) {
    if (path.empty() || path.front() != '/' || (path != "/" && !fits(path))) return fail(EINVAL, tr("directory path", "ścieżka katalogu"));
    last.path = "/";
    for (size_t pos = 1; pos < path.size();) {
        auto end = path.find('/', pos);
        auto part = path.substr(pos, end - pos);
        if (part.empty() || part == "." || part == ".." || part.size() >= 128) return fail(EINVAL, tr("directory component", "składnik ścieżki"));
        auto prefix = path.substr(0, end);
        struct stat st{};
        if (lstat(prefix.c_str(), &st)) {
            if (errno != ENOENT) return fail(errno, tr("inspect directory", "kontrola katalogu"));
            if (allow_missing) break;
            if (!create) return fail(ENOENT, tr("missing directory", "brak katalogu"));
            if (!mkdir(prefix.c_str(), 0700)) {
                // First use can create .local directly in the selected folder.
                if (moving && last.path == parent_of(moving->source)) ++moving->directory.changes;
            } else if (errno != EEXIST) return fail(errno, tr("create Trash directory", "tworzenie katalogu kosza"));
            if (lstat(prefix.c_str(), &st)) return fail(errno, tr("inspect Trash directory", "kontrola katalogu kosza"));
        }
        if (!S_ISDIR(st.st_mode)) return fail(S_ISLNK(st.st_mode) ? ELOOP : ENOTDIR, tr("directory component", "składnik ścieżki"));
        if (!private_root.empty() && inside(prefix, private_root) &&
            (st.st_uid != geteuid() || (st.st_mode & 0777) != 0700)) return fail(EACCES, tr("Trash must be private", "kosz musi być prywatny"));
        last.path = prefix;
        if (end == std::string::npos) break;
        pos = end + 1;
    }
    if (szpont_lversion(last.path.c_str(), &last.version)) return fail(errno, tr("identify directory", "identyfikacja katalogu"));
    return ok();
}

Result pin_parent(const std::string &path, Source &parent, const file_version_t &expected) {
    auto r = directories(parent_of(path), parent);
    if (r.ok && expected.filesystem && !same_object(expected, parent.version)) return fail(EAGAIN, tr("parent replaced", "katalog nadrzędny podmieniony"));
    return r;
}

#include "DirectoryTemplates.inc"
#include "TemplatePublication.hpp"

Result scan_templates(Progress &p, const std::string &path) {
    if (path == "/" || reserved_trash_path(path)) return fail(EACCES, tr("template folder", "katalog szablonów"));
    Source folder;
    auto result = directories(path, folder);
    if (!result.ok) return result;
    int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
    if (fd < 0) return fail(errno, tr("open template folder", "otwarcie katalogu szablonów"));
    DIR *dir = fdopendir(fd);
    if (!dir) {
        result = fail(errno, tr("read template folder", "odczyt katalogu szablonów"));
        finish(fd, result);
        return result;
    }
    result = check(path, folder.version, fd);
    struct stat st{};
    if (result.ok && fstat(fd, &st)) result = fail(errno, tr("inspect template folder", "kontrola katalogu szablonów"));
    if (result.ok && (st.st_uid != geteuid() || (st.st_mode & 0022)))
        result = fail(EACCES, tr("unsafe template folder", "niebezpieczny katalog szablonów"));
    while (result.ok && !p.cancelled()) {
        errno = 0;
        auto *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) result = fail(errno, tr("read templates", "odczyt szablonów"));
            break;
        }
        std::string name(entry->d_name);
        if (name.empty() || name.front() == '.' || name.find('/') != name.npos ||
            std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; })) continue;
        Source file{path + "/" + name};
        if (!fits(file.path) || szpont_lversion(file.path.c_str(), &file.version) ||
            lstat(file.path.c_str(), &st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || st.st_size < 0 ||
            st.st_uid != geteuid() || (st.st_mode & 0022) || !check(file.path, file.version).ok) continue;
        DocumentTemplate doc{std::move(file), folder.version};
        if (S_ISDIR(st.st_mode)) {
            if (!scan_project(p, doc)) continue;
        } else {
            doc.size = st.st_size;
            ++p.total_entries;
        }
        result.templates.push_back(std::move(doc));
    }
    if (closedir(dir) && result.ok) result = fail(errno, tr("close template folder", "zamknięcie katalogu szablonów"));
    if (p.cancelled()) return cancelled();
    if (!result.ok) return result;
    auto verified = check(path, folder.version);
    if (!verified.ok) return verified;
    std::sort(result.templates.begin(), result.templates.end(), [](const auto &a, const auto &b) {
        return a.file.path < b.file.path;
    });
    return result;
}

Result create_from_template(Progress &p, const Request &req, const std::string &dst) {
    const auto &doc = req.document_template;
    const auto &src = doc.file.path;
    if (!fits(src) || src.front() != '/' || src.find('\0') != src.npos || reserved_trash_path(src) ||
        !doc.directory.filesystem || !doc.file.version.filesystem || !req.directory.filesystem)
        return fail(EINVAL, tr("invalid template", "błędny szablon"));
    Source parent;
    auto r = pin_parent(dst, parent, req.directory);
    if (!r.ok) return r;
    struct stat st{};
    if (!lstat(dst.c_str(), &st)) return fail(EEXIST, tr("document name", "nazwa dokumentu"));
    if (errno != ENOENT) return fail(errno, tr("inspect document name", "kontrola nazwy dokumentu"));
    // Fixed never chooses an alternate name or replaces a late arrival.
    Publication target(dst, Naming::Fixed);
    r = publish_copy(p, src, target, {doc.file.version, parent.version, false}, nullptr, nullptr, {}, nullptr, &doc);
    if (!r.published && !r.cleanup_failed && r.error == EAGAIN && !lstat(dst.c_str(), &st))
        return fail(EEXIST, tr("document name", "nazwa dokumentu"));
    return r;
}

Result create_link(Progress &p, const Request &req) {
    const auto &src = req.source;
    if (!fits(src) || src.front() != '/' || src.find('\0') != std::string::npos ||
        parent_of(src) != req.destination || !req.directory.filesystem || !req.version.filesystem ||
        (req.link_text != src && req.link_text != src.substr(src.find_last_of('/') + 1)) ||
        req.name.empty() || req.name == "." || req.name == ".." || req.name.find('/') != std::string::npos ||
        req.name.find('\0') != std::string::npos) return fail(EINVAL, tr("invalid link", "błędne dowiązanie"));
    auto dst = src.substr(0, src.find_last_of('/') + 1) + req.name;
    if (!fits(dst)) return fail(ENAMETOOLONG, tr("link name", "nazwa dowiązania"));
    if (reserved_trash_path(src) || reserved_trash_path(dst)) return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));
    Source parent;
    auto r = pin_parent(src, parent, req.directory);
    if (!r.ok) return r;
    struct stat st{};
    if (lstat(src.c_str(), &st)) return fail(errno, tr("inspect link target", "kontrola celu dowiązania"));
    if (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode)) return fail(EINVAL, tr("select a document or folder", "wybierz dokument lub katalog"));
    r = check(src, req.version);
    if (!r.ok) return r;
    Publication target(dst, Naming::Ask);
    // Avoid leaving a staged sibling in the folder while a known conflict
    // awaits a decision. Publication still checks for late arrivals.
    if (!lstat(dst.c_str(), &st)) {
        Conflict conflict{};
        conflict.existing.file.path = dst;
        auto choice = ask_conflict(p, conflict);
        if (p.stop) return cancelled();
        if (choice != Decision::KeepBoth) { r.skipped = true; return r; }
        target.naming = Naming::Alternate;
    } else if (errno != ENOENT) return fail(errno, tr("inspect link name", "kontrola nazwy dowiązania"));
    return publish_copy(p, src, target, {req.version, req.directory, false}, nullptr, nullptr, req.link_text);
}

// realpath is lexical on SzpontOS. Expand one component at a time so that
// '..' after a directory link refers to the resolved directory's parent.
Result locate_link(Progress &p, const Request &req) {
    auto epoch = szpont_tree_epoch();
    Source parent;
    auto r = pin_parent(req.source, parent, req.directory);
    if (!r.ok) return r;
    r = check(req.source, req.version);
    if (!r.ok) return r;
    std::string path = parent.path, rest = req.source.substr(req.source.find_last_of('/') + 1);
    unsigned hops = 0;
    while (!rest.empty()) {
        if (p.cancelled()) return cancelled();
        auto slash = rest.find('/');
        auto part = rest.substr(0, slash);
        rest.erase(0, slash == std::string::npos ? rest.size() : slash + 1);
        if (part.empty() || part == ".") continue;
        if (part == "..") { path = parent_of(path); continue; }
        auto next = (path == "/" ? "" : path) + "/" + part;
        if (!fits(next)) return fail(ENAMETOOLONG, tr("link target", "cel dowiązania"));
        struct stat st{};
        if (lstat(next.c_str(), &st)) return fail(errno, tr("cannot locate link target", "nie można znaleźć celu dowiązania"));
        if (!S_ISLNK(st.st_mode)) {
            if (slash != std::string::npos && !S_ISDIR(st.st_mode)) return fail(ENOTDIR, tr("link target", "cel dowiązania"));
            path = std::move(next);
            continue;
        }
        if (++hops > 40) return fail(ELOOP, tr("cyclic or too deeply nested link", "cykliczne lub zbyt głębokie dowiązanie"));
        char buf[path_limit + 1];
        auto n = retry([&] { return readlink(next.c_str(), buf, sizeof(buf)); });
        if (n <= 0 || size_t(n) >= sizeof(buf)) return fail(n < 0 ? errno : EINVAL, tr("read link", "odczyt dowiązania"));
        if (buf[0] == '/') path = "/";
        rest = std::string(buf, n) + (slash == std::string::npos ? "" : "/" + rest);
    }
    Source target{path};
    if (!hops || reserved_trash_path(path)) return fail(EACCES, tr("invalid link target", "błędny cel dowiązania"));
    if (szpont_lversion(path.c_str(), &target.version)) return fail(errno, tr("identify link target", "identyfikacja celu dowiązania"));
    struct stat via{}, direct{};
    if (stat(req.source.c_str(), &via) || lstat(path.c_str(), &direct)) return fail(errno, tr("verify link target", "weryfikacja celu dowiązania"));
    if (via.st_dev != direct.st_dev || via.st_ino != direct.st_ino || epoch != szpont_tree_epoch())
        return fail(EAGAIN, tr("link target changed", "cel dowiązania zmieniony"));
    r.selection.push_back(std::move(target));
    return r;
}

Result MergeCursor::verify() const {
    // Rewalk the components above both roots under the publication epoch too.
    for (const auto *parent : {&source_parent, &destination_parent}) {
        Source current;
        auto r = directories(parent->path, current);
        if (!r.ok) return r;
        if (!same_object(parent->version, current.version)) return fail(EAGAIN, tr("merge parent replaced", "katalog nadrzędny scalania podmieniony"));
    }
    for (const auto &folder : folders) {
        auto r = check(folder.source.path, folder.source.version);
        if (!r.ok) return r;
        file_version_t current{};
        if (retry([&] { return szpont_lversion(folder.destination.path.c_str(), &current); }))
            return fail(errno, tr("verify merge folder", "weryfikacja katalogu scalania"));
        // Our own staging and publication change the destination counter.
        if (!same_object(folder.destination.version, current)) return fail(EAGAIN, tr("merge folder replaced", "katalog scalania podmieniony"));
    }
    return ok();
}

// VFS instance IDs are valid for one mount only. Walk upwards from the
// source parent, never through the selected item (which may be a symlink).
Result mount_root(std::string path, unsigned long filesystem, std::string &volume) {
    while (path != "/") {
        auto parent = parent_of(path);
        file_version_t id{};
        if (szpont_lversion(parent.c_str(), &id)) {
            if (errno == ENOTSUP) break;
            return fail(errno, tr("identify volume", "identyfikacja woluminu"));
        }
        if (id.filesystem != filesystem) break;
        path = parent;
    }
    volume = path;
    return ok();
}

std::string local_root(const std::string &volume, bool shared) {
    return (volume == "/" ? "" : volume) + std::string(shared ? "/.Trash/" : "/.Trash-") + std::to_string(geteuid());
}

Result check_volume(const std::string &path, unsigned long filesystem, bool shared = false) {
    GuardedPath dir;
    auto r = directories(path, dir);
    if (!r.ok) return r;
    if (dir.version.filesystem != filesystem) return fail(EXDEV, tr("Trash volume changed", "wolumin kosza zmieniony"));
    if (shared) {
        struct stat st{};
        if (lstat(path.c_str(), &st)) return fail(errno, tr("inspect shared Trash", "kontrola wspólnego kosza"));
        if (!S_ISDIR(st.st_mode) || !(st.st_mode & S_ISVTX) || (st.st_uid && st.st_uid != geteuid()))
            return fail(EACCES, tr("unsafe shared Trash", "niebezpieczny wspólny kosz"));
    }
    return ok();
}

struct Trash {
    std::string root;
    std::string volume = trash_volume(root);
    GuardedPath files{}, info{};

    Result open(bool create, unsigned long filesystem, Request *moving = nullptr) {
        if (!volume.empty()) {
            auto r = check_volume(volume, filesystem);
            if (!r.ok) return r;
            std::string actual;
            r = mount_root(volume, filesystem, actual);
            if (!r.ok) return r;
            if (actual != volume) return fail(EXDEV, tr("volume no longer mounted", "wolumin odmontowany"));
            if (root == local_root(volume, true)) {
                r = check_volume(parent_of(root), filesystem, true);
                if (!r.ok) return r;
            }
        }
        GuardedPath base;
        auto r = directories(root, base, root, create, false, moving);
        if (!r.ok) return r;
        if (filesystem && base.version.filesystem != filesystem) return fail(EXDEV, tr("Trash root changed", "katalog główny kosza zmieniony"));
        r = directories(root + "/files", files, root, create);
        if (r.ok) r = directories(root + "/info", info, root, create);
        if (r.ok && (files.version.filesystem != base.version.filesystem || info.version.filesystem != base.version.filesystem))
            return fail(EXDEV, tr("Trash directories", "katalogi kosza"));
        return r;
    }
    std::string metadata(const std::string &path) const {
        return info.path + path.substr(path.find_last_of('/')) + ".trashinfo";
    }
};

Result select_trash(Request &req, Trash &trash) {
    GuardedPath source, home;
    auto r = directories(parent_of(req.source), source);
    if (!r.ok) return r;
    if (!same(source.version, req.directory) || source.version.filesystem != req.version.filesystem)
        return fail(EAGAIN, tr("source volume changed", "wolumin źródłowy zmieniony"));
    r = check(req.source, req.version);
    if (!r.ok) return r;
    if (reserved_trash_path(req.source) || inside(req.source, trash.root) || inside(trash.root, req.source))
        return fail(EINVAL, tr("cannot move Trash", "nie można przenieść kosza"));
    auto fs = req.version.filesystem;
    r = directories(parent_of(trash.root), home, {}, false, true);
    if (r.ok && home.version.filesystem == fs) return trash.open(true, fs, &req);

    std::string volume;
    r = mount_root(source.path, fs, volume);
    if (!r.ok) return r;
    for (bool shared : {true, false}) {
        trash = Trash{local_root(volume, shared)};
        r = trash.open(true, fs, &req);
        if (r.ok) {
            req.destination = trash.root;
            return r;
        }
        if (r.error == EROFS || r.error == EIO) break;
    }
    r.detail = tr("No safe Trash on ", "Brak bezpiecznego kosza na ") + volume + ": " + r.detail;
    return r;
}

void cleanup(const GuardedPath &entry, Result &r, const std::string &payload_path = {}) {
    int error = EAGAIN;
    for (int pass = 0; entry.version.filesystem && pass < 8; ++pass) {
        unsigned long epoch = 0;
        if (!payload_path.empty()) {
            // Do not detach a sidecar from a newly arrived Trash entry.
            epoch = szpont_tree_epoch();
            struct stat st{};
            if (!lstat(payload_path.c_str(), &st)) break;
            if (errno != ENOENT) { error = errno; break; }
        }
        if (!szpont_publish_tree(entry.path.c_str(), nullptr, &entry.version, nullptr, epoch)) return;
        error = errno;
        if (!epoch || error != EAGAIN || epoch == szpont_tree_epoch()) break;
    }
    if (r.ok) r = fail(error, tr("cleanup", "porządkowanie"));
    r.cleanup_failed = true;
    r.detail += tr("; retained: ", "; zachowano: ") + entry.path;
}

Result sync_folder(const std::string &path, const file_version_t &expected = {}) {
    int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); });
    if (fd < 0) return fail(errno, tr("open folder for sync", "otwarcie katalogu do synchronizacji"));
    auto r = ok();
    if (expected.filesystem) {
        file_version_t actual{};
        if (retry([&] { return fversion(fd, &actual); })) r = fail(errno, tr("identify sync folder", "identyfikacja katalogu synchronizacji"));
        else if (!same_object(expected, actual)) r = fail(EAGAIN, tr("sync folder replaced", "katalog synchronizacji podmieniony"));
    }
    flush(fd, r);
    finish(fd, r);
    return r;
}

Result write_info(int fd, GuardedPath &info, const std::string &data, const Trash &trash) {
    Result r = ok();
    struct stat st{};
    if (fversion(fd, &info.version) || fstat(fd, &st)) r = fail(errno, tr("identify metadata", "identyfikacja metadanych"));
    else if (info.version.changes || info.version.filesystem != trash.info.version.filesystem || !S_ISREG(st.st_mode) ||
             st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077)) {
        info.version = {};
        r = fail(EAGAIN, tr("metadata changed", "metadane zmienione"));
    }
    // O_NOFOLLOW covers only the leaf. Before writing the original path,
    // verify that the reservation landed in the inspected private directory.
    auto parent = trash.info.version;
    ++parent.changes;
    if (r.ok) r = check(trash.info.path, parent);
    if (r.ok) r = check(info.path, info.version);
    for (size_t offset = 0; r.ok && offset < data.size();) {
        auto n = retry([&] { return write(fd, data.data() + offset, data.size() - offset); });
        if (n <= 0) { r = fail(n ? errno : EIO, tr("write metadata", "zapis metadanych")); break; }
        offset += n;
        ++info.version.changes;
    }
    flush(fd, r);
    if (r.ok) r = check(info.path, info.version, fd);
    finish(fd, r);
    return r.ok ? sync_folder(parent_of(info.path)) : r;
}

// The epoch binds the source directory and sidecar checks to the kernel's
// no-replace rename. Never fall back to copy/unlink across filesystems.
Result relocate(Progress &progress, const Request &req, const GuardedPath &info,
                const GuardedPath &parent, const std::string &destination, const Trash &trash) {
    if (req.version.filesystem != parent.version.filesystem) return fail(EXDEV, tr("atomic move", "przenoszenie atomowe"));
    progress.phase = Phase::Verifying;
    for (int pass = 0; pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        GuardedPath from, to, records;
        auto r = directories(parent_of(req.source), from, req.destination);
        if (r.ok) r = directories(parent.path, to, req.destination);
        if (r.ok) r = directories(parent_of(info.path), records, req.destination);
        if (r.ok && !same_object(records.version, trash.info.version)) return fail(EAGAIN, tr("Trash info folder replaced", "katalog informacji kosza podmieniony"));
        auto volume = trash_volume(req.destination);
        if (r.ok && !volume.empty() && req.destination == local_root(volume, true))
            r = check_volume(parent_of(req.destination), req.version.filesystem, true);
        if (r.ok) r = check(info.path, info.version);
        // Bind every survivor to the same tree epoch as the no-replace move.
        if (r.ok && req.keepers) for (const auto &keeper : *req.keepers) {
            if (progress.cancelled()) return cancelled();
            DuplicateSearch::Handle survivor;
            size_t size;
            if (!survivor.document(keeper, size)) return fail(EAGAIN, tr("kept document changed", "zachowany dokument zmieniony"));
        }
        if (!r.ok) return r;
        if (!same(from.version, req.directory) || !same(to.version, parent.version)) return fail(EAGAIN, tr("folder changed", "katalog zmieniony"));
        if (!progress.commit()) return cancelled();
        progress.phase = Phase::Publishing;
        if (!szpont_publish_tree(req.source.c_str(), destination.c_str(), &req.version, &parent.version, epoch)) {
            r = sync_folder(to.path);
            if (r.ok) r = sync_folder(from.path);
            r.published = true;
            return r;
        }
        int error = errno;
        if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
        r = fail(error, tr("move item", "przenoszenie elementu"));
        if (!check(req.source, req.version).ok) {
            // I/O errors can follow the actual rename. Keep the recovery record.
            r.published = check(destination, req.version).ok;
            r.cleanup_failed = true;
            r.detail += tr("; check ", "; sprawdź ") + destination + tr("; recovery record: ", "; zapis odzyskiwania: ") + info.path;
        }
        return r;
    }
    return fail(EAGAIN, tr("filesystem busy", "system plików zajęty"));
}

enum class TrashPhase : unsigned { Planned, Reserving, Ready, Done };
struct TrashStep {
    TrashItem item;
    std::string root, destination;
    file_version_t parent{}, metadata{};
    TrashPhase phase{};
    Receipt removal{};
};
struct TrashBatch {
    UndoJournal &journal;
    std::map<std::string, file_version_t> directories, created;
    TrashStep *step{};
    DuplicateKeepers compared{};
    Result prepare(const Trash &, const std::string &, file_version_t, file_version_t);
    Result remember(const Source &folder);
};

// Never expose a .trashinfo until its exact version is durable in the log.
// The staging name fits even at the VFS path limit.
std::string pending_info(const std::string &path) {
    return path.substr(0, path.size() - strlen(".trashinfo")) + ".szpart";
}

Result publish_info(const Trash &trash, const Source &info) {
    auto temp = pending_info(info.path);
    for (unsigned pass = 0; pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        Source dir;
        auto r = directories(trash.info.path, dir, trash.root);
        if (!r.ok) return r;
        if (!same_object(dir.version, trash.info.version)) return fail(EAGAIN, tr("Trash info folder replaced", "katalog informacji kosza podmieniony"));
        if (!szpont_publish_sibling(temp.c_str(), info.path.c_str(), &info.version, nullptr, &dir.version, epoch))
            return sync_folder(dir.path, dir.version);
        int error = errno;
        if (error != EAGAIN || epoch == szpont_tree_epoch()) return fail(error, tr("publish Trash metadata", "publikacja metadanych kosza"));
    }
    return fail(EAGAIN, tr("Trash metadata busy", "metadane kosza zajęte"));
}

Result move_to_trash(Progress &progress, const Request &req, const Trash &trash, TrashBatch &batch) {
    if (!fits(req.source) || req.source.front() != '/' || inside(req.source, trash.root) || inside(trash.root, req.source))
        return fail(EINVAL, tr("cannot trash this path", "nie można przenieść tej ścieżki do kosza"));
    if (req.version.filesystem != trash.files.version.filesystem) return fail(EXDEV, tr("Trash is on another filesystem", "kosz na innym systemie plików"));
    time_t now = time(nullptr);
    struct tm local{};
    char date[32];
    if (now == (time_t)-1 || !localtime_r(&now, &local) ||
        !strftime(date, sizeof(date), "%Y-%m-%dT%H:%M:%S", &local)) return fail(EIO, tr("deletion time", "czas usunięcia"));
    auto original = trash.volume.empty() ? req.source : req.source.substr(trash.volume == "/" ? 1 : trash.volume.size() + 1);
    auto data = "[Trash Info]\nPath=" + encode_path(original) + "\nDeletionDate=" + date + "\n";
    auto name = req.source.substr(req.source.find_last_of('/') + 1);
    const size_t overhead = trash.info.path.size() + 1 + strlen(".trashinfo");
    if (overhead >= 255) return fail(ENAMETOOLONG, tr("Trash path", "ścieżka kosza"));
    const size_t limit = std::min<size_t>(127 - strlen(".trashinfo"), 255 - overhead);
    for (unsigned n = 0; n < 10000; ++n) {
        if (progress.cancelled()) return cancelled();
        auto suffix = n ? "." + std::to_string(n) : std::string{};
        if (suffix.size() >= limit) break;
        size_t len = std::min(name.size(), limit - suffix.size());
        while (len && len < name.size() && (name[len] & 0xc0) == 0x80) --len;
        auto dst = trash.files.path + "/" + name.substr(0, len) + suffix;
        GuardedPath info{trash.metadata(dst)};
        if (!fits(dst) || !fits(info.path)) return fail(ENAMETOOLONG, tr("Trash entry", "wpis kosza"));
        struct stat st{};
        if (!lstat(dst.c_str(), &st)) continue;
        if (errno != ENOENT) return fail(errno, tr("check Trash entry", "kontrola wpisu kosza"));
        if (!lstat(info.path.c_str(), &st)) continue;
        if (errno != ENOENT) return fail(errno, tr("check Trash metadata", "kontrola metadanych kosza"));
        auto intent = batch.prepare(trash, dst, trash.files.version, {});
        if (!intent.ok) return intent;
        Source staged{pending_info(info.path)};
        int fd = open(staged.path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
        if (fd < 0) {
            if (errno == EEXIST || errno == ELOOP) continue;
            return fail(errno, tr("reserve Trash name", "rezerwacja nazwy w koszu"));
        }
        auto r = write_info(fd, staged, data, trash);
        info.version = staged.version;
        if (r.ok) r = batch.prepare(trash, dst, trash.files.version, info.version);
        if (!r.ok) {
            if (batch.step->phase == TrashPhase::Reserving) cleanup(staged, r);
            return r;
        }
        r = publish_info(trash, info);
        if (r.ok) r = relocate(progress, req, info, trash.files, dst, trash);
        if (r.ok) r.detail = tr("Moved to Trash: ", "Przeniesiono do kosza: ") + trash.root;
        else if (r.published && !r.cleanup_failed) r.detail += tr("; recovery record: ", "; zapis odzyskiwania: ") + info.path;
        return r;
    }
    return fail(EEXIST, tr("no free Trash name", "brak wolnej nazwy w koszu"));
}

} // namespace

struct Removal {
    std::vector<TrashStep> selected;
    GuardedPath parent;
    Tree tree;
    std::vector<GuardedPath> records;
    size_t bytes{};
};

namespace {

Result read_info(GuardedPath &info, std::string &original, const std::string &volume, unsigned long filesystem) {
    if (!fits(info.path)) return fail(ENAMETOOLONG, tr("metadata path", "ścieżka metadanych"));
    struct stat st{};
    if (lstat(info.path.c_str(), &st)) return fail(errno, tr("inspect metadata", "kontrola metadanych"));
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022))
        return fail(EACCES, tr("unsafe Trash metadata", "niebezpieczne metadane kosza"));
    int fd = open(info.path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) return fail(errno, tr("open metadata", "otwarcie metadanych"));
    Result r = ok();
    if (fversion(fd, &info.version) || fstat(fd, &st)) r = fail(errno, tr("identify metadata", "identyfikacja metadanych"));
    else if (info.version.filesystem != filesystem || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
             st.st_nlink != 1 || (st.st_mode & 0022))
        r = fail(EACCES, tr("unsafe Trash metadata", "niebezpieczne metadane kosza"));
    char buf[4096];
    size_t size = 0;
    while (r.ok && size < sizeof(buf)) {
        auto n = retry([&] { return read(fd, buf + size, sizeof(buf) - size); });
        if (n < 0) r = fail(errno, tr("read metadata", "odczyt metadanych"));
        if (n <= 0) break;
        size += n;
    }
    if (r.ok) r = check(info.path, info.version);
    finish(fd, r);
    if (!r.ok) return r;
    if (size == sizeof(buf) || memchr(buf, 0, size)) return fail(EINVAL, tr("invalid metadata", "błędne metadane"));
    std::string text(buf, size), date;
    for (size_t offset = 0; offset < size;) {
        auto end = text.find('\n', offset);
        auto line = text.substr(offset, end - offset);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!offset) {
            if (line != "[Trash Info]") return fail(EINVAL, tr("missing Trash Info header", "brak nagłówka Trash Info"));
        } else if (line.rfind("Path=", 0) == 0) {
            auto encoded = line.substr(5);
            if (!volume.empty() && !encoded.empty() && encoded.front() != '/')
                encoded = (volume == "/" ? "" : encode_path(volume)) + "/" + encoded;
            if (!decode_path(encoded, original) || (!volume.empty() && volume != "/" && !inside(original, volume)))
                return fail(EINVAL, tr("invalid original path", "błędna pierwotna ścieżka"));
        } else if (line.rfind("DeletionDate=", 0) == 0) {
            if (!date.empty()) return fail(EINVAL, tr("duplicate deletion date", "powtórzona data usunięcia"));
            date = line.substr(13);
        } else if (!line.empty() && line.front() == '[') break;
        if (end == std::string::npos) break;
        offset = end + 1;
    }
    if (!fits(original) || date.size() != 19) return fail(EINVAL, tr("incomplete Trash metadata", "niepełne metadane kosza"));
    for (size_t i = 0; i < date.size(); ++i) {
        char pattern = "0000-00-00T00:00:00"[i];
        if (pattern == '0' ? date[i] < '0' || date[i] > '9' : date[i] != pattern)
            return fail(EINVAL, tr("invalid deletion date", "błędna data usunięcia"));
    }
    return ok();
}

Decision ask_conflict(Progress &p, Conflict conflict = {}) {
    p.conflict = std::move(conflict);
    p.decision = Decision::Waiting;
    p.conflict_item = p.count ? p.item.load() : 1;
    while (!p.stop && p.decision == Decision::Waiting) usleep(20000);
    p.conflict_item = 0;
    return p.decision.load();
}

Result restore(Progress &progress, const Request &req, const Trash &trash, TrashBatch &batch) {
    const auto &target = batch.step->item.target;
    if (batch.step->item.info.filesystem && !same_object(batch.step->item.info, trash.info.version))
        return fail(EAGAIN, tr("Trash info folder replaced", "katalog informacji kosza podmieniony"));
    GuardedPath info{trash.metadata(req.source)};
    std::string original;
    auto r = read_info(info, original, trash.volume, req.version.filesystem);
    if (!r.ok) return r;
    if (!same(info.version, target.metadata) || original != target.original)
        return fail(EAGAIN, tr("Trash metadata changed", "metadane kosza zmienione"));
    if (reserved_trash_path(original) || inside(original, trash.root) || inside(trash.root, original))
        return fail(EINVAL, tr("invalid restore location", "błędna lokalizacja przywracania"));
    auto folder = parent_of(original);
    GuardedPath parent;
    r = directories(target.ancestor.path.empty() ? folder : target.ancestor.path, parent);
    if (!r.ok) return r;
    if (!same_object(target.ancestor.version, parent.version)) return fail(EAGAIN, tr("restore location changed", "lokalizacja przywracania zmieniona"));
    if (parent.version.filesystem != req.version.filesystem) return fail(EXDEV, tr("restore location", "lokalizacja przywracania"));
    while (r.ok && parent.path != folder) {
        if (progress.cancelled()) { r = cancelled(); break; }
        auto end = folder.find('/', parent.path.size() + 1);
        GuardedPath child{folder.substr(0, end)};
        r = check(parent.path, parent.version);
        if (!r.ok) break;
        // Missing components may now exist only if an earlier restore made them.
        auto known = batch.created.find(child.path);
        if (known != batch.created.end()) {
            r = directories(child.path, parent);
            if (r.ok && !same_object(known->second, parent.version)) r = fail(EAGAIN, tr("recreated folder replaced", "odtworzony katalog podmieniony"));
            continue;
        }
        if (szpont_stage(child.path.c_str(), nullptr, &child.version)) {
            r = fail(errno, tr("recreate original folder", "odtworzenie pierwotnego katalogu"));
            break;
        }
        ++parent.version.changes;
        r = check(parent.path, parent.version);
        if (r.ok) r = sync_folder(parent.path, parent.version);
        if (r.ok) r = batch.remember(child);
        parent = child;
    }
    auto destination = original;
    for (unsigned suffix = 0; r.ok; ++suffix) {
        if (progress.stop) { r = cancelled(); break; }
        struct stat st{};
        if (lstat(destination.c_str(), &st)) {
            if (errno != ENOENT) { r = fail(errno, tr("inspect restore location", "kontrola lokalizacji przywracania")); break; }
            r = batch.prepare(trash, destination, parent.version, info.version);
            if (!r.ok) break;
            r = relocate(progress, req, info, parent, destination, trash);
            if (r.error != EEXIST || r.published || r.cleanup_failed) break;
            progress.gate = Gate::Open;
            r = ok();
        }
        if (!suffix) {
            Conflict conflict{};
            conflict.existing.file.path = original;
            auto choice = ask_conflict(progress, std::move(conflict));
            if (progress.stop) { r = cancelled(); break; }
            if (choice == Decision::Skip) { r = fail(EEXIST, tr("name conflict", "konflikt nazw")); break; }
        }
        auto slash = original.find_last_of('/') + 1;
        auto prefix = "(" + std::to_string(suffix + 1) + ") ";
        auto limit = std::min<size_t>(127, 255 - slash);
        if (prefix.size() >= limit) { r = fail(ENAMETOOLONG, tr("alternate name", "inna nazwa")); break; }
        auto end = std::min(original.size(), slash + limit - prefix.size());
        while (end > slash && end < original.size() && (original[end] & 0xc0) == 0x80) --end;
        destination = original.substr(0, slash) + prefix + original.substr(slash, end - slash);
        if (suffix >= 9999) r = fail(EEXIST, tr("no free restore name", "brak wolnej nazwy do przywrócenia"));
    }
    if (r.published) batch.created.emplace(destination, req.version);
    if (r.ok) {
        cleanup(info, r, req.source);
        if (r.ok) r = sync_folder(parent_of(info.path));
        r.published = true;
        if (r.ok) r.detail = tr("Restored to ", "Przywrócono do ") + destination;
    }
    return r;
}

Result prepare_purge(Progress &p, Request &req, const Trash &trash) {
    if (req.items.empty()) return fail(EINVAL, tr("empty Trash selection", "puste zaznaczenie w koszu"));
    auto plan = std::make_shared<Removal>();
    std::set<std::string> paths;
    std::map<VersionKey, size_t> names;
    size_t bytes = 0;
    for (auto &item : req.items) {
        if (p.cancelled()) return cancelled();
        const auto &src = item.source;
        if (!fits(src.path) || parent_of(src.path) != trash.files.path || !paths.insert(src.path).second)
            return fail(EINVAL, tr("invalid Trash selection", "błędne zaznaczenie w koszu"));
        if (src.version.filesystem != trash.files.version.filesystem) return fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
        auto r = check(src.path, src.version);
        if (!r.ok) return r;
        Source info{trash.metadata(src.path)};
        std::string original;
        r = read_info(info, original, trash.volume, src.version.filesystem);
        if (!r.ok) return r;
        if (!same(info.version, item.target.metadata) || original != item.target.original)
            return fail(EAGAIN, tr("Trash metadata changed; refresh the view", "metadane kosza zmienione; odśwież widok"));
        auto &s = plan->selected.emplace_back();
        s.root = trash.root;
        s.item = item;
        s.item.files = trash.files.version;
        s.item.info = trash.info.version;
        s.metadata = info.version;
        s.removal.published = src.path;
        auto &tree = s.removal.tree;
        r = snapshot(p, tree, src.path);
        if (!r.ok) return r;
        if (!same(tree.front().source, src.version)) return fail(EAGAIN, tr("Trash entry changed", "wpis kosza zmieniony"));
        for (const auto &e : tree) {
            if (e.st.st_uid != geteuid()) return fail(EACCES, tr("selection contains another user's files", "zaznaczenie zawiera pliki innego użytkownika"));
            // Count storage only when the selection contains the last name.
            if (!S_ISDIR(e.st.st_mode) && ++names[version_key(e.source)] != e.st.st_nlink) continue;
            if (e.st.st_blocks > SIZE_MAX / 512) return fail(EOVERFLOW, tr("Trash block count", "liczba bloków kosza"));
            size_t size = size_t(e.st.st_blocks) * 512;
            if (size > SIZE_MAX - bytes) return fail(EOVERFLOW, tr("Trash selection size", "rozmiar zaznaczenia w koszu"));
            bytes += size;
        }
    }
    req.plan = std::move(plan);
    auto result = ok();
    result.removal_objects = p.total_entries;
    result.reclaimable_bytes = bytes;
    return result;
}

Result purge_selection(Progress &p, Removal &plan, const Trash &trash) {
    if (plan.selected.empty()) return fail(EINVAL, tr("missing Trash selection", "brak zaznaczenia w koszu"));
    UndoLinks links;
    p.phase = Phase::Verifying;
    for (auto &step : plan.selected) {
        if (p.cancelled()) return cancelled();
        if (step.root != trash.root || !same(step.item.files, trash.files.version) ||
            !same(step.item.info, trash.info.version)) return fail(EAGAIN, tr("Trash changed", "kosz zmieniony"));
        auto &tree = step.removal.tree;
        auto r = check(trash.metadata(step.removal.published), step.metadata);
        if (r.ok) r = validate(p, tree, step.removal.published, false);
        if (!r.ok) return r;
        for (auto &e : tree) {
            if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1) links[version_key(e.source)].push_back(&e);
            ++p.total_entries;
            p.total_bytes += payload(e);
        }
    }
    auto files = trash.files.version;
    size_t done = 0;
    auto result = ok();
    for (auto &step : plan.selected) {
        const auto &path = step.removal.published;
        Source record{trash.metadata(path), step.metadata};
        result = erase(p, step.removal.tree, path, false, {}, &files, false, nullptr, nullptr, &links, &record);
        if (!result.ok) break;
        ++files.changes;
        ++done;
        result = sync_folder(trash.files.path, files);
        if (result.ok) cleanup(record, result, path);
        if (result.ok) result = sync_folder(trash.info.path, trash.info.version);
        if (!result.ok) break;
    }
    result.published |= done != 0;
    result.partial |= !result.ok && result.published;
    result.detail = tr("Removed from Trash: ", "Usunięto z Kosza: ") + std::to_string(done) + " / " + std::to_string(plan.selected.size()) +
                    (result.ok ? "" : ". " + result.detail);
    return result;
}

Result prepare_empty(Progress &progress, Request &req, const Trash &trash) {
    auto plan = std::make_shared<Removal>();
    auto r = directories(trash.root, plan->parent, trash.root);
    if (r.ok) r = snapshot(progress, plan->tree, trash.files.path);
    if (!r.ok) return r;
    if (!same(plan->tree.front().source, req.directory)) return fail(EAGAIN, tr("Trash changed", "kosz zmieniony"));
    for (const auto &entry : plan->tree) {
        if (entry.st.st_uid != geteuid()) return fail(EACCES, tr("Trash contains another user's files", "kosz zawiera pliki innego użytkownika"));
        if (entry.suffix.empty() || entry.parent) continue;
        if (progress.cancelled()) return cancelled();
        GuardedPath record{trash.metadata(entry.suffix)};
        if (!fits(record.path)) return fail(ENAMETOOLONG, tr("metadata path", "ścieżka metadanych"));
        if (szpont_lversion(record.path.c_str(), &record.version)) {
            if (errno == ENOENT) continue; // orphaned payload, still visible in Trash
            return fail(errno, tr("inspect Trash metadata", "kontrola metadanych kosza"));
        }
        struct stat st{};
        if (lstat(record.path.c_str(), &st)) return fail(errno, tr("inspect Trash metadata", "kontrola metadanych kosza"));
        if (record.version.filesystem != req.directory.filesystem || !S_ISREG(st.st_mode) ||
            st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0022))
            return fail(EACCES, tr("unsafe Trash metadata", "niebezpieczne metadane kosza"));
        plan->records.push_back(record);
    }
    plan->bytes = progress.total_bytes;
    r.detail = std::to_string(plan->tree.size() - 1);
    req.plan = std::move(plan);
    return r;
}

Result empty_trash(Progress &progress, Removal &plan, const Trash &trash) {
    if (plan.tree.empty()) return fail(EINVAL, tr("missing Trash snapshot", "brak migawki kosza"));
    progress.total_entries = plan.tree.size() - 1;
    progress.total_bytes = plan.bytes;
    progress.phase = Phase::Verifying;
    for (const auto &record : plan.records) {
        if (progress.cancelled()) return cancelled();
        auto r = check(record.path, record.version);
        if (!r.ok) return r;
    }
    auto r = erase(progress, plan.tree, trash.files.path, false, {}, &plan.parent.version, true);
    if (!r.ok && !r.partial) return r;
    progress.phase = Phase::Cleanup;
    auto synced = sync_folder(trash.files.path);
    if (!synced.ok) { synced.partial = true; return synced; }
    for (const auto &record : plan.records) {
        auto name = record.path.substr(trash.info.path.size());
        name.resize(name.size() - strlen(".trashinfo"));
        struct stat st{};
        auto path = trash.files.path + name;
        if (r.partial && !lstat(path.c_str(), &st)) continue;
        cleanup(record, r, path);
    }
    if (r.ok) r = sync_folder(trash.info.path);
    if (!r.ok) r.partial = true;
    return r;
}

Result trash_operation(Progress &progress, Request &req, TrashBatch *batch = nullptr) {
    Trash trash{req.destination};
    bool moving = req.operation == Operation::Trash;
    if (progress.cancelled()) return cancelled();
    // An open directory keeps the selected mount alive through publication,
    // sync and cleanup. Reject a replacement mounted before this open.
    struct Pin {
        int fd{-1};
        ~Pin() { if (fd >= 0) close(fd); }
    } pin;
    if (req.operation != Operation::OpenTrash) {
        auto path = moving ? parent_of(req.source) : trash.root + "/files";
        pin.fd = open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
        if (pin.fd < 0) return fail(errno, tr("open source volume", "otwarcie woluminu źródłowego"));
        auto pinned = check(path, req.directory, pin.fd);
        if (!pinned.ok) return pinned;
    }
    auto r = moving ? select_trash(req, trash) : trash.open(req.operation == Operation::OpenTrash && trash.volume.empty(), req.directory.filesystem);
    if (!r.ok || req.operation == Operation::OpenTrash) return r;
    if (batch) {
        for (const auto *dir : {&trash.files, &trash.info}) {
            auto [it, inserted] = batch->directories.emplace(dir->path, dir->version);
            if (!inserted && !same_object(it->second, dir->version)) return fail(EAGAIN, tr("Trash folder replaced", "katalog kosza podmieniony"));
        }
    }
    if (moving && batch) return move_to_trash(progress, req, trash, *batch);
    if (!same(req.directory, trash.files.version)) return fail(EAGAIN, tr("Trash changed", "kosz zmieniony"));
    if (req.operation == Operation::PreparePurge) return prepare_purge(progress, req, trash);
    if (req.operation == Operation::Purge && req.plan) return purge_selection(progress, *req.plan, trash);
    if (req.operation == Operation::PrepareEmpty) return prepare_empty(progress, req, trash);
    if (req.operation == Operation::Empty && req.plan) {
        r = empty_trash(progress, *req.plan, trash);
        if (r.ok) r.emptied = trash.files.version;
        return r;
    }
    if (parent_of(req.source) != trash.files.path || !fits(req.source)) return fail(EINVAL, tr("invalid Trash entry", "błędny wpis kosza"));
    if (req.version.filesystem != req.directory.filesystem) return fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
    r = check(req.source, req.version);
    if (!r.ok) return r;
    if (req.operation == Operation::Restore && batch) return restore(progress, req, trash, *batch);
    return fail(EINVAL, tr("invalid Trash operation", "błędna operacja kosza"));
}

} // namespace

std::string trash_volume(const std::string &root) {
    auto parent = parent_of(root);
    if (root == local_root(parent, false)) return parent;
    auto top = parent_of(parent);
    return root == local_root(top, true) ? top : std::string{};
}

bool reserved_trash_path(const std::string &path) {
    for (auto pos = path.find("/.Trash"); pos != std::string::npos; pos = path.find("/.Trash", pos + 1)) {
        auto end = pos + 7;
        if (end == path.size() || path[end] == '/') return true;
        if (path[end] == '-' && end + 1 < path.size()) {
            auto next = path.find_first_not_of("0123456789", end + 1);
            if (next != end + 1 && (next == std::string::npos || path[next] == '/')) return true;
        }
    }
    return false;
}

std::vector<std::string> volume_trashes() {
    std::vector<std::string> roots;
    FILE *table = fopen("/proc/mounts", "r");
    if (!table) return roots;
    // procfs emits unescaped mount paths. Strip the source and the four
    // fixed trailing fields instead of splitting the path at whitespace.
    char line[1024];
    while (fgets(line, sizeof(line), table)) {
        std::string row(line);
        auto start = row.find(" /");
        if (start == std::string::npos) continue;
        auto end = row.size();
        for (int i = 0; i < 4 && end != std::string::npos && end > start; ++i)
            end = row.rfind(' ', end - 1);
        if (end == std::string::npos || end <= start + 1) continue;
        auto volume = row.substr(start + 1, end - start - 1);
        file_version_t id{};
        if (volume.empty() || volume.front() != '/' || szpont_lversion(volume.c_str(), &id) || !id.filesystem) continue;
        // Both may contain entries if the administrator added .Trash later.
        for (bool shared : {true, false}) {
            Trash trash{local_root(volume, shared)};
            struct stat st{};
            if (!lstat(trash.root.c_str(), &st) && trash.open(false, id.filesystem).ok) roots.push_back(trash.root);
        }
    }
    fclose(table);
    return roots;
}

Result validate_trash(const std::string &root, const file_version_t &files) {
    Trash trash{root};
    auto r = trash.open(false, files.filesystem);
    if (r.ok && !same(files, trash.files.version)) return fail(EAGAIN, tr("Trash changed", "kosz zmieniony"));
    return r;
}

RestoreTarget restore_target(const std::string &root, const std::string &name, unsigned long filesystem) {
    GuardedPath record{root + "/info/" + name + ".trashinfo"};
    RestoreTarget target;
    if (!read_info(record, target.original, trash_volume(root), filesystem).ok) return {};
    target.metadata = record.version;
    if (!directories(parent_of(target.original), target.ancestor, {}, false, true).ok) target.ancestor = {};
    return target;
}

namespace {
// Never refresh an expired receipt from the current paths.
bool expired(const TrashItem &item) {
    auto files = parent_of(item.source.path);
    auto info = parent_of(files) + "/info";
    auto changed = [](const std::string &path, const file_version_t &expected, bool directory) {
        file_version_t actual{};
        if (retry([&] { return szpont_lversion(path.c_str(), &actual); }))
            return errno == ENOENT || errno == ENOTDIR || errno == ELOOP;
        return directory ? !same_object(expected, actual) : !same(expected, actual);
    };
    return changed(files, item.files, true) || changed(info, item.info, true) ||
           changed(item.source.path, item.source.version, false) ||
           changed(info + item.source.path.substr(files.size()) + ".trashinfo", item.target.metadata, false) ||
           changed(item.target.ancestor.path, item.target.ancestor.version, true);
}

bool access_failure(int error) {
    return error == EACCES || error == EPERM || error == EROFS || error == ENOENT || error == ENOTDIR;
}

// Reject aliases in parent components. A selected symlink itself is an entry,
// not its referent. SzpontOS realpath alone does not resolve symlinks.
Result validate_group(Progress &progress, Request &request, std::set<std::string> &paths,
                      std::map<std::string, int> &unavailable) {
    std::set<std::string> parents;
    GuardedPath guard;
    auto result = directories(request.destination, guard);
    if (!result.ok) return result;
    if (!same_object(request.directory, guard.version)) return fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
    if (request.snapshot_sources && request.operation != Operation::Copy) return fail(EINVAL, tr("unversioned move", "przenoszenie bez wersji"));
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> identities;
    for (size_t index = 0; index < request.sources.size(); ++index) {
        auto &[path, v] = request.sources[index];
        if (progress.stop) return cancelled();
        if (!fits(path) || path.front() != '/') return fail(EINVAL, tr("invalid source", "błędne źródło"));
        if (!paths.insert(path).second) return fail(EINVAL, tr("duplicate source", "duplikat źródła"));
        if (inside(request.destination, path)) return fail(EINVAL, tr("destination is inside source", "cel wewnątrz źródła"));
        // Resolve the entire URI list on the worker before publishing anything.
        // An inaccessible entry must never be silently re-snapshotted later.
        if (request.snapshot_sources && !v.filesystem && !request.planned.empty()) {
            if (index >= request.planned.size() || !request.planned[index] || !request.planned[index]->deferred)
                return fail(EINVAL, tr("unidentified source", "nierozpoznane źródło"));
            continue;
        }
        if (request.snapshot_sources && !v.filesystem && retry([&] { return szpont_lversion(path.c_str(), &v); })) {
            unavailable.emplace(path, errno);
            continue;
        }
        if (!v.filesystem) return fail(EINVAL, tr("invalid source", "błędne źródło"));
        if (!identities.emplace(v.filesystem, v.inode, v.generation).second) {
            struct stat st{};
            if ((request.operation != Operation::Copy && request.operation != Operation::Duplicate) ||
                lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_nlink < 2)
                return fail(EINVAL, tr("repeated source", "powtórzone źródło"));
        }
        if (!request.resume.empty()) {
            result = check(path, v);
            if (!result.ok) { result.detail += ": " + path; return result; }
        }
        auto parent = parent_of(path);
        if (request.operation == Operation::Duplicate && (parent != request.destination || reserved_trash_path(path)))
            return fail(EINVAL, tr("invalid duplicate source", "błędne źródło powielania"));
        if (parents.insert(parent).second) {
            result = directories(parent, guard);
            if (!result.ok) {
                if (!access_failure(result.error)) { result.detail += ": " + encode_path(path); return result; }
                unavailable.emplace(path, result.error);
                parents.erase(parent);
            }
        }
    }
    for (const auto &path : paths) {
        auto next = paths.lower_bound(path + "/");
        if (next != paths.end() && inside(*next, path)) return fail(EINVAL, tr("nested sources", "zagnieżdżone źródła"));
    }
    return ok();
}

// Derive every candidate from the original component, even after a publication race.
std::string duplicate_name(const std::string &name, bool folder, unsigned number, size_t limit) {
    auto dot = name.find_last_of('.');
    if (folder || !dot || dot == name.size() - 1) dot = std::string::npos;
    auto stem = name.substr(0, dot);
    auto extension = dot == std::string::npos ? std::string{} : name.substr(dot);
    // Ctrl+D selects the copy, so another Ctrl+D should continue the same series.
    auto marker = stem.rfind(" (kopia");
    if (marker != std::string::npos && marker && stem.back() == ')') {
        auto tail = stem.substr(marker + 7, stem.size() - marker - 8);
        if (tail.empty() || (tail.size() > 1 && tail.front() == ' ' && tail.find_first_not_of("0123456789", 1) == std::string::npos))
            stem.resize(marker);
    }
    const auto label = number == 1 ? " (kopia)" : " (kopia " + std::to_string(number) + ")";
    const auto compact = "~" + std::to_string(number);
    // Prefer an intact extension, then a readable label. Never split the first
    // character or lose the leading dot that makes a hidden entry hidden.
    for (bool preserve : {true, false}) {
        for (const auto *tag : {&label, &compact}) {
            auto suffix = preserve ? *tag + extension : *tag;
            if (suffix.size() >= limit) continue;
            auto end = std::min(stem.size(), limit - suffix.size());
            while (end && end < stem.size() && (stem[end] & 0xc0) == 0x80) --end;
            if (end) return stem.substr(0, end) + suffix;
        }
        if (extension.empty()) break;
    }
    return {};
}

Result resolve_target(Progress &p, const Request &request, const Source &source, const std::string &target,
                      bool protect_target, TransferPlan::Step &step, const file_version_t &source_parent,
                      MergeCursor *merge = nullptr,
                      bool changed = false) {
    const auto folder = parent_of(target);
    const auto &destination = target;
    if (!fits(destination)) return fail(ENAMETOOLONG, tr("destination path", "ścieżka docelowa"));
    const bool duplicate = request.operation == Operation::Duplicate;
    const bool compared = request.compared_parent.filesystem;
    while (!p.stop) {
        p.gate = Gate::Open;
        if (p.stop) break;
        p.phase = Phase::Scanning;
        if (merge) {
            if (reserved_trash_path(destination)) return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));
            auto valid = merge->verify();
            if (!valid.ok) return valid;
        }
        auto r = check(source.path, source.version);
        if (!r.ok) return r;
        file_version_t accepted{};
        struct stat existing{}, incoming{};
        bool exists = !retry([&] { return lstat(destination.c_str(), &existing); });
        if (!exists && errno != ENOENT) return fail(errno, tr("inspect destination", "sprawdzanie celu"));
        if (compared && (changed || exists != bool(request.target_version.filesystem)))
            return fail(EAGAIN, tr("comparison destination changed", "cel porównania zmieniony"));
        if (duplicate) {
            // The initial target is the source itself. Only KeepBoth is valid.
            if (!exists) return fail(EAGAIN, tr("source disappeared", "źródło zniknęło"));
        } else if (exists) {
            Conflict conflict{};
            if (retry([&] { return lstat(source.path.c_str(), &incoming); })) return fail(errno, tr("inspect source", "kontrola źródła"));
            // A changed destination cannot turn an already staged branch
            // into a new subtree of merge steps under its old plan.
            const bool can_merge = !changed && (request.operation == Operation::Copy || request.operation == Operation::Move);
            const bool folders = can_merge && S_ISDIR(existing.st_mode) &&
                S_ISDIR(incoming.st_mode) && !inside(source.path, target) && !inside(target, source.path);
            conflict.existing.file.path = destination;
            if (!protect_target && (folders || (S_ISREG(existing.st_mode) && S_ISREG(incoming.st_mode)))) {
                file_version_t version{};
                if (retry([&] { return szpont_lversion(destination.c_str(), &version); })) {
                    if (errno == ENOENT) continue;
                    return fail(errno, tr("identify destination", "identyfikacja celu"));
                }
                // Bracket the displayed metadata with the exact version used for publication.
                if (compared && !same(version, request.target_version))
                    return fail(EAGAIN, tr("comparison destination changed", "cel porównania zmieniony"));
                if (retry([&] { return lstat(destination.c_str(), &existing); })) {
                    if (errno == ENOENT) continue;
                    return fail(errno, tr("inspect document", "kontrola dokumentu"));
                }
                r = check(destination, version);
                if (!r.ok && r.error != EAGAIN) return r;
                if (!r.ok || !(folders ? S_ISDIR(existing.st_mode) : S_ISREG(existing.st_mode))) continue;
                r = check(source.path, source.version);
                if (!r.ok) return r;
                if (!same_object(source.version, version)) {
                    conflict.incoming = {source, static_cast<unsigned long>(incoming.st_size), incoming.st_mtime};
                    conflict.existing = {{destination, version}, static_cast<unsigned long>(existing.st_size), existing.st_mtime};
                    conflict.changed = changed;
                    conflict.folders = folders;
                    conflict.keep_only = !folders && request.preserve_conflicts;
                    conflict.reversible_move = merge && request.operation == Operation::Move &&
                        source.version.filesystem == request.directory.filesystem;
                }
            }
            // Single non-document conflicts use the existing custom-name editor.
            if (compared && !conflict.existing.file.version.filesystem)
                return fail(EAGAIN, tr("comparison destination changed", "cel porównania zmieniony"));
            if (!p.count && request.resume.empty() && !merge && !conflict.existing.file.version.filesystem)
                return fail(EEXIST, tr("name conflict", "konflikt nazw"));
            Decision choice{};
            if (!folders && conflict.existing.file.version.filesystem) {
                bool stale = false;
                r = decide_document(p, conflict,
                    merge ? merge->folders.back().source.version : source_parent,
                    merge ? merge->folders.back().destination.version : request.directory, choice, stale);
                if (stale) { changed = true; continue; }
                if (!r.ok) return r;
            } else choice = ask_conflict(p, conflict);
            if (p.stop) break;
            if (choice == Decision::Skip) {
                Result skipped = ok();
                skipped.skipped = true;
                return skipped;
            }
            if (choice == Decision::Merge) {
                if (!conflict.folders) return fail(EINVAL, tr("invalid merge", "błędne scalanie"));
                if (conflict.existing.file.version.filesystem != request.directory.filesystem)
                    return fail(EXDEV, tr("merge across mount point", "scalanie przez punkt montowania"));
                r = check(source.path, source.version);
                if (!r.ok) return r;
                r = check(destination, conflict.existing.file.version);
                if (!r.ok) return r;
                step.folder = conflict.existing.file.version;
                return ok();
            }
            if (choice == Decision::Replace) {
                if (request.preserve_conflicts) return fail(EEXIST, tr("Keep both to preserve undo", "Zachowaj oba, aby móc cofnąć"));
                accepted = conflict.existing.file.version;
                if (accepted.filesystem && accepted.filesystem != request.directory.filesystem)
                    return fail(EXDEV, tr("replacement across mount point", "zastąpienie przez punkt montowania"));
                if (!accepted.filesystem || conflict.folders) return fail(EINVAL, tr("invalid replacement", "błędne zastąpienie"));
                r = check(destination, accepted);
                if (!r.ok && r.error == EAGAIN) { changed = true; continue; }
                if (!r.ok) return r;
            }
        }
        if (!exists && changed) {
            // Disappearance also invalidates consent. Never recreate silently.
            Conflict missing{{source}, {{destination}}, true};
            auto choice = ask_conflict(p, missing);
            if (p.stop) break;
            if (choice != Decision::KeepBoth) {
                Result skipped = ok();
                skipped.skipped = true;
                return skipped;
            }
        }
        GuardedPath parent;
        r = directories(folder, parent);
        if (!r.ok) return r;
        const auto &expected = merge ? merge->folders.back().destination.version : request.directory;
        if (!same_object(expected, parent.version)) return fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
        step.replace = accepted;
        step.reclaim_sectors = accepted.filesystem ? existing.st_blocks : 0;
        step.target_links = accepted.filesystem ? existing.st_nlink : 0;
        step.naming = accepted.filesystem ? Naming::Fixed : exists ? Naming::Alternate : Naming::Ask;
        if (compared && !exists) step.naming = Naming::Fixed;
        return ok();
    }
    return cancelled();
}

Result prepare_transfer(Progress &p, const Request &request, const Source &source, const std::string &target,
                        bool protect_target, TransferPlan &plan) {
    if (request.compared_parent.filesystem && !same_object(request.compared_parent, plan.source_parent.version))
        return fail(EAGAIN, tr("comparison source parent changed", "katalog źródła porównania zmieniony"));
    TransferPlan::Step first{};
    auto resolve = [&](size_t i, const Source &src, const std::string &dst, TransferPlan::Step &step, MergeCursor *cursor) {
        if (plan.continuation && plan.tree[i].staged.filesystem) {
            Source pinned;
            auto r = directories(dst, pinned);
            if (!r.ok) return r;
            if (!same_object(pinned.version, plan.tree[i].staged)) return fail(EAGAIN, tr("shared folder replaced", "wspólny katalog podmieniony"));
            step.folder = pinned.version;
            return ok();
        }
        auto r = resolve_target(p, request, src, dst, !i && protect_target, step, plan.source_parent.version, cursor);
        if (r.ok && plan.subset && plan.tree[i].shared_parent && (r.skipped || step.naming == Naming::Alternate))
            return fail(EEXIST, tr("Merge shared parent folders or choose another destination", "Scal wspólne katalogi nadrzędne lub wybierz inny cel"));
        if (r.ok && plan.subset && step.replace.filesystem && request.operation == Operation::Move &&
            source.version.filesystem == request.directory.filesystem)
            return fail(EEXIST, tr("Choose Keep both for a staged partial move", "Wybierz Zachowaj oba dla przygotowanego częściowego przeniesienia"));
        return r;
    };
    auto result = resolve(0, source, target, first, nullptr);
    if (!result.ok || result.skipped) return result;
    MergeCursor cursor;
    result = pin_parent(target, cursor.destination_parent, request.directory);
    if (result.ok) result = pin_parent(source.path, cursor.source_parent, plan.source_parent.version);
    if (result.ok) result = check(source.path, source.version);
    if (result.ok && plan.tree.empty()) result = snapshot(p, plan.tree, source.path);
    if (result.ok && !same(plan.tree.front().source, source.version)) result = fail(EAGAIN, tr("source replaced", "źródło podmienione"));
    if (result.ok && first.folder.filesystem) result = check(target, first.folder);
    if (!result.ok) return result;
    plan.source_parent = cursor.source_parent;
    plan.destination_parent = cursor.destination_parent;
    const auto count = plan.tree.size();
    first.end = count;
    plan.steps.push_back(first);
    if (!first.folder.filesystem) return ok();
    if (plan.local_merge(request.operation == Operation::Move) &&
        source.version.filesystem != plan.source_parent.version.filesystem)
        return fail(EXDEV, tr("cannot move a mount root", "nie można przenieść punktu montowania"));
    // Exclusive subtree ends let Skip and Keep both consume a whole branch.
    std::vector<size_t> ends(count);
    for (size_t i = count; i-- > 0;) {
        ends[i] = std::max(ends[i], i + 1);
        auto parent = plan.tree[i].parent;
        ends[parent] = std::max(ends[parent], ends[i]);
    }
    cursor.folders.push_back({source, {target, first.folder}, count});
    for (size_t i = 1; i < count;) {
        while (i >= cursor.folders.back().end) cursor.folders.pop_back();
        const auto &e = plan.tree[i];
        Source child{source.path + e.suffix, e.source};
        auto dst = target + e.suffix;
        TransferPlan::Step step{i, ends[i]};
        result = resolve(i, child, dst, step, &cursor);
        if (!result.ok) return result;
        step.skipped = result.skipped;
        plan.steps.push_back(step);
        if (step.folder.filesystem) cursor.folders.push_back({child, {dst, step.folder}, step.end});
        i = step.folder.filesystem ? i + 1 : step.end;
    }
    return ok();
}

// A resumed conflict can be skipped before publish_copy gets a chance to
// clean up. Remove only the journaled prefix, using its local owner indices.
Result abandon_stage(Progress &p, TransferLog &log, TransferPlan &plan, TransferPlan::Step &s) {
    if (s.done || !s.ready) return ok();
    const auto &folder = s.index ? plan.tree[plan.tree[s.index].parent].staged : plan.destination_parent.version;
    Source parent;
    auto r = pin_parent(s.temporary, parent, folder);
    if (!r.ok) return r;
    Tree tree;
    for (size_t i = 0; i < s.ready; ++i) {
        auto &e = tree.emplace_back(plan.tree[s.index + i]);
        e.suffix.erase(0, plan.tree[s.index].suffix.size());
        e.merged_suffix.clear();
        e.parent = i ? e.parent - s.index : 0;
        e.staged_owner -= s.index;
    }
    r = validate(p, tree, s.temporary, true);
    if (!r.ok) return r;
    if (!s.scratch.empty()) {
        auto &scratch = plan.tree[s.index + s.ready].staged;
        if (szpont_publish_tree(s.scratch.c_str(), nullptr, &scratch, nullptr, 0))
            return fail(errno, tr("remove temporary document", "usuwanie dokumentu tymczasowego"));
        scratch = {};
        s.scratch.clear();
    }
    auto *previous = p.log;
    p.log = &log;
    r = erase(p, tree, s.temporary, true);
    p.log = previous;
    if (r.ok) r = sync_folder(parent.path, folder);
    if (!r.ok) { r.cleanup_failed = true; return r; }
    for (size_t i = s.index; i < s.index + s.ready; ++i) {
        auto &e = plan.tree[i];
        e.staged = {};
        e.staged_owner = i;
        e.merged_suffix.clear();
    }
    s.temporary.clear();
    s.published_name.clear();
    s.ready = s.finalized = 0;
    return checkpoint(log);
}

// The preorder indices are durable. A moved subtree is now checked at its
// publication, never at a potentially reused source name.
Result validate_source(Progress &p, const TransferPlan &plan, const std::string &root, bool moving) {
    if (!plan.local_merge(moving)) return validate(p, plan.tree, root, false);
    for (const auto &s : plan.steps) {
        if (s.done || s.skipped || s.cleanup == TransferPlan::Step::Cleanup::Removed) continue;
        for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
            if (p.stop) return cancelled();
            const auto &entry = plan.tree[i];
            auto r = check(root + entry.suffix, entry.source);
            if (!r.ok) return r;
        }
    }
    return ok();
}

Result cleanup_local_merge(Progress &, TransferLog &, TransferLog::Item &);

// Move the previous occupant aside without unlinking it or changing the
// versions of any other hard links. The exact name precedes the mutation
// in the log, and must be durable before we can fill the vacant slot.
Result protect_document(Progress &p, MergeCursor &cursor, const std::string &dst, Source &parent) {
    auto &s = *p.log->step;
    if (s.protected_target) return check(s.backup, s.replace);
    unsigned long nonce{};
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("choose undo name", "wybór nazwy cofania"));
    s.backup = parent.path + "/.szponter-undo-" + std::to_string(nonce);
    if (!fits(s.backup)) { s.backup.clear(); return fail(ENAMETOOLONG, tr("undo name", "nazwa cofania")); }
    auto r = checkpoint(*p.log);
    if (!r.ok) return r;
    auto epoch = szpont_tree_epoch();
    r = cursor.verify();
    if (r.ok) r = check(dst, s.replace);
    if (!r.ok) return r;
    if (!p.commit()) return cancelled();
    if (szpont_publish_tree(dst.c_str(), s.backup.c_str(), &s.replace, &parent.version, epoch))
        return fail(errno, tr("protect replaced document", "ochrona zastępowanego dokumentu"));
    ++parent.version.changes;
    cursor.folders.back().destination.version = parent.version;
    s.protected_target = true;
    r = sync_folder(parent.path, parent.version);
    if (!r.ok) { r.sync_failed = true; return r; }
    return checkpoint(*p.log);
}

Result move_branch(Progress &p, TransferPlan &plan, MergeCursor &cursor, const Source &child,
                   const std::string &dst, Source parent) {
    if (!p.log) return fail(EINVAL, tr("merge requires transfer journal", "scalanie wymaga dziennika transferu"));
    if (!same(parent.version, cursor.folders.back().destination.version))
        return fail(EAGAIN, tr("merge destination changed", "cel scalania zmieniony"));
    auto &step = *p.log->step;
    Tree branch;
    for (size_t i = step.index; i < step.end; ++i) {
        if (p.stop) return cancelled();
        auto &e = branch.emplace_back(plan.tree[i]);
        e.suffix.erase(0, plan.tree[step.index].suffix.size());
        e.merged_suffix.clear();
        e.parent = i == step.index ? 0 : e.parent - step.index;
        e.first = e.staged_owner = i - step.index;
    }
    auto r = validate(p, branch, child.path, false);
    if (!r.ok) return r;
    Publication name(dst, step.naming);
    r = name.prepare(p, branch);
    if (step.naming == Naming::Alternate) {
        // Do not steal a later sibling's planned free name.
        auto &root = cursor.folders.front().destination.path;
        while (r.ok && std::any_of(plan.steps.begin(), plan.steps.end(), [&](const auto &other) {
            return !other.done && !other.skipped && root + plan.tree[other.index].suffix == name.path;
        })) r = name.alternate(p);
    }
    if (!r.ok) return r;
    if (step.replace.filesystem) {
        r = protect_document(p, cursor, dst, parent);
        if (!r.ok) return r;
    }
    // Freeze the selected name. A late arrival must never be overwritten.
    r = transfer(p, child.path, name.path, {child.version, parent.version, true, {},
                 cursor.folders.back().source.version}, nullptr, Naming::Fixed, &cursor, &branch);
    if (r.published) {
        auto index = plan.tree[step.index].parent;
        cursor.moved(plan.tree[index].source);
        p.entries += branch.size();
        for (const auto &e : branch) p.bytes += payload(e);
    }
    return r;
}

Result execute_transfer(Progress &p, const Request &request, const Source &source, const std::string &target,
                        TransferPlan &plan) {
    const bool moving = request.operation == Operation::Move;
    auto run = [&](TransferPlan::Step &step, const Source &child, const std::string &dst, MergeCursor *merge) {
        if (p.log) p.log->step = &step;
        p.gate = Gate::Open;
        if (p.stop) return cancelled();
        Source parent;
        auto entries = p.entries.load(), bytes = p.bytes.load();
        for (;;) {
            auto r = pin_parent(dst, parent, merge ? merge->folders.back().destination.version : request.directory);
            if (!r.ok) return r;
            if (merge && plan.local_merge(moving)) return move_branch(p, plan, *merge, child, dst, parent);
            if (step.replace.filesystem) r = check(dst, step.replace);
            if (r.ok) r = transfer(p, child.path, dst, {child.version, parent.version, moving, step.replace,
                                   merge ? merge->folders.back().source.version : plan.source_parent.version},
                                   nullptr, step.naming, merge, merge ? nullptr : &plan.tree);
            if (plan.subset && r.skipped) return fail(EAGAIN, tr("selected branch was not published", "wybrana gałąź nie została opublikowana"));
            if (!step.replace.filesystem || r.published || r.cleanup_failed || !r.conflict ||
                check(dst, step.replace).error != EAGAIN) return r;
            // A race after planning invalidates consent, even on a retry.
            p.entries = entries;
            p.bytes = bytes;
            r = resolve_target(p, request, child, dst, false, step, plan.source_parent.version, merge, true);
            if (plan.subset && r.skipped) return fail(EAGAIN, tr("selected branch was not published", "wybrana gałąź nie została opublikowana"));
            if (r.skipped && p.log) {
                auto cleaned = abandon_stage(p, *p.log, plan, step);
                if (!cleaned.ok) return cleaned;
            }
            if (!r.ok || r.skipped) return r;
            if (p.log) {
                r = checkpoint(*p.log);
                if (!r.ok) return r;
            }
        }
    };
    auto &first = plan.steps.front();
    if (!first.folder.filesystem) return run(first, source, target, nullptr);
    // A previous attempt reported the original tree as retained. Finishing
    // its outstanding copies must not turn that report into consent to erase it.
    const bool previous = plan.has_publications();
    const bool retain_tree = moving && !p.log && previous;
    MergeCursor cursor;
    cursor.source_parent = plan.source_parent;
    cursor.destination_parent = plan.destination_parent;
    cursor.entries = plan.tree;
    const auto count = cursor.entries.size();
    cursor.folders.push_back({source, {target, first.folder}, count});
    auto result = ok();
    // Each branch is initially an undoable copy. Only turn it into a move
    // after all branches have been verified and the source tree is gone.
    std::map<size_t, std::shared_ptr<Receipt>> containers;
    std::vector<std::pair<size_t, std::shared_ptr<Receipt>>> branches;
    auto remember_folder = [&](size_t index, const file_version_t &version) {
        if (!moving) return;
        auto &e = cursor.entries[index];
        auto folder = std::make_shared<Receipt>();
        folder->original = source.path + e.suffix;
        folder->original_parent = cursor.source_parent.version;
        if (index) folder->container = containers.at(e.parent);
        folder->folder_mode = e.st.st_mode & 0777;
        containers.emplace(index, folder);
        e.staged = version;
    };
    remember_folder(0, first.folder);
    result.merged = true;
    result.published_name = target.substr(target.find_last_of('/') + 1);
    ++p.entries;
    size_t copied = 0, skipped = 0, uncertain = 0;
    cursor.index = 1;
    for (size_t s = 1; s < plan.steps.size() && !p.stop; ++s) {
        auto &step = plan.steps[s];
        while (cursor.index >= cursor.folders.back().end) cursor.folders.pop_back();
        cursor.end = step.end;
        const auto &entry = cursor.entries[cursor.index];
        Source child{source.path + entry.suffix, entry.source};
        auto dst = target + entry.suffix;
        auto folder = step.folder;
        if (folder.filesystem) {
            remember_folder(cursor.index, folder);
            cursor.folders.push_back({child, {dst, folder}, cursor.end});
            ++p.entries;
            ++cursor.index;
            continue;
        }
        auto before = p.journal.size();
        auto r = ok();
        if (step.done) {
            r.published = true;
            p.entries += cursor.end - cursor.index;
            for (size_t i = cursor.index; i < cursor.end; ++i) p.bytes += payload(cursor.entries[i]);
        } else if (step.skipped) r.skipped = true;
        else r = run(step, child, dst, &cursor);
        if (r.published) {
            if (moving && p.journal.size() > before) step.receipt = p.journal.back();
            if (step.receipt) branches.emplace_back(entry.parent, step.receipt);
            result.published = true;
            ++copied;
            if (!step.done) {
                step.done = true;
                step.uncertain = !r.ok;
                step.sync_failed = r.sync_failed;
                step.published_name = r.published_name;
            }
            dst = parent_of(dst) + "/" + step.published_name;
            if (step.uncertain) ++uncertain;
            result.sync_failed |= step.sync_failed;
            result.report.push_back(child.path + " → " + dst +
                                    (step.uncertain ? tr(" (publication not verified)", " (publikacja niezweryfikowana)") : ""));
        }
        if (!r.ok) {
            result.error = r.error;
            result.cleanup_failed = r.cleanup_failed;
            result.sync_failed |= r.sync_failed;
            result.conflict = r.conflict;
            result.report.push_back(dst + (r.sync_failed ? tr(": published, sync failed; ", ": opublikowano, błąd synchronizacji; ") :
                r.published ? tr(": published; ", ": opublikowano; ") : ": ") + r.detail);
            if (r.published) {
                // Later branches may resume, but this publication must never
                // be replayed or authorize removal of the source tree.
                cursor.index = cursor.end;
            }
            break;
        }
        if (r.skipped) {
            step.skipped = true;
            if (p.log) {
                auto saved = checkpoint(*p.log);
                if (!saved.ok) { result.error = saved.error; break; }
            }
            ++skipped;
            result.report.push_back(tr("Skipped: ", "Pominięto: ") + child.path);
            p.entries += cursor.end - cursor.index;
            for (size_t i = cursor.index; i < cursor.end; ++i) p.total_bytes -= payload(cursor.entries[i]);
        }
        cursor.index = cursor.end;
    }
    if (cursor.index < count && !result.error) result.error = ECANCELED;
    result.ok = !result.error && !skipped && !uncertain;
    result.source_retained = moving;
    bool partly_removed = false;
    const bool local = plan.local_merge(moving);
    if (local && !result.error && !uncertain) {
        auto r = p.log ? cleanup_local_merge(p, *p.log, *p.log->current) : fail(EINVAL, tr("missing merge journal", "brak dziennika scalania"));
        result.source_retained = first.cleanup != TransferPlan::Step::Cleanup::Removed;
        result.published |= !result.source_retained || r.published;
        result.ok = r.ok && !skipped;
        result.error = r.error;
        result.sync_failed |= r.sync_failed;
        if (!r.ok) result.report.push_back(source.path + ": " + r.detail);
    } else if (!local && moving && result.ok && !retain_tree) {
        p.gate = Gate::Open;
        p.phase = Phase::Syncing;
        auto r = p.stop ? cancelled() : ok();
        // Staging changed the counters of existing destination folders. Accept
        // fresh counters only for those containers, never for copied data.
        for (const auto &[index, folder] : containers) {
            if (!r.ok) break;
            if (p.cancelled()) { r = cancelled(); break; }
            auto &e = cursor.entries[index];
            auto path = target + e.suffix;
            int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
            if (fd < 0) { r = fail(errno, tr("open merged folder", "otwarcie scalonego katalogu")); break; }
            file_version_t v{};
            if (retry([&] { return fversion(fd, &v); })) r = fail(errno, tr("verify merged folder", "weryfikacja scalonego katalogu"));
            else if (!same_object(v, e.staged)) r = fail(EAGAIN, tr("merged folder replaced", "scalony katalog podmieniony"));
            else {
                e.staged = v;
                flush(fd, r);
                result.sync_failed = !r.ok;
            }
            finish(fd, r);
        }
        p.phase = Phase::Verifying;
        Source parent;
        // A link published by a later branch advances all its previously
        // confirmed names. The durable plan owns those updated counters.
        if (p.log && (plan.subset || plan.continuation)) {
            for (size_t i = 0; i < count; ++i)
                if (S_ISREG(cursor.entries[i].st.st_mode) && cursor.entries[i].st.st_nlink > 1)
                    cursor.entries[i].staged = plan.tree[i].staged;
        }
        if (r.ok && previous) r = compare_tree(p, cursor.entries, source.path, target, Phase::ComparingPublished);
        if (r.ok) r = pin_parent(source.path, parent, cursor.source_parent.version);
        if (r.ok) {
            p.entries = p.bytes = 0;
            r = erase(p, cursor.entries, source.path, false, target, &parent.version, false, nullptr,
                      &cursor.destination_parent.version);
        }
        result.ok = r.ok;
        result.error = r.error;
        partly_removed = r.partial;
        if (!r.ok) result.report.push_back(source.path + ": " + r.detail);
        if (r.ok || r.published) {
            result.published = true;
            result.source_retained = false;
            for (auto &[index, branch] : branches) {
                branch->retained = false;
                branch->container = containers.at(index);
            }
            // Undo consumes the journal backwards, parents before children.
            for (auto it = containers.rbegin(); it != containers.rend(); ++it) p.journal.push_back(it->second);
        } else if (partly_removed) {
            // No copy-only undo may delete the last surviving instance.
            for (const auto &branch : branches)
                p.journal.erase(std::remove(p.journal.begin(), p.journal.end(), branch.second), p.journal.end());
            p.irreversible = true;
        }
    }
    result.partial = result.published && !result.ok;
    result.detail = std::string(result.error == ECANCELED ? tr("Cancelled. ", "Anulowano. ") : uncertain ? tr("Unverified publication. ", "Niezweryfikowana publikacja. ") :
        result.error ? tr("Merge stopped. ", "Scalanie zatrzymane. ") : tr("Merge complete. ", "Scalanie ukończone. ")) +
        (local || (moving && !result.source_retained) ? tr("Moved ", "Przeniesiono ") : tr("Copied ", "Skopiowano ")) + std::to_string(copied) + tr(", skipped ", ", pominięto ") + std::to_string(skipped) +
        (partly_removed ? tr(", source partly removed.", ", źródło częściowo usunięte.") : local || (moving && !result.source_retained) ? "." : tr(", sources retained.", ", zachowano źródła."));
    if (cursor.index < count) result.report.push_back(tr("Unfinished entries: ", "Niedokończone wpisy: ") + std::to_string(count - cursor.index));
    if (retain_tree && result.ok) {
        result.ok = false;
        result.partial = true;
        result.report.push_back(tr("Move incomplete; original tree retained: ", "Przenoszenie niepełne; zachowano pierwotne drzewo: ") + source.path);
    } else if (result.ok) result.report.clear();
    if (!p.log) cursor.entries.swap(plan.tree);
    return result;
}

Result run_transfer_item(Progress &p, const Request &request, const Source &source, const std::string &target,
                         bool protect_target, std::shared_ptr<TransferPlan> &plan) {
    p.phase = Phase::Scanning;
    p.entries = p.bytes = p.total_bytes = p.total_entries = 0;
    show_capacity(p, {});
    Result r;
    if (plan) {
        Source current;
        if (plan->tree.empty() || plan->steps.empty() || !same(plan->tree.front().source, source.version))
            return fail(EAGAIN, tr("transfer snapshot changed", "migawka transferu zmieniona"));
        r = pin_parent(source.path, current, plan->source_parent.version);
        const bool redirected = !same_object(request.directory, plan->destination_parent.version);
        if (redirected && (!request.redirected || plan->has_publications())) return fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
        if (r.ok && !redirected) r = pin_parent(target, current, plan->destination_parent.version);
        if (r.ok && p.log && p.log->project) {
            r = project_target(source.path, target, *plan);
            if (r.ok) plan->steps.front().review_target = false;
        }
        if (r.ok) r = validate_source(p, *plan, source.path, request.operation == Operation::Move);
        if (!r.ok) return r;
        p.total_entries = plan->tree.size();
        for (const auto &e : plan->tree) p.total_bytes += payload(e);
        if (redirected) {
            // Keep the frozen source snapshot, but discard all naming and
            // replacement decisions tied to the old destination.
            plan->steps.clear();
            r = prepare_transfer(p, request, source, target, protect_target, *plan);
            if (!r.ok || r.skipped) { plan.reset(); return r; }
        } else {
            MergeCursor cursor;
            cursor.source_parent = plan->source_parent;
            cursor.destination_parent = plan->destination_parent;
            for (auto &step : plan->steps) {
                if (p.stop) return cancelled();
                if (step.done || step.skipped) continue;
                while (!cursor.folders.empty() && step.index >= cursor.folders.back().end) cursor.folders.pop_back();
                const auto &entry = plan->tree[step.index];
                const auto dst = target + entry.suffix;
                if (step.folder.filesystem) {
                    file_version_t actual{};
                    if (retry([&] { return szpont_lversion(dst.c_str(), &actual); }))
                        return fail(errno, tr("verify merge directory", "kontrola katalogu scalania"));
                    if (!same_object(actual, step.folder)) return fail(EAGAIN, tr("merge directory replaced", "katalog scalania podmieniony"));
                    if (plan->local_merge(request.operation == Operation::Move)) {
                        if (!request.planned.empty() && !same(actual, step.folder))
                            return fail(EAGAIN, tr("reviewed merge directory changed", "sprawdzony katalog scalania zmieniony"));
                        step.folder = actual;
                    }
                    cursor.folders.push_back({{source.path + entry.suffix, entry.source}, {dst, actual}, step.end});
                } else if (step.protected_target) {
                    r = check(step.backup, step.replace);
                    if (!r.ok) return r;
                } else if (step.replace.filesystem || step.review_target) {
                    if (plan->subset && entry.shared_parent) return fail(EAGAIN, tr("shared destination changed", "wspólny cel zmieniony"));
                    r = step.review_target ? fail(EAGAIN, tr("destination changed", "cel zmieniony")) : check(dst, step.replace);
                    if (!r.ok && r.error == EAGAIN) {
                        r = resolve_target(p, request, {source.path + entry.suffix, entry.source}, dst,
                                           protect_target, step, plan->source_parent.version, step.index ? &cursor : nullptr, true);
                        if (plan->subset && r.skipped) return fail(EAGAIN, tr("selected branch was not published", "wybrana gałąź nie została opublikowana"));
                        step.review_target = false;
                        if (r.skipped && p.log) {
                            auto cleaned = abandon_stage(p, *p.log, *plan, step);
                            if (!cleaned.ok) return cleaned;
                        }
                        if (r.skipped && !step.index) return r;
                        step.skipped = r.skipped;
                    }
                    if (!r.ok) return r;
                }
            }
        }
    } else {
        plan = p.log ? p.log->current->plan : std::make_shared<TransferPlan>();
        r = prepare_transfer(p, request, source, target, protect_target, *plan);
        if (!r.ok || r.skipped) {
            // Later batch checkpoints must not encode a half-planned merge.
            plan->steps.clear();
            plan.reset();
            return r;
        }
    }
    if (p.log) {
        for (const auto &s : plan->steps) if (s.folder.filesystem) plan->tree[s.index].staged = s.folder;
        if (!p.total_entries) {
            p.total_entries = plan->tree.size();
            for (const auto &e : plan->tree) p.total_bytes += payload(e);
        }
        r = checkpoint(*p.log);
        if (!r.ok) return r;
    }
    r = plan_capacity(p, *plan, source.path, request.operation == Operation::Move);
    if (r.ok) r = execute_transfer(p, request, source, target, *plan);
    return r;
}

Result undo_one(Progress &p, Receipt &item, UndoLinks &links) {
    if (item.container) {
        if (!item.container->recreated.filesystem) return fail(EAGAIN, tr("original folder not restored", "pierwotny katalog nieprzywrócony"));
        item.original_parent = item.container->recreated;
    }
    if (item.published.empty()) {
        Source parent;
        auto r = pin_parent(item.original, parent, item.original_parent);
        if (!r.ok) return r;
        Request request{Operation::CreateDirectory, {}, parent.path, {}, parent.version};
        request.name = item.original.substr(item.original.find_last_of('/') + 1);
        r = create_entry(p, request, item.folder_mode);
        if (r.published) item.recreated = r.created;
        return r;
    }
    Source parent;
    auto r = pin_parent(item.published, parent, item.parent);
    if (!r.ok) return r;
    if (item.empty_container) {
        // Undoing children advances the directory counter. Fence the same
        // inode and let the conditional rmdir reject any unexpected child.
        Source folder;
        r = directories(item.published, folder);
        if (!r.ok) return r;
        if (!same_object(folder.version, item.tree.front().source)) return fail(EAGAIN, tr("published folder replaced", "opublikowany katalog podmieniony"));
        item.tree.front().source = folder.version;
    }
    if (!item.original.empty()) {
        Source target;
        r = pin_parent(item.original, target, item.original_parent);
        if (!r.ok) return r;
        if (!item.retained) {
            struct stat st{};
            if (!lstat(item.original.c_str(), &st)) return fail(EEXIST, tr("original path occupied", "pierwotna ścieżka zajęta"));
            if (errno != ENOENT) return fail(errno, tr("inspect original path", "kontrola pierwotnej ścieżki"));
            return transfer(p, item.published, item.original,
                            {item.tree.front().source, target.version, true}, &item);
        }
        r = validate(p, item.tree, item.original, true);
        if (r.ok) r = sync_folder(target.path);
        if (!r.ok) return r;
    }

    p.total_entries = item.tree.size();
    for (const auto &e : item.tree) p.total_bytes += payload(e);
    size_t remaining = item.tree.size();
    r = erase(p, item.tree, item.published, false, item.original, &parent.version, false, &remaining,
              &item.original_parent, item.original.empty() ? &links : nullptr);
    // erase updates parent and hard-link versions as it consumes the suffix.
    // A retry must never revisit names that have already been removed.
    item.tree.resize(remaining);
    if (r.ok) {
        r = sync_folder(parent.path);
        r.published = true;
    }
    return r;
}

Result undo_group(Progress &p, const Receipts &items) {
    Result summary = ok();
    UndoLinks links;
    for (auto &item : items) if (item->original.empty())
        for (auto &e : item->tree) if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
            links[version_key(e.source)].push_back(&e);
    size_t done = 0, uncertain = 0;
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        p.gate = Gate::Open;
        if (p.stop) {
            summary.receipts.insert(summary.receipts.end(), it, items.rend());
            break;
        }
        ++p.item;
        p.entries = p.bytes = p.total_bytes = p.total_entries = 0;
        p.phase = Phase::Verifying;
        auto r = undo_one(p, **it, links);
        summary.published |= r.published || r.partial;
        summary.cleanup_failed |= r.cleanup_failed;
        summary.sync_failed |= r.sync_failed;
        if (r.ok) { ++done; continue; }
        if (!r.published || r.source_retained || r.partial) summary.receipts.push_back(*it);
        else if (r.sync_failed && !r.source_retained && !r.partial) ++uncertain;
        summary.error = r.error;
        summary.conflict |= r.conflict;
        std::string state = r.conflict ? tr("Conflict: ", "Konflikt: ") : r.partial ? tr("Partially removed: ", "Częściowo usunięto: ") : "";
        if (r.published) state = r.source_retained ? tr("Restored; destination retained: ", "Przywrócono, zachowano cel: ") :
                                 r.partial ? tr("Restored; destination partly removed: ", "Przywrócono, cel częściowo usunięty: ") :
                                 r.sync_failed ? tr("Undone; durability uncertain: ", "Cofnięto, trwałość niepewna: ") : tr("Applied with errors: ", "Zastosowano z błędami: ");
        summary.report.push_back(state + ((*it)->published.empty() ? (*it)->original : (*it)->published) + ": " + r.detail);
        if (r.cleanup_failed || r.error == ENOSPC) {
            summary.receipts.insert(summary.receipts.end(), it + 1, items.rend());
            break;
        }
    }
    std::reverse(summary.receipts.begin(), summary.receipts.end());
    summary.ok = done == items.size();
    summary.partial = summary.published && !summary.ok;
    if (!summary.ok && p.stop && !summary.error) summary.error = ECANCELED;
    summary.detail = std::string(p.stop && !summary.ok ? tr("Cancelled. ", "Anulowano. ") : "") + tr("Undone ", "Cofnięto ") +
        std::to_string(done + uncertain) + "/" + std::to_string(items.size());
    if (uncertain) summary.detail += tr("; durability uncertain: ", "; trwałość niepewna: ") + std::to_string(uncertain);
    if (!summary.receipts.empty()) summary.detail += tr("; remaining: ", "; pozostało: ") + std::to_string(summary.receipts.size());
    return summary;
}

Result transfer_item(Progress &p, const Request &request, TransferOutcome &item, bool protect = false) {
    auto &plan = item.pending;
    if (p.log) {
        auto &items = p.log->items;
        auto it = std::find_if(items.begin(), items.end(), [&](auto &i) {
            return !i.plan->split_origin && i.source.path == item.source.path &&
                   ((!i.plan->subset && !i.plan->continuation) || (plan ? i.plan == plan : !i.plan->continuation));
        });
        if (it == items.end()) return fail(EINVAL, tr("missing transfer intent", "brak planu transferu"));
        p.log->current = &*it;
        if (!it->plan->steps.empty()) plan = it->plan;
    }
    auto r = ok();
    if (p.log && p.log->current->skipped) r.skipped = true;
    else if (request.manifest) {
        if (!plan || !p.log) return fail(EINVAL, tr("missing collection intent", "brak planu kolekcji"));
        r = manifest_fence(*p.log);
        if (r.ok) {
            Request local{request.operation, {}, plan->destination_parent.path, {}, plan->destination_parent.version};
            local.preserve_conflicts = true;
            r = run_transfer_item(p, local, item.source, item.destination, true, plan);
        }
    } else r = run_transfer_item(p, request, item.source, item.destination, protect, plan);
    if (p.log && r.skipped) {
        p.log->current->skipped = true;
        auto saved = checkpoint(*p.log);
        if (!saved.ok) r = saved;
    }
    const bool branches = plan && !plan->steps.empty() && plan->steps.front().folder.filesystem && plan->has_publications();
    if (branches) {
        // A second capacity check or validation can fail before execute_transfer.
        // Previous branch publications still belong to this item.
        if (!r.merged && request.operation == Operation::Move) r.source_retained = true;
        r.merged = r.published = true;
        for (const auto &step : plan->steps) r.sync_failed |= step.sync_failed;
    }
    if (!r.published_name.empty())
        item.destination.replace(item.destination.find_last_of('/') + 1, std::string::npos, r.published_name);
    if (r.skipped || (r.merged && !r.published && !r.ok && !r.error)) item.state = TransferState::Skipped;
    else if (branches && !r.ok) item.state = TransferState::PartialMerge;
    else if (r.published || r.ok) item.state = TransferState::Published;
    else item.state = TransferState::FailedBeforePublication;
    item.error = r.error;
    item.sync_failed = r.sync_failed;
    item.cleanup_failed = r.cleanup_failed;
    item.source_retained = request.operation == Operation::Move &&
        (!r.published || r.source_retained || (!r.merged && r.partial));
    if (r.published && item.source_retained) r.source_retained = true;
    if (plan && (!plan->unfinished() || r.ok || r.skipped || r.cleanup_failed || (r.published && !branches))) plan.reset();
    return r;
}

void prepare_retry(const Request &request, Result &result) {
    if (result.ok) return;
    auto next = std::make_shared<Request>(Request{request.operation, request.source, request.destination,
                                                  request.version, request.directory});
    next->can_redirect = true;
    next->protected_sources = request.protected_sources;
    if (next->protected_sources.empty())
        for (const auto &s : request.sources) next->protected_sources.push_back(s.path);
    for (const auto &item : result.transfers) {
        if (item.state == TransferState::Published || item.state == TransferState::PartialMerge)
            next->protected_sources.push_back(item.destination);
        if (!item.source.version.filesystem || item.cleanup_failed) continue;
        if (item.state == TransferState::Published || item.state == TransferState::Skipped) continue;
        if (item.state == TransferState::PartialMerge && !item.pending) continue;
        if (item.state == TransferState::FailedBeforePublication && !item.pending && item.error != ENOSPC) continue;
        if (item.pending) {
            if (!same_object(item.pending->destination_parent.version, request.directory)) next->redirected = true;
            for (const auto &step : item.pending->steps)
                if (step.done || step.skipped || step.ready || !step.backup.empty() || !step.published_name.empty())
                    next->can_redirect = false;
        }
        if (!request.sources.empty()) next->sources.push_back(item.source);
        next->resume.push_back(item.pending);
    }
    if (!next->resume.empty()) result.remaining = std::move(next);
}

Result transfer_group(Progress &p, Request &request) {
    std::set<std::string> paths;
    std::map<std::string, int> unavailable;
    auto summary = validate_group(p, request, paths, unavailable);
    const bool moving = request.operation == Operation::Move;
    const bool duplicating = request.operation == Operation::Duplicate;
    const auto prefix = request.destination == "/" ? "/" : request.destination + "/";
    summary.transfers.reserve(request.sources.size());
    for (const auto &source : request.sources) {
        auto name = source.path.substr(source.path.find_last_of('/') + 1);
        auto &item = summary.transfers.emplace_back(TransferOutcome{source, request.manifest ?
            request.manifest->targets.at(source.path) : prefix + name});
        item.source_retained = moving;
        if (!request.resume.empty()) item.pending = request.resume[summary.transfers.size() - 1];
    }
    if (!summary.ok) return summary;
    paths.insert(request.protected_sources.begin(), request.protected_sources.end());
    size_t done = 0, skipped = 0, failed = 0, uncertain = 0;
    for (const auto &source : request.sources) {
        // Commit protects only this item. A stop during publication must still
        // prevent the next item from starting, including after cleanup.
        p.gate = Gate::Open;
        if (p.stop) break;
        ++p.item;
        auto &item = summary.transfers[p.item.load() - 1];
        const auto target = item.destination;
        auto missing = unavailable.find(source.path);
        // Another selected source may already be in the destination directory.
        auto nested = paths.lower_bound(target + "/");
        bool protect = paths.count(target) || (nested != paths.end() && inside(*nested, target));
        auto r = missing == unavailable.end() ? transfer_item(p, request, item, protect)
                                              : fail(missing->second, tr("identify source", "identyfikacja źródła"));
        if (missing != unavailable.end()) {
            item.state = TransferState::FailedBeforePublication;
            item.error = r.error;
        }
        summary.conflict |= r.conflict;
        if (r.error == ENOSPC) summary.error = ENOSPC;
        if (r.skipped) {
            ++skipped;
            summary.report.push_back(tr("Skipped: ", "Pominięto: ") + source.path);
            continue;
        }
        summary.published |= r.published;
        // A later namesake must not replace an earlier publication or link owner.
        if (r.published) paths.insert(item.destination);
        summary.source_retained |= r.source_retained;
        summary.sync_failed |= r.sync_failed;
        if (duplicating && r.published) summary.selection.push_back({prefix + r.published_name, r.created});
        if (r.published && summary.published_name.empty()) summary.published_name = r.published_name;
        if (r.published && !r.source_retained && !(p.log && p.log->current->plan->subset)) summary.published_paths.push_back(source.path);
        if (r.merged && !r.ok) {
            if (r.error || item.state == TransferState::PartialMerge) ++failed;
            else ++skipped;
            summary.report.push_back(target + ": " + r.detail);
            summary.report.insert(summary.report.end(), r.report.begin(), r.report.end());
            if (r.error) summary.error = r.error;
            summary.cleanup_failed |= r.cleanup_failed;
            if (r.cleanup_failed || r.error == ENOSPC || p.stop || (p.log && r.error)) break;
            continue;
        }
        if (r.ok && (r.published || r.merged)) {
            ++done;
            summary.report.push_back(source.path + " → " + item.destination);
            continue;
        }
        if (p.stop && !r.published && !r.cleanup_failed) break;
        if (r.published && r.sync_failed && !r.source_retained && !r.partial) ++uncertain;
        else ++failed;
        summary.report.push_back(source.path + (r.published ? " → " + item.destination : "") +
            ": " + (r.partial ? tr("published, source partly removed; ", "opublikowano, źródło częściowo usunięte; ") :
            !r.published && moving ? tr("not published, source retained; ", "nie opublikowano, zachowano źródło; ") :
            r.sync_failed && r.source_retained ? tr("published, sync failed, source retained; ", "opublikowano, błąd synchronizacji, zachowano źródło; ") :
            r.source_retained ? tr("published, source retained; ", "opublikowano, zachowano źródło; ") : r.published ? tr("published, durability uncertain; ", "opublikowano, trwałość niepewna; ") :
            "") + r.detail);
        if (!summary.error || r.published || r.cleanup_failed) summary.error = r.error;
        summary.cleanup_failed |= r.cleanup_failed;
        if (r.cleanup_failed || r.error == ENOSPC || (p.log && r.error)) break;
    }
    summary.ok = done == request.sources.size();
    if (summary.ok) summary.report.clear();
    else if (auto remaining = request.sources.size() - done - skipped - failed - uncertain)
        summary.report.push_back(tr("Not processed: ", "Nie przetworzono: ") + std::to_string(remaining));
    summary.partial = summary.published && !summary.ok;
    if (!summary.ok && p.stop && !summary.error) summary.error = ECANCELED;
    summary.detail = std::string(p.stop && !summary.ok ? tr("Cancelled. ", "Anulowano. ") : "") +
        (duplicating ? tr("Duplicated ", "Powielono ") : moving ? tr("Moved ", "Przeniesiono ") : tr("Copied ", "Skopiowano ")) +
        std::to_string(done + uncertain) + "/" + std::to_string(request.sources.size()) + tr(", skipped ", ", pominięto ") + std::to_string(skipped) +
        tr(", failed ", ", błędy ") + std::to_string(failed);
    if (uncertain) summary.detail += tr(", durability uncertain ", ", trwałość niepewna ") + std::to_string(uncertain);
    prepare_retry(request, summary);
    return summary;
}

// A numeric placeholder specifies both the first number and minimum width.
// Expand only the template, never braces copied from the original name.
Result expand_rename(const std::string &pattern, const std::string &leaf, bool folder,
                     size_t index, std::string &name) {
    auto dot = leaf.find_last_of('.');
    if (folder || !dot || dot == leaf.size() - 1) dot = std::string::npos;
    for (size_t at = 0; at < pattern.size();) {
        if (pattern[at] != '{') {
            name += pattern[at++];
        } else {
            auto end = pattern.find('}', at + 1);
            if (end == std::string::npos) return fail(EINVAL, tr("missing }", "brak }"));
            auto token = pattern.substr(at + 1, end - at - 1);
            if (token == "name") name += leaf.substr(0, dot);
            else if (token == "ext") {
                if (dot != std::string::npos) name += leaf.substr(dot);
            } else {
                if (token.empty() || token.size() > 9 || token.find_first_not_of("0123456789") != std::string::npos)
                    return fail(EINVAL, tr("use {name}, {001} or {ext}", "użyj {name}, {001} lub {ext}"));
                size_t start = 0;
                for (char c : token) start = start * 10 + (c - '0');
                auto digits = std::to_string(start + index);
                if (digits.size() < token.size()) name.append(token.size() - digits.size(), '0');
                name += digits;
            }
            at = end + 1;
        }
        if (name.size() >= 128) return fail(ENAMETOOLONG, "name");
    }
    if (name.empty() || name == "." || name == ".." || name.find_first_of("/\r\n\0", 0, 4) != std::string::npos)
        return fail(EINVAL, tr("invalid name", "błędna nazwa"));
    return ok();
}

Result plan_rename(Progress &p, const Request &req) {
    const auto &folder = req.destination;
    const auto prefix = folder == "/" ? folder : folder + "/";
    GuardedPath parent;
    auto r = directories(folder, parent);
    if (!r.ok) return r;
    if (!same(req.directory, parent.version)) return fail(EAGAIN, tr("folder changed since selection", "katalog zmieniony od zaznaczenia"));
    if (req.sources.empty() || req.name.size() > 512) return fail(EINVAL, tr("selection or pattern", "zaznaczenie lub wzorzec"));
    std::set<std::string> sources;
    std::map<std::string, size_t> counts;
    std::vector<std::string> errors(req.sources.size());
    auto reject = [&](size_t i, const Result &reason) {
        r.ok = false;
        r.conflict = true;
        if (!r.error) r.error = reason.error;
        errors[i] += " · " + reason.detail;
    };
    for (size_t i = 0; i < req.sources.size(); ++i) {
        if (p.stop) return cancelled();
        p.item = i + 1;
        const auto &[path, version] = req.sources[i];
        if (!fits(path) || path.rfind(prefix, 0) != 0 || parent_of(path) != folder || path.find('\0') != std::string::npos ||
            !sources.insert(path).second || reserved_trash_path(path) || path == req.trash_root)
            return fail(EINVAL, tr("invalid rename source", "błędne źródło zmiany nazwy"));
        struct stat st{};
        if (version.filesystem != req.directory.filesystem) reject(i, fail(EXDEV, tr("mount point", "punkt montowania")));
        else if (lstat(path.c_str(), &st)) reject(i, fail(errno, tr("inspect source", "kontrola źródła")));
        else if (auto checked = check(path, version); !checked.ok) reject(i, checked);
        std::string name;
        auto expanded = expand_rename(req.name, path.substr(prefix.size()), S_ISDIR(st.st_mode), i, name);
        auto target = prefix + name;
        if (!expanded.ok) reject(i, expanded);
        else if (!fits(target)) reject(i, fail(ENAMETOOLONG, tr("target", "cel")));
        else if (reserved_trash_path(target) || target == req.trash_root) reject(i, fail(EACCES, tr("reserved Trash path", "ścieżka zastrzeżona dla kosza")));
        ++counts[target];
        r.rename_targets.push_back(std::move(target));
    }
    for (size_t i = 0; i < req.sources.size(); ++i) {
        if (p.stop) return cancelled();
        const auto &target = r.rename_targets[i];
        if (counts[target] > 1) reject(i, fail(EEXIST, tr("duplicate target", "powtórzony cel")));
        if (fits(target) && parent_of(target) == folder && target.find('\0') == std::string::npos && !sources.count(target)) {
            file_version_t occupant{};
            if (!szpont_lversion(target.c_str(), &occupant)) reject(i, fail(EEXIST, tr("occupied", "zajęte")));
            else if (errno != ENOENT) reject(i, fail(errno, tr("inspect target", "kontrola celu")));
        }
        const auto &path = req.sources[i].path;
        r.report.push_back(path.substr(prefix.size()) + " → " + target.substr(prefix.size()) +
                           (path == target ? tr(" (unchanged)", " (bez zmian)") : "") + errors[i]);
    }
    if (auto checked = check(folder, req.directory); !checked.ok) return checked;
    r.detail = (r.ok ? tr("Rename preview: ", "Podgląd zmian: ") : tr("Conflicts — correct pattern: ", "Konflikty — popraw wzorzec: ")) + std::to_string(req.sources.size());
    return r;
}

// Both tmpfs and ext2 increment the sibling parent exactly once per rename.
// Never adopt a newer counter during forward execution. Recovery may re-pin
// the same directory, but still requires the recorded inode version and NOREPLACE.
Result rename_step(const Request &req, file_version_t &expected, const Source &from,
                   const std::string &to, bool recovery) {
    for (int pass = 0; pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        GuardedPath parent;
        auto r = directories(req.destination, parent);
        if (!r.ok) return r;
        if (!(recovery ? same_object(expected, parent.version) : same(expected, parent.version)))
            return fail(EAGAIN, tr("folder changed", "katalog zmieniony"));
        if (!szpont_publish_tree(from.path.c_str(), to.c_str(), &from.version, &parent.version, epoch)) {
            ++expected.changes;
            r.published = true;
            return r;
        }
        int error = errno;
        if (error == EAGAIN && epoch != szpont_tree_epoch()) continue;
        r = fail(error, tr("rename", "zmiana nazwy"));
        // A late write error can be returned after publication. Require both
        // endpoints and the exact parent transition before claiming this step.
        if (error == EIO || error == ENOSPC) {
            ++parent.version.changes;
            file_version_t v{};
            r.published = szpont_lversion(from.path.c_str(), &v) && errno == ENOENT &&
                          check(to, from.version).ok && check(req.destination, parent.version).ok;
        }
        return r;
    }
    return fail(EAGAIN, tr("filesystem busy", "system plików zajęty"));
}

Result prepare_rename(Progress &p, const Request &req, std::vector<std::string> &temporary) {
    p.phase = Phase::Verifying;
    auto r = plan_rename(p, req);
    if (!r.ok) return r;
    if (req.rename_targets != r.rename_targets) return fail(EAGAIN, tr("preview changed", "podgląd zmieniony"));
    const auto &targets = req.rename_targets;
    std::set<std::string> reserved(targets.begin(), targets.end());
    for (const auto &src : req.sources) reserved.insert(src.path);
    temporary.resize(targets.size());
    auto prefix = (req.destination == "/" ? "" : req.destination) + "/.szr-" + std::to_string(getpid()) + "-";
    size_t serial = 0;
    for (size_t i = 0; i < targets.size(); ++i) {
        if (targets[i] == req.sources[i].path) continue;
        for (;;) {
            if (p.stop) return cancelled();
            auto path = prefix + std::to_string(++serial);
            if (!fits(path)) return fail(ENAMETOOLONG, tr("temporary path", "ścieżka tymczasowa"));
            if (!reserved.insert(path).second) continue;
            file_version_t v{};
            if (!szpont_lversion(path.c_str(), &v)) continue;
            if (errno != ENOENT) return fail(errno, tr("reserve temporary path", "rezerwacja ścieżki tymczasowej"));
            temporary[i] = std::move(path);
            break;
        }
    }
    return ok();
}
} // namespace

Result inspect(Source source, Properties &out) {
    Properties snapshot{};
    auto &st = snapshot.metadata;
    const char *path = source.path.c_str();
    if (source.version.filesystem) {
        file_version_t current{};
        if (szpont_lversion(path, &current)) return fail(errno, tr("Checking entry", "Weryfikacja wpisu"));
        if (!same_object(source.version, current)) return fail(EAGAIN, tr("Entry replaced", "Podmieniono wpis"));
        source.version = current;
    }
    if (lstat(path, &st)) return fail(errno, tr("Reading properties", "Odczyt właściwości"));
    if (!source.version.filesystem && (source.version.inode != st.st_ino || source.version.generation != st.st_dev))
        return fail(EAGAIN, tr("Entry replaced", "Podmieniono wpis"));
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        auto n = readlink(path, target, sizeof(target));
        if (n < 0) return fail(errno, tr("Reading link", "Odczyt dowiązania"));
        if (size_t(n) == sizeof(target)) return fail(ENAMETOOLONG, tr("Link target", "Cel dowiązania"));
        snapshot.target.assign(target, n);
    }
    if (source.version.filesystem) {
        auto verified = check(source.path, source.version);
        if (!verified.ok) return verified;
    } else if (S_ISLNK(st.st_mode)) {
        struct stat after{};
        if (lstat(path, &after)) return fail(errno, tr("Checking link", "Weryfikacja dowiązania"));
        if (after.st_dev != st.st_dev || after.st_ino != st.st_ino || !S_ISLNK(after.st_mode))
            return fail(EAGAIN, tr("Link replaced", "Podmieniono dowiązanie"));
    }
    snapshot.source = std::move(source);
    out = std::move(snapshot);
    return ok();
}

namespace {
Result property_directory(const Request &request) {
    file_version_t current{};
    if (request.directory.filesystem) {
        if (szpont_lversion(request.source.c_str(), &current)) return fail(errno, tr("Selection folder", "Katalog zaznaczenia"));
        if (same_object(request.directory, current)) return ok();
    } else {
        struct stat st{};
        if (lstat(request.source.c_str(), &st)) return fail(errno, tr("Selection folder", "Katalog zaznaczenia"));
        if (S_ISDIR(st.st_mode) && st.st_dev == request.directory.generation && st.st_ino == request.directory.inode) return ok();
    }
    return fail(EAGAIN, tr("Selection folder replaced", "Podmieniono katalog zaznaczenia"));
}

bool protected_property(const Request &request, const std::string &path) {
    return path == "/" || reserved_trash_path(path) ||
           (!request.trash_root.empty() && inside(path, request.trash_root)) ||
           (request.source != "/" && !inside(path, request.source));
}

Result change_permissions(Progress &progress, const Request &request, PropertyEntry &entry, mode_t rwx) {
    auto &item = entry.item;
    const auto &source = item.source;
    const auto &st = item.metadata;
    if (!source.version.filesystem || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) || (rwx & ~0777))
        return fail(ENOTSUP, tr("Changing permissions", "Zmiana praw"));
    auto result = check(source.path, source.version);
    if (!result.ok) return result;
    // No pathname chmod fallback: even a replacement after the last check
    // must never redirect the write to another inode.
    int flags = O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | (S_ISDIR(st.st_mode) ? O_DIRECTORY : 0);
    int fd = open(source.path.c_str(), flags | O_RDONLY);
    if (fd < 0 && errno == EACCES && S_ISREG(st.st_mode)) fd = open(source.path.c_str(), flags | O_WRONLY);
    if (fd < 0) return fail(errno, tr("Opening to change permissions", "Otwarcie do zmiany praw"));
    struct stat actual{};
    mode_t requested = (st.st_mode & 07000) | rwx;
    result = check(source.path, source.version, fd);
    if (result.ok && fstat(fd, &actual)) result = fail(errno, tr("Reading permissions", "Odczyt praw"));
    if (result.ok && (actual.st_mode != st.st_mode || actual.st_uid != st.st_uid || actual.st_gid != st.st_gid ||
                      actual.st_dev != st.st_dev || actual.st_ino != st.st_ino)) result = fail(EAGAIN, tr("Entry or permissions changed", "Zmieniono wpis lub prawa"));
    Source parent;
    if (result.ok) result = pin_parent(source.path, parent, entry.parent);
    if (result.ok) result = property_directory(request);
    if (result.ok) result = check(source.path, source.version);
    if (result.ok && (progress.stop || !progress.commit())) result = cancelled();
    if (result.ok && fchmod(fd, requested)) result = fail(errno, tr("Changing permissions", "Zmiana praw"));
    bool written = result.ok;
    if (progress.gate == Gate::Committed) progress.gate = Gate::Open;
    if (result.ok && retry([&] { return fsync(fd); })) {
        result = fail(errno, tr("Permissions changed, disk write unconfirmed", "Zmieniono prawa, nie potwierdzono zapisu na dysku"));
        result.sync_failed = true;
    }
    if (result.ok) {
        file_version_t after{};
        if (fstat(fd, &actual) || fversion(fd, &after)) result = fail(errno, tr("Permissions saved, read failed", "Prawa zapisane, odczyt nieudany"));
        else if (!same_object(source.version, after)) result = fail(EAGAIN, tr("Entry identity changed after save", "Po zapisie zmieniła się tożsamość wpisu"));
        else {
            item.source.version = after;
            item.metadata = actual;
            result = check(source.path, after);
            if (!result.ok) result.detail = tr("Entry unconfirmed after save: ", "Po zapisie nie potwierdzono wpisu: ") + result.detail;
            else if ((actual.st_mode & 07777) != requested) result = fail(EIO, tr("Read permissions differ from requested values", "Odczytano inne prawa niż żądane"));
        }
    }
    finish(fd, result);
    result.published = written;
    return result;
}

Result read_property(const Request &request, PropertyEntry &entry) {
    auto &item = entry.item;
    auto result = property_directory(request);
    if (result.ok) result = inspect(item.source, item);
    if (!result.ok) return result;
    const auto &st = item.metadata;
    if (S_ISLNK(st.st_mode)) entry.problem = tr("Link and target will remain unchanged.", "Dowiązanie i jego cel pozostaną bez zmian.");
    else if (protected_property(request, item.source.path) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))
        entry.problem = tr("Read only: protected or special entry.", "Tylko podgląd: wpis chroniony lub specjalny.");
    else if (!request.directory.filesystem || !item.source.version.filesystem)
        entry.problem = tr("Read only: version unverified.", "Tylko podgląd: brak weryfikacji wersji.");
    else if (geteuid() && geteuid() != st.st_uid) return fail(EPERM, tr("Entry has a different owner", "Wpis ma innego właściciela"));
    else {
        Source parent;
        result = pin_parent(item.source.path, parent, {});
        if (!result.ok) return result;
        entry.parent = parent.version;
        entry.editable = true;
    }
    return ok();
}

Result property_batch(Progress &progress, Request &request) {
    const bool apply = request.operation == Operation::Permissions;
    auto &entries = request.properties;
    Result result = ok();
    size_t success = 0, denied = 0, changed = 0, skipped = 0, stopped = 0, failed = 0, unconfirmed = 0;
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> written;
    // The selection is path-sorted. Revoke traversal on parents last.
    for (size_t i = 0; i < entries.size(); ++i) {
        auto &entry = entries[apply ? entries.size() - 1 - i : i];
        auto &item = entry.item;
        entry.outcome.clear();
        Result status = ok();
        if (progress.stop || progress.cancelled()) status = cancelled();
        else if (!apply) {
            status = read_property(request, entry);
            if (status.ok) entry.state = PropertyState::Success;
        } else if (!entry.editable) {
            if (entry.state == PropertyState::Success || entry.state == PropertyState::Cancelled)
                entry.state = PropertyState::Skipped;
            entry.outcome = tr("No changes", "Bez zmian");
        } else {
            const auto &v = item.source.version;
            auto key = std::make_tuple(v.filesystem, v.inode, v.generation);
            mode_t old = item.metadata.st_mode & 0777;
            mode_t mask = request.permission_mask & 0777;
            mode_t next = (old & ~mask) | (request.permission_values & mask);
            entry.state = PropertyState::Skipped;
            if (protected_property(request, item.source.path)) entry.outcome = tr("No changes", "Bez zmian");
            else if (written.count(key)) {
                status = inspect(item.source, item);
                if (status.ok) entry.outcome = tr("Shared inode — saved once", "Wspólny i-węzeł — zapisano raz");
            } else if (next == old) {
                status = check(item.source.path, v);
                if (status.ok) entry.outcome = tr("No changes", "Bez zmian");
            } else {
                status = change_permissions(progress, request, entry, next);
                if (status.published) {
                    written.insert(key);
                    result.published = true;
                    if (!status.ok) ++unconfirmed;
                }
                if (status.ok) {
                    entry.state = PropertyState::Success;
                    entry.outcome = tr("Permissions saved and verified", "Zapisano i sprawdzono prawa");
                }
            }
        }
        if (!status.ok) {
            if (status.error == ECANCELED) {
                entry.state = PropertyState::Cancelled;
                entry.outcome = tr("Cancelled", "Anulowano");
            } else {
                entry.editable = false;
                entry.state = status.conflict ? PropertyState::Changed :
                    status.error == EPERM || status.error == EACCES || status.error == EROFS ? PropertyState::Denied : PropertyState::Failed;
                entry.problem = status.detail;
                if (status.conflict || status.published) item.metadata = {};
                if (status.published) entry.outcome = tr("Permissions changed, unconfirmed", "Prawa zmieniono, brak potwierdzenia");
                if (!result.error) result.error = status.error;
            }
        }
        switch (entry.state) {
            case PropertyState::Success: ++success; break;
            case PropertyState::Denied: ++denied; break;
            case PropertyState::Changed: ++changed; break;
            case PropertyState::Skipped: ++skipped; break;
            case PropertyState::Cancelled: ++stopped; break;
            case PropertyState::Failed: ++failed; break;
        }
        if (entry.state != PropertyState::Cancelled) ++progress.item;
    }
    if (stopped) result.error = ECANCELED;
    result.ok = !(denied || changed || failed || stopped);
    result.partial = !result.ok && (success || result.published);
    result.detail = std::string(apply ? tr("Saved: ", "Zapisano: ") : tr("Read: ", "Odczytano: ")) + std::to_string(success) +
        tr(" · denied: ", " · odmowy: ") + std::to_string(denied) + tr(" · changed: ", " · zmienione: ") + std::to_string(changed) +
        tr(" · errors: ", " · błędy: ") + std::to_string(failed) + tr(" · skipped: ", " · pominięto: ") + std::to_string(skipped) +
        tr(" · cancelled: ", " · anulowano: ") + std::to_string(stopped);
    if (unconfirmed) result.detail += tr(" · unconfirmed writes: ", " · zapisy bez potwierdzenia: ") + std::to_string(unconfirmed);
    result.properties = std::move(entries);
    return result;
}

struct Measurement {
    Progress &progress;
    std::set<std::pair<dev_t, ino_t>> seen;
    Result result = ok();
    size_t errors{};

    void skip(const std::string &path, int error) {
        if (!errors++) result = fail(error, path.c_str());
    }

    void count(const std::string &path, const struct stat &st) {
        if (!seen.emplace(st.st_dev, st.st_ino).second) return;
        ++progress.total_entries;
        if (!S_ISREG(st.st_mode)) return;
        if (st.st_size < 0 || size_t(st.st_size) > SIZE_MAX - progress.total_bytes.load()) skip(path, EOVERFLOW);
        else progress.total_bytes += st.st_size;
    }

    void walk(int parent, const char *name, const std::string &path, const struct stat &expected,
              const file_version_t *root = nullptr) {
        if (progress.cancelled()) return;
        int fd = retry([&] { return openat(parent, name, O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC); });
        if (fd < 0) return skip(path, errno);
        struct stat st{};
        file_version_t version{};
        int error = 0;
        if (fstat(fd, &st)) error = errno;
        else if (st.st_dev != expected.st_dev || st.st_ino != expected.st_ino) error = EAGAIN;
        else if (fversion(fd, &version)) {
            if ((root && root->filesystem) || (errno != ENOTSUP && errno != ENOSYS)) error = errno;
        } else if (root && root->filesystem && !same(*root, version)) error = EAGAIN;
        if (!error && seen.count({st.st_dev, st.st_ino})) {
            if (close(fd)) skip(path, errno);
            return;
        }
        DIR *dir = error ? nullptr : fdopendir(fd);
        if (!dir) {
            skip(path, error ? error : errno);
            close(fd);
            return;
        }
        if (root && !progress.count) seen.emplace(st.st_dev, st.st_ino); // Single folder: contents only.
        else count(path, st);
        while (!progress.cancelled()) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) skip(path, errno);
                break;
            }
            const char *leaf = entry->d_name;
            if (!strcmp(leaf, ".") || !strcmp(leaf, "..")) continue;
            auto child = path + "/" + leaf;
            if (fstatat(fd, leaf, &st, AT_SYMLINK_NOFOLLOW)) skip(child, errno);
            else if (S_ISDIR(st.st_mode)) {
                if (!fits(child)) skip(child, ENAMETOOLONG);
                else walk(fd, leaf, child, st);
            } else count(child, st);
        }
        if (!progress.cancelled()) {
            file_version_t after{};
            if (version.filesystem && fversion(fd, &after)) skip(path, errno);
            else if (version.filesystem && !same(version, after)) skip(path, EAGAIN);
            else if (fstatat(parent, name, &st, AT_SYMLINK_NOFOLLOW)) skip(path, errno);
            else if (st.st_dev != expected.st_dev || st.st_ino != expected.st_ino) skip(path, EAGAIN);
        }
        if (closedir(dir)) skip(path, errno);
    }
};

Result measure(Progress &progress, const Request &request) {
    Measurement scan{progress, {}};
    auto visit = [&](const Source &source) {
        Properties item{};
        auto result = inspect(source, item);
        if (!result.ok) return scan.skip(source.path, result.error);
        if (source.version.filesystem && !same(source.version, item.source.version)) return scan.skip(source.path, EAGAIN);
        if (S_ISDIR(item.metadata.st_mode)) {
            scan.walk(AT_FDCWD, source.path.c_str(), source.path, item.metadata, &source.version);
            if (!progress.cancelled() && source.version.filesystem) {
                auto verified = check(source.path, source.version);
                if (!verified.ok) scan.skip(source.path, verified.error);
            }
        } else scan.count(source.path, item.metadata);
    };
    if (request.sources.empty()) visit({request.source, request.version});
    for (const auto &source : request.sources) {
        if (progress.cancelled()) break;
        ++progress.item;
        visit(source);
    }
    if (progress.cancelled()) return cancelled();
    if (scan.errors) scan.result.detail = tr("Errors: ", "Błędy: ") + std::to_string(scan.errors) + tr(". First: ", ". Pierwszy: ") + scan.result.detail;
    return scan.result;
}
} // namespace

std::string Executor::conflict_name(size_t item) const {
    if (!request_.items.empty()) return request_.items.at(item - 1).target.original;
    const auto &path = request_.sources.at(item - 1).path;
    return path.substr(path.find_last_of('/') + 1);
}

Executor::~Executor() {
    if (active_) {
        cancel();
        pthread_join(worker_, nullptr);
    }
}

int Executor::start(Request request) {
    if (active_) return EBUSY;
    if (!request.resume.empty() && request.resume.size() != std::max<size_t>(1, request.sources.size())) return EINVAL;
    request_ = std::move(request);
    progress_.phase = Phase::Scanning;
    progress_.stop = false;
    progress_.count = request_.items.empty() ? request_.sources.size() : request_.items.size();
    if (request_.operation == Operation::Undo) progress_.count = request_.history_entry.count;
    if (request_.operation == Operation::RepairLinks) progress_.count = request_.repairs.size();
    if (!request_.properties.empty()) progress_.count = request_.properties.size();
    progress_.irreversible = false;
    progress_.skip_identical = false;
    show_capacity(progress_, {});
    progress_.item = progress_.conflict_item = 0;
    progress_.gate = Gate::Open;
    progress_.entries = 0;
    progress_.bytes = 0;
    progress_.total_entries = 0;
    progress_.total_bytes = 0;
    // Leave room for buffered I/O and filesystem calls on the worker stack.
    pthread_attr_t attr;
    int error = pthread_attr_init(&attr);
    if (error) return error;
    error = pthread_attr_setstacksize(&attr, 512 * 1024);
    if (!error) error = pthread_create(&worker_, &attr, run, this);
    pthread_attr_destroy(&attr);
    active_ = error == 0;
    return error;
}

void Executor::cancel() {
    // A failed conditional publish reopens the gate for another epoch pass.
    if (!creating() || request_.operation == Operation::DirectoryTree || request_.operation == Operation::ClipboardDocument ||
        !request_.document_template.file.path.empty()) progress_.stop = true;
    Gate expected = Gate::Open;
    progress_.gate.compare_exchange_strong(expected, Gate::Cancelled);
}

namespace {
#include "DirectoryTreeCreation.inc"
#include "ClipboardDocument.inc"
#include "DiskUsage.inc"

Result execute(Progress &progress, Request &request) {
    Result result;
    progress.journal.clear();
    if (request.operation == Operation::Usage) return UsageScan{progress, request}.run();
    if (request.operation == Operation::FindDuplicates)
        result = DuplicateSearch::Scan(progress, request.trash_root).run(request.sources);
    else if (request.operation == Operation::ScanTemplates) result = scan_templates(progress, request.source);
    else if (request.operation == Operation::SaveTemplate) result = save_template(progress, request);
    else if (request.operation == Operation::PreviewProject) result = preview_project(progress, request);
    else if (request.operation == Operation::Measure) result = measure(progress, request);
    else if (request.operation == Operation::Inspect || request.operation == Operation::Permissions)
        result = property_batch(progress, request);
    else if (request.operation == Operation::PreviewRename)
        result = plan_rename(progress, request);
    else if (request.operation == Operation::CreateLink) result = create_link(progress, request);
    else if (request.operation == Operation::LocateLink) result = locate_link(progress, request);
    else if (request.operation == Operation::DirectoryTree) result = directory_tree(progress, request);
    else if (request.operation == Operation::ClipboardDocument) result = clipboard_document(progress, request);
    else if (request.creating()) result = create_entry(progress, request);
    else if (request.operation == Operation::Duplicate && request.sources.empty()) result = fail(EINVAL, tr("empty selection", "puste zaznaczenie"));
    else if (!request.sources.empty()) result = transfer_group(progress, request);
    else if (request.operation == Operation::Copy || request.operation == Operation::Move) {
        TransferOutcome item{{request.source, request.version}, request.destination};
        if (!request.resume.empty()) item.pending = request.resume.front();
        result = transfer_item(progress, request, item);
        result.transfers.push_back(std::move(item));
        if (!progress.log || !progress.log->project) prepare_retry(request, result);
    }
    else if (request.operation == Operation::Rename)
        result = transfer(progress, request.source, request.destination,
                               {request.version, request.directory, request.operation != Operation::Copy});
    else result = trash_operation(progress, request);
    result.receipts.swap(progress.journal);
    result.capacity = progress.capacity;
    result.irreversible = progress.irreversible;
    return result;
}

#include "LinkRepairJournal.inc"
#include "UndoJournal.inc"
#include "RenameJournal.inc"
#include "DirectoryComparison.inc"
} // namespace

int open_directory_tree(const Request &request) {
    if (request.operation != Operation::DirectoryTree || request.levels.empty() ||
        request.destination.empty() || request.destination.front() != '/') {
        errno = EINVAL;
        return -1;
    }
    for (const auto &level : request.levels) {
        if (!tree_component(level.name) || !level.identity.filesystem || level.needs_sync) {
            errno = EINVAL;
            return -1;
        }
    }
    int fd;
    file_version_t version{};
    auto r = tree_parent(request, request.levels, request.levels.size(), fd, version);
    if (r.ok) return fd;
    if (fd >= 0) close(fd);
    errno = r.error;
    return -1;
}

void *Executor::run(void *self) {
    auto &job = *static_cast<Executor *>(self);
    const auto op = job.request_.operation;
    VolumeSample volume;
    const bool sampling = op == Operation::Purge || op == Operation::Empty ||
                          (op == Operation::Trash && !job.request_.source.empty());
    DiskUsage space;
    if (sampling) {
        volume.pin(op == Operation::Trash ? job.request_.source : job.request_.destination + "/files", job.request_.directory);
        volume.sample(space);
        space.measured_before = space.known;
        space.before = space.available;
    }
    const bool preview = (op == Operation::Copy || op == Operation::Move || op == Operation::Duplicate) &&
                         !job.request_.sources.empty() && job.request_.resume.empty() && job.request_.planned.empty();
    job.result_ = preview ? preview_collection(job.progress_, job.request_)
                : job.request_.operation == Operation::Compare ? compare_directories(job.progress_, job.request_)
                : (job.request_.operation == Operation::Synchronize || job.request_.operation == Operation::EstimateSync ||
                   job.request_.operation == Operation::Recompare ||
                   job.request_.operation == Operation::DiscardComparison) ? synchronize(job.progress_, job.request_)
                : job.request_.operation == Operation::History ? journaled(job.progress_, job.request_)
                                                             : dispatch_journal(job.progress_, job.request_);
    if (sampling) {
        volume.sample(space);
        if (op == Operation::Trash && volume.fd >= 0)
            find_volume_trashes(space, job.request_.source, job.request_.directory.filesystem, job.request_.destination);
        job.result_.usage = std::make_shared<DiskUsage>(std::move(space));
    }
    job.progress_.phase = Phase::Finished;
    return nullptr;
}

Result Executor::join(RemovePlan &plan) {
    if (!active_) return fail(EINVAL, tr("no active operation", "brak aktywnej operacji"));
    pthread_join(worker_, nullptr);
    active_ = false;
    plan = std::move(request_.plan);
    request_.resume.clear();
    request_.planned.clear();
    std::string{}.swap(request_.clipboard_bytes);
    progress_.check_owner = 0;
    if (!progress_.count && result_.ok && !result_.published && progress_.cancelled()) return cancelled();
    return std::move(result_);
}

} // namespace Szponter::FileOperations
