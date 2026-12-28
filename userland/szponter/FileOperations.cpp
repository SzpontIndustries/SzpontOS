#include "Locale.hpp"
#include "AccountCalendar.hpp"
#include "FileOperations.hpp"
#include "DocumentLaunch.hpp"
#include "ArchiveExtraction.hpp"
#include "ConflictComparison.hpp"
#include "DuplicateSearch.hpp"
#include "ClipboardDocument.hpp"
#include "DocumentExportPlan.hpp"
#include "SessionJournal.hpp"

#include <cerrno>
#include <climits>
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

Result fail(int error, const Message &where) {
    Message reason = error == EAGAIN ? tr("file or folder changed", "plik lub katalog zmieniony") :
                         error == EACCES ? tr("permission denied", "brak uprawnień") : error == EPERM ? tr("operation not permitted", "operacja niedozwolona") :
                         error == EROFS ? tr("read-only filesystem", "system plików tylko do odczytu") :
                         error == ENOSPC ? tr("no space left on device", "brak miejsca na urządzeniu") :
                         error == ELOOP ? tr("unexpected symbolic link", "nieoczekiwane dowiązanie symboliczne") : error_text(error);
    return {false, error, where + ": " + reason,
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

Result position_conflict(const std::string &path) {
    auto result = fail(EAGAIN, tr("Position version conflict · recheck source: ", "Konflikt wersji pozycji · sprawdź źródło ponownie: ") + encode_path(path));
    result.position_conflict = true;
    return result;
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

constexpr size_t run_buffer_size = 32768;
constexpr char zeros[run_buffer_size]{};
constexpr unsigned long tmpfs_magic = 0x01021994;

// This describes write granularity only. Tmpfs reports its page size in
// f_bsize, but charges quota even for pages that never become resident.
size_t sparse_write_unit(const struct statfs &fs) {
    if (fs.f_type == tmpfs_magic) {
        const size_t page = fs.f_bsize;
        return page && run_buffer_size % page == 0 ? page : 0;
    }
    return fs.f_type == 0xef53 && (fs.f_bsize == 1024 || fs.f_bsize == 2048 || fs.f_bsize == 4096)
        ? fs.f_bsize : 0;
}

void prepare_sparse_stage(Progress &p, int directory) {
    struct statfs fs{};
    p.sparse_block = retry([&] { return fstatfs(directory, &fs); }) ? 0 : sparse_write_unit(fs);
    p.staged_holes = false;
}

// Cache the boundary across buffers. Range probes change the descriptor's
// position, so all payload and EOF reads use explicit logical offsets.
struct FileRange {
    size_t end{};
    bool hole{};

    Result locate(int fd, size_t pos, size_t size) {
        if (pos < end) return ok();
        auto data = retry([&] { return lseek(fd, pos, SEEK_DATA); });
        if (data < 0 && errno == ENXIO) {
            hole = true;
            end = size;
            return ok();
        }
        hole = data >= 0 && size_t(data) > pos;
        auto next = data;
        if (data >= 0 && size_t(data) == pos)
            next = retry([&] { return lseek(fd, pos, SEEK_HOLE); });
        if (next < 0) {
            int error = errno;
            if (error != EINVAL && error != ENOTSUP && error != ENOSYS && error != ESPIPE)
                return fail(error, tr("locate file data", "wyszukiwanie danych pliku"));
            end = size; // Unsupported: scan the remaining bytes as dense data.
        } else {
            end = size_t(next);
            if (end <= pos || end > size || (hole && end == size))
                return fail(EAGAIN, tr("file layout changed", "zmieniony układ pliku"));
        }
        return ok();
    }
};

// Both the space probe and staging consume aligned runs, even on short reads.
// A zero block size selects an ordinary sequential copy.
template<class Consume>
Result scan_runs(Progress &p, int fd, size_t size, const size_t &block, Consume consume) {
    char buffer[run_buffer_size];
    FileRange range;
    for (size_t pos = 0; pos < size;) {
        if (p.cancelled()) return cancelled();
        auto located = range.locate(fd, pos, size);
        if (!located.ok) return located;
        // Source and destination block sizes can differ. Skip only complete
        // destination blocks; assemble mixed boundary blocks in the buffer.
        if (block && range.hole) {
            size_t end = range.end == size ? size : range.end - range.end % block;
            if (end > pos) {
                auto r = consume(pos, nullptr, end - pos);
                if (!r.ok) return r;
                pos = end;
                continue;
            }
        }
        size_t count = std::min(size - pos, sizeof(buffer));
        if (block && range.end - pos < count)
            count = std::min(count, ((range.end - pos + block - 1) / block) * block);
        for (size_t used = 0; used < count;) {
            if (p.cancelled()) return cancelled();
            auto r = range.locate(fd, pos + used, size);
            if (!r.ok) return r;
            size_t chunk = std::min(count - used, range.end - pos - used);
            if (range.hole) {
                memset(buffer + used, 0, chunk);
                used += chunk;
                continue;
            }
            auto n = retry([&] { return pread(fd, buffer + used, chunk, pos + used); });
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
    auto extra = retry([&] { return pread(fd, buffer, 1, size); });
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
        if (p.cancelled()) return cancelled();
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
Result read_block(Progress &p, int fd, char *buffer, size_t size, size_t pos, bool hole) {
    if (hole) {
        memset(buffer, 0, size);
        return ok();
    }
    while (size) {
        if (p.cancelled()) return cancelled();
        auto n = pread(fd, buffer, size, pos);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return fail(errno, tr("verification read", "odczyt kontrolny"));
        if (!n) return fail(EIO, tr("unexpected EOF during verification", "nieoczekiwany koniec pliku podczas kontroli"));
        buffer += n;
        pos += n;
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
    FileRange left, right;
    for (size_t pos = 0; r.ok && pos < payload(e);) {
        if (p.cancelled()) { r = cancelled(); break; }
        r = left.locate(input, pos, payload(e));
        if (r.ok) r = right.locate(output, pos, payload(e));
        if (!r.ok) break;
        size_t n = std::min(left.end, right.end) - pos;
        bool shared_gap = left.hole && right.hole;
        if (!shared_gap) {
            n = std::min(n, sizeof(a));
            r = read_block(p, input, a, n, pos, left.hole);
            if (r.ok) r = read_block(p, output, b, n, pos, right.hole);
        }
        if (r.ok && different) p.total_bytes += n;
        if (r.ok && !shared_gap && memcmp(a, b, n)) {
            if (different) { *different = true; break; }
            r = fail(EIO, tr("file contents differ", "różna zawartość plików"));
        }
        if (r.ok && !different) p.verified_bytes += n;
        pos += n;
    }
    for (int fd : {input, output}) {
        if (different && *different) break;
        while (r.ok) {
            if (p.cancelled()) { r = cancelled(); break; }
            auto n = pread(fd, a, 1, payload(e));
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
             const Source *sidecar = nullptr, const std::string &retained = {}) {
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
            if (!retained.empty()) {
                epoch = szpont_tree_epoch();
                if (!epoch) return fail(EAGAIN, tr("cleanup fence unavailable", "brak ochrony sprzątania"));
                removed = check(retained + e.suffix, e.source);
                if (!removed.ok) return removed;
            }
            if (directory && staged) {
                // Recovery may run after navigation or a failed cleanup. Bind
                // the whole ancestor chain to the conditional unlink, even
                // when cancellation prevents a normal validate() pass.
                epoch = szpont_tree_epoch();
                if (!epoch) return fail(EAGAIN, root);
                removed = check(parent_of(root), *directory);
                for (size_t n = i; removed.ok && n;) {
                    n = tree[n].parent;
                    removed = check(root + tree[n].suffix, tree[n].staged);
                }
                if (!removed.ok) break;
            } else if (directory) {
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
            if (!staged || remaining) break;
            continue;
        }
        if (staged && remaining) *remaining = i;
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

Result finalize_directories(Progress &, Tree &, const std::string &, size_t);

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
    return finalize_directories(progress, tree, tmp, finalized);
}

Result finalize_directories(Progress &progress, Tree &tree, const std::string &tmp, size_t finalized) {
    const bool journal_tree = progress.log && S_ISDIR(tree.front().st.st_mode);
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
    Source sidecar{}, restore_base{}; // Runtime fences supplied by the enclosing Trash intent.
    using CopyKey = std::pair<unsigned long, VersionKey>;
    struct Copy { Entry *entry; std::string path; };
    std::map<CopyKey, std::vector<Copy>> copies;
    struct Item {
        Source source;
        std::string target;
        std::shared_ptr<TransferPlan> plan{std::make_shared<TransferPlan>()};
        bool skipped{}, removing{};
        size_t remaining{};
        Message issue{};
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
    size_t manifest_dirs{};
    Source tmpfs_parent{};
};

// Sample type and both quotas together on the directory we actually pinned.
Result sample_volume(const Source &parent, struct statfs &stats, bool &known) {
    int fd = retry([&] { return open(parent.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
    if (fd < 0) return fail(errno, tr("open destination directory", "otwarcie katalogu docelowego"));
    file_version_t version{};
    auto r = ok();
    if (retry([&] { return fversion(fd, &version); })) r = fail(errno, tr("identify destination", "identyfikacja celu"));
    else if (!same_object(version, parent.version)) r = fail(EAGAIN, tr("destination replaced", "cel podmieniony"));
    known = r.ok && !retry([&] { return fstatfs(fd, &stats); });
    finish(fd, r);
    return r;
}

size_t volume_bytes(size_t blocks, size_t unit) {
    return unit && blocks > SIZE_MAX / unit ? SIZE_MAX : blocks * unit;
}

Result refresh_tmpfs(const Source &parent, Capacity &c) {
    struct statfs stats{};
    bool known = false;
    auto r = sample_volume(parent, stats, known);
    if (!r.ok) return r;
    if (!known || stats.f_type != tmpfs_magic || stats.f_bsize != c.unit ||
        stats.f_bavail > stats.f_blocks || stats.f_ffree > stats.f_files)
        return fail(EAGAIN, tr("recheck destination capacity", "sprawdź ponownie pojemność celu"));
    c.free_blocks = stats.f_bavail;
    c.available = volume_bytes(c.free_blocks, c.unit);
    c.free_nodes = stats.f_ffree;
    c.node_shortage = c.nodes > c.free_nodes;
    c.state = c.node_shortage || c.blocks > c.free_blocks ? SpaceState::Shortage : SpaceState::Estimate;
    return ok();
}

bool rename_only(const TransferPlan &plan, bool moving) {
    return moving && !plan.subset && plan.tree.front().source.filesystem == plan.destination_parent.version.filesystem &&
           !plan.steps.front().folder.filesystem && !plan.steps.front().replace.filesystem && !plan.steps.front().ready;
}

Result plan_capacity(Progress &p, const TransferPlan &plan, const std::string &source, bool moving,
                     bool measure = false, bool synchronization = false, VolumeBudget *group = nullptr) {
    const auto &parent = plan.destination_parent;
    const bool rename = rename_only(plan, moving);
    if (rename && !group) return ok(); // Collections also display zero-cost volumes.
    struct statfs stats{};
    bool known = false;
    auto r = sample_volume(parent, stats, known);
    if (!r.ok) return r;
    const bool ext2 = known && stats.f_type == 0xef53;
    const bool tmpfs = known && stats.f_type == tmpfs_magic;
    size_t unit = stats.f_frsize ? stats.f_frsize : stats.f_bsize;
    VolumeBudget local;
    auto &[c, peak_blocks, minimum, estimated, live_nodes, live_bytes, reclaim, replaced_links, files,
           manifest_dirs, tmpfs_parent] = group ? *group : local;
    if (group && c.state == SpaceState::Unavailable) return ok();
    if (tmpfs_parent.version.filesystem && (!tmpfs || unit != c.unit))
        return fail(EAGAIN, tr("recheck destination capacity", "sprawdź ponownie pojemność celu"));
    if (c.unit && c.unit != unit) known = false;
    c.blocks_known = known && unit && stats.f_blocks && stats.f_bavail <= stats.f_blocks;
    c.nodes_known = known && stats.f_files && stats.f_ffree <= stats.f_files;
    if (!c.blocks_known && !c.nodes_known) {
        c.state = SpaceState::Unavailable;
        show_capacity(p, c);
        return ok();
    }
    if (!unit) unit = 1; // Inode-only reports never display the byte estimate.
    const bool sparse_accounting = ext2 && sparse_write_unit(stats) == unit;
    auto add = [](size_t &total, size_t n) { total += std::min(n, SIZE_MAX - total); };
    c.unit = unit;
    c.free_blocks = stats.f_bavail;
    c.available = volume_bytes(stats.f_bavail, unit);
    c.free_nodes = stats.f_ffree;
    if (tmpfs && !tmpfs_parent.version.filesystem) tmpfs_parent = parent;
    if (manifest_dirs) {
        add(live_nodes, manifest_dirs);
        c.nodes = std::max(c.nodes, live_nodes);
        if (!tmpfs) add(estimated, manifest_dirs);
        peak_blocks = std::max(peak_blocks, estimated);
        manifest_dirs = 0;
    }
    bool shortage = false;
    for (const auto &step : plan.steps) {
        if (rename) break;
        if (step.done || step.skipped || step.folder.filesystem) continue;
        if (plan.local_merge(moving)) {
            // Both files keep their inodes. A protected replacement keeps
            // an extra directory record; never credit the old file's blocks.
            if (step.replace.filesystem && !tmpfs) {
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
            // Archive entries have no source inode. Their plan explicitly
            // names the earlier payload owner of each hard link instead.
            if (S_ISREG(e.st.st_mode) && !e.source.filesystem && e.first != i) continue;
            if (S_ISREG(e.st.st_mode) && e.source.filesystem && e.st.st_nlink > 1 &&
                (!files.insert(version_key(e.source)).second ||
                 (p.log && p.log->copies.count({parent.version.filesystem, version_key(e.source)})))) continue;
            if (staged) continue;
            add(live_nodes, 1);
            size_t n = payload(e);
            if (tmpfs) {
                // tmpfs_attach charges the link's NUL too. tmpfs_reserve
                // charges every page through EOF, even for a hole-only file.
                if (S_ISLNK(e.st.st_mode)) add(estimated, n / unit + 1);
                else if (S_ISREG(e.st.st_mode)) add(estimated, n / unit + (n % unit != 0));
                continue;
            }
            size_t blocks = n / unit + (n % unit != 0);
            if (S_ISREG(e.st.st_mode)) {
                add(live_bytes, n);
                if (measure && sparse_accounting && n) {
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
                    if (e.source.filesystem)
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
        c.nodes = std::max(c.nodes, live_nodes);
        if (tmpfs) {
            // st_blocks describes resident pages, not quota. An open handle
            // can pin both quotas after unlink. Count releases only once
            // they are visible in a fresh statfs sample.
            peak_blocks = estimated;
            shortage |= c.blocks_known && peak_blocks > c.free_blocks;
            continue;
        }
        size_t budget = c.available;
        add(budget, reclaim);
        peak_blocks = std::max(peak_blocks, estimated - std::min(estimated, reclaim / unit));
        shortage |= c.blocks_known && (ext2 ? minimum > budget / unit : live_bytes > budget);
        if (!step.review_target && step.replace.filesystem &&
            ++replaced_links[{step.replace.filesystem, step.replace.inode}] == step.target_links) {
            if (live_nodes) --live_nodes;
            add(reclaim, step.reclaim_sectors > SIZE_MAX / 512 ? SIZE_MAX : step.reclaim_sectors * 512);
        }
    }
    // Tmpfs directory entries do not consume the file page quota.
    c.blocks = peak_blocks;
    if (c.nodes && !tmpfs) add(c.blocks, 1);
    c.required = volume_bytes(c.blocks, unit);
    if (synchronization || (group && !tmpfs)) {
        // Sparse scans can take a long time. Sample the pool again after the
        // last read, and include rounded allocations and the staging name.
        r = sample_volume(parent, stats, known);
        if (!r.ok) return r;
        c.blocks_known &= known && unit == (stats.f_frsize ? stats.f_frsize : stats.f_bsize) &&
                          stats.f_blocks && stats.f_bavail <= stats.f_blocks;
        c.nodes_known &= known && stats.f_files && stats.f_ffree <= stats.f_files;
        if (!c.blocks_known && !c.nodes_known) c.state = SpaceState::Unavailable;
        c.free_blocks = stats.f_bavail;
        c.available = volume_bytes(c.free_blocks, unit);
        c.free_nodes = stats.f_ffree;
        shortage = c.blocks_known && c.blocks > c.free_blocks;
    }
    c.node_shortage = c.nodes_known && c.nodes > c.free_nodes;
    if (shortage && !c.node_shortage && !measure && sparse_accounting)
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
                conflict.incoming = ConflictComparison::snapshot({src, expected.source}, incoming);
                conflict.existing = ConflictComparison::snapshot(conflict.existing.file, existing);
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
    prepare_sparse_stage(progress, fd);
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

// Freeze the entire preorder at discovery. Neither preview nor confirmation
// may adopt a newer descendant just because the root still matches.
bool scan_project(Progress &p, DocumentTemplate &doc) {
    if (doc.file.version.filesystem != doc.directory.filesystem) return false;
    // Opening the undo journal can itself create directories or checkpoints.
    const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
    std::string journal;
    if (state && *state == '/') journal = state;
    else if (home && *home == '/') {
        journal = home;
        while (!journal.empty() && journal.back() == '/') journal.pop_back();
        journal += "/.local/state";
    }
    while (!journal.empty() && journal.back() == '/') journal.pop_back();
    if (inside(journal + "/szponter", doc.file.path)) return false;
    auto plan = std::make_shared<TransferPlan>();
    auto &tree = plan->tree;
    if (!snapshot(p, tree, doc.file.path, true).ok || !same(tree.front().source, doc.file.version) ||
        !S_ISDIR(tree.front().st.st_mode) || !validate(p, tree, doc.file.path, false).ok) return false;
    for (const auto &e : tree) {
        if (!S_ISREG(e.st.st_mode)) continue;
        if (payload(e) > SIZE_MAX - doc.size) return false;
        doc.size += payload(e);
        ++doc.files;
    }
    plan->source_parent = {parent_of(doc.file.path), doc.directory};
    auto &step = plan->steps.emplace_back();
    step.end = tree.size();
    step.naming = Naming::Fixed;
    doc.project = std::move(plan);
    return true;
}

Result project_target(const std::string &src, const std::string &dst, const TransferPlan &plan) {
    if (inside(dst, src) || descendant(src, dst)) return fail(EINVAL, tr("destination inside template", "cel wewnątrz szablonu"));
    struct stat st{};
    if (!retry([&] { return lstat(dst.c_str(), &st); })) return fail(EEXIST, tr("project name", "nazwa projektu"));
    if (errno != ENOENT) return fail(errno, tr("inspect project destination", "kontrola celu projektu"));
    for (const auto &e : plan.tree)
        if (S_ISDIR(e.st.st_mode) && same_object(e.source, plan.destination_parent.version))
            return fail(EINVAL, tr("destination inside template", "cel wewnątrz szablonu"));
    return ok();
}

Result plan_project(Progress &p, const Request &req, TransferPlan &plan) {
    const auto &doc = req.document_template;
    const auto &dst = req.destination;
    std::string checked;
    if (!doc.project || req.source != doc.file.path || !same(req.version, doc.file.version) ||
        !req.directory.filesystem || !fits(dst) || !decode_path(encode_path(dst), checked) || checked != dst ||
        reserved_trash_path(dst) || (!req.trash_root.empty() && inside(dst, req.trash_root)))
        return fail(EINVAL, tr("invalid project destination", "błędny cel projektu"));
    plan = *doc.project;
    auto r = pin_parent(req.source, plan.source_parent, doc.directory);
    if (r.ok) r = check(plan.source_parent.path, doc.directory);
    if (r.ok) r = pin_parent(dst, plan.destination_parent, req.directory);
    if (r.ok) r = project_target(req.source, dst, plan);
    if (r.ok) r = validate(p, plan.tree, req.source, false);
    if (r.ok) r = Publication(dst, Naming::Fixed).prepare(p, plan.tree);
    if (r.ok) r = plan_capacity(p, plan, req.source, false);
    return r;
}

Result preview_project(Progress &p, const Request &req) {
    TransferPlan plan;
    auto r = plan_project(p, req, plan);
    if (p.cancelled()) return cancelled();
    r.report.push_back(tr("Target: ", "Cel: ") + req.destination);
    r.report.push_back(tr("Template: ", "Szablon: ") + req.source);
    if (!r.ok && r.error != ENOSPC) return r;
    const auto &doc = req.document_template;
    auto summary = std::to_string(doc.files) + tr(" files · ", " plików · ") + std::to_string(plan.tree.size() - doc.files) +
                   tr(" folders · ", " katalogów · ") + std::to_string(doc.size) + " B";
    if (r.ok) r.detail = tr("New project · ", "Nowy projekt · ") + summary;
    r.report.push_back(summary);
    for (const auto &e : plan.tree) {
        if (p.cancelled()) return cancelled();
        r.report.push_back(req.name + e.suffix + (S_ISDIR(e.st.st_mode) ? "/" : " · " + std::to_string(payload(e)) + " B"));
    }
    return r;
}

// A single selection is the root itself. For siblings, project only the
// selected branches onto a private copy of their common directory.
Result template_selection(Progress &p, const Request &req, TransferPlan &plan, const std::string &root) {
    auto &tree = plan.tree;
    const bool group = req.sources.size() > 1;
    std::vector<PendingEntry> pending;
    if (group) {
        auto &base = tree.emplace_back();
        base.source = req.directory;
        if (lstat(root.c_str(), &base.st)) return fail(errno, tr("inspect selection folder", "kontrola katalogu zaznaczenia"));
        if (!S_ISDIR(base.st.st_mode)) return fail(ENOTDIR, tr("selection folder", "katalog zaznaczenia"));
        ++p.total_entries;
    }
    std::map<std::string, file_version_t> selected;
    for (const auto &item : req.sources) {
        if (p.cancelled()) return cancelled();
        if (!fits(item.path) || parent_of(item.path) != req.source || reserved_trash_path(item.path) ||
            (!req.trash_root.empty() && inside(item.path, req.trash_root)) ||
            !selected.emplace(item.path, item.version).second) return fail(EINVAL, tr("invalid selection", "błędne zaznaczenie"));
        if (inside(req.destination, item.path) || descendant(item.path, req.destination))
            return fail(EINVAL, tr("template folder inside selection", "katalog szablonów w zaznaczeniu"));
        pending.push_back({group ? item.path.substr(item.path.find_last_of('/')) : "", 0});
    }
    std::reverse(pending.begin(), pending.end());
    auto r = snapshot(p, tree, root, true, std::move(pending));
    if (!r.ok) return r;
    for (auto &entry : tree) {
        if (p.cancelled()) return cancelled();
        if (!group || !entry.suffix.empty()) {
            if (same_object(entry.source, plan.destination_parent.version))
                return fail(EINVAL, tr("template folder inside selection", "katalog szablonów w zaznaczeniu"));
            if (group ? !entry.parent : entry.suffix.empty()) {
                auto path = group && root == "/" ? entry.suffix : root + entry.suffix;
                auto it = selected.find(path);
                if (it == selected.end() || !same(entry.source, it->second)) return fail(EAGAIN, tr("selection changed", "zaznaczenie zmienione"));
            }
        }
        // Never propagate public access or special mode bits into Templates.
        entry.st.st_mode = S_ISDIR(entry.st.st_mode) ? S_IFDIR | 0700 : S_IFREG | 0600 | (entry.st.st_mode & 0100);
    }
    auto &step = plan.steps.emplace_back();
    step.end = tree.size();
    step.naming = Naming::Fixed;
    return ok();
}

Result save_template(Progress &p, const Request &req) {
    const auto &folder = req.destination;
    const auto &name = req.name;
    const auto dst = folder + "/" + name;
    if (req.sources.empty() || req.sources.size() > 65535 || !req.directory.filesystem ||
        folder.empty() || folder == "/" || folder.back() == '/' || reserved_trash_path(dst) ||
        (!req.trash_root.empty() && inside(dst, req.trash_root)) || !fits(dst) || name.empty() ||
        name.front() == '.' || name.find('/') != name.npos ||
        std::any_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; }))
        return fail(EINVAL, tr("invalid template name or location", "błędna nazwa lub lokalizacja szablonu"));
    Source source, destination;
    auto r = directories(req.source, source);
    if (r.ok) r = directories(folder, destination);
    if (!r.ok) return r;
    if (!same_object(source.version, req.directory)) return fail(EAGAIN, tr("selection folder changed", "katalog zaznaczenia zmieniony"));
    struct stat st{};
    if (lstat(folder.c_str(), &st) || st.st_uid != geteuid() || (st.st_mode & 0022) ||
        access(folder.c_str(), R_OK | W_OK | X_OK)) return fail(EACCES, tr("unsafe or unwritable template folder", "katalog szablonów niebezpieczny lub bez prawa zapisu"));
    if (!lstat(dst.c_str(), &st)) return fail(EEXIST, tr("Name taken. Choose another template name", "Nazwa zajęta. Wybierz inną nazwę szablonu"));
    if (errno != ENOENT) return fail(errno, tr("inspect template name", "kontrola nazwy szablonu"));

    const bool group = req.sources.size() > 1;
    const auto &root = group ? req.source : req.sources.front().path;
    auto plan = req.template_plan;
    if (!plan) {
        auto preview = std::make_shared<TransferPlan>();
        preview->source_parent = source;
        preview->destination_parent = destination;
        r = template_selection(p, req, *preview, root);
        if (!r.ok) return r;
        plan = std::move(preview);
    } else if (plan->tree.empty() || plan->destination_parent.path != folder ||
               !same(plan->destination_parent.version, destination.version) ||
               !same_object(plan->source_parent.version, source.version)) return fail(EAGAIN, tr("template location changed", "lokalizacja szablonu zmieniona"));

    const auto &tree = plan->tree;
    Publication target(dst, Naming::Fixed);
    target.saving_template = true;
    r = validate(p, tree, root, false);
    if (r.ok) r = target.prepare(p, tree);
    if (r.ok) r = plan_capacity(p, *plan, root, false);
    if (r.ok) r = check(folder, destination.version);
    if (!r.ok) return r;
    if (req.template_plan) {
        p.total_entries = tree.size();
        for (const auto &entry : tree) p.total_bytes += payload(entry);
        Transfer expected{tree.front().source, destination.version, false};
        if (!group) expected.source_parent = source.version;
        return publish_copy(p, root, target, expected, nullptr, nullptr, {}, &tree);
    }
    r.detail = S_ISDIR(tree.front().st.st_mode) ? tr("Project template", "Szablon projektu") : tr("Document template", "Szablon dokumentu");
    r.report.push_back(tr("Source: ", "Źródło: ") + root);
    r.report.push_back(tr("Target: ", "Cel: ") + dst);
    for (const auto &entry : tree) {
        if (p.cancelled()) return cancelled();
        r.report.push_back(name + entry.suffix + (S_ISDIR(entry.st.st_mode) ? "/" : " · " + std::to_string(payload(entry)) + " B"));
    }
    r.template_plan = std::move(plan);
    return r;
}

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

enum class TrashPhase : unsigned { Planned, Reserving, Ready, Done, Skipped };
struct TrashStep {
    TrashItem item;
    std::string root, destination;
    file_version_t parent{}, metadata{};
    TrashPhase phase{};
    Receipt removal{};
    std::shared_ptr<TransferLog> transfer{};
    Source staging{};
    std::string publishing{};
};
struct TrashBatch {
    UndoJournal &journal;
    std::map<std::string, file_version_t> directories, created;
    TrashStep *step{};
    DuplicateKeepers compared{};
    AccountCalendar calendar{};
    Result prepare(const Trash &, const std::string &, file_version_t, file_version_t);
    Result remember(const Source &folder);
    Result create_parent(Progress &, const Source &, Source &);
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
    batch.calendar.refresh();
    time_t now = time(nullptr);
    auto date = batch.calendar.zone ? batch.calendar.zone->format(now) : std::string{};
    if (now < 0 || date.size() != 19) return fail(EIO, tr("deletion time", "czas usunięcia"));
    date[10] = 'T';
    auto original = trash.volume.empty() ? req.source : req.source.substr(trash.volume == "/" ? 1 : trash.volume.size() + 1);
    // Keep the standard local field for other readers. The instant also
    // distinguishes the two occurrences of a repeated autumn wall time.
    auto data = "[Trash Info]\nPath=" + encode_path(original) + "\nDeletionDate=" + date +
                "\nX-Szpont-DeletionEpoch=" + std::to_string(now) + "\n";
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

Result read_info(GuardedPath &info, std::string &original, const std::string &volume, unsigned long filesystem,
                 DeletionTime *deleted = nullptr) {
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
    constexpr std::string_view epoch_key = "X-Szpont-DeletionEpoch=";
    std::optional<time_t> epoch;
    bool seen_epoch = false;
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
        } else if (deleted && line.rfind(epoch_key, 0) == 0) {
            // An unknown or malformed extension must not prevent restoration.
            auto value = line.substr(epoch_key.size());
            epoch.reset();
            if (!seen_epoch && !value.empty() && value.size() <= 12 && value.find_first_not_of("0123456789") == value.npos) {
                auto seconds = strtoll(value.c_str(), nullptr, 10);
                if (seconds <= 253402300799LL) epoch = seconds;
            }
            seen_epoch = true;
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
    if (deleted) {
        date[10] = ' ';
        *deleted = {epoch, epoch ? std::string{} : date};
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

Result mapped_transfer(Progress &, TrashBatch &, const Trash &, const Source &);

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
    if (!target.mapped.empty()) original = target.mapped;
    auto folder = parent_of(original);
    GuardedPath parent;
    r = directories(target.ancestor.path.empty() ? folder : target.ancestor.path, parent);
    if (!r.ok) return r;
    if (!same_object(target.ancestor.version, parent.version)) return fail(EAGAIN, tr("restore location changed", "lokalizacja przywracania zmieniona"));
    if (target.mapped.empty() && parent.version.filesystem != req.version.filesystem) return fail(EXDEV, tr("restore location", "lokalizacja przywracania"));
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
        if (!target.mapped.empty()) {
            r = batch.create_parent(progress, parent, child);
            parent = child;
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
    if (r.ok && !target.mapped.empty()) return mapped_transfer(progress, batch, trash, parent);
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
    if (!read_info(record, target.original, trash_volume(root), filesystem, &target.deleted).ok) return {};
    target.metadata = record.version;
    if (!directories(parent_of(target.original), target.ancestor, {}, false, true).ok) target.ancestor = {};
    return target;
}

std::string restore_prefix(const std::vector<TrashItem> &items) {
    std::string base;
    for (const auto &item : items) {
        const auto &path = item.target.original;
        if (!fits(path) || !item.target.metadata.filesystem) return {};
        if (base.empty()) base = parent_of(path);
        while (base != "/" && !inside(parent_of(path), base)) base = parent_of(base);
    }
    return base;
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
            const bool can_merge = !changed && request.restore_base.path.empty() &&
                (request.operation == Operation::Copy || request.operation == Operation::Move);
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
                    conflict.incoming = ConflictComparison::snapshot(source, incoming);
                    conflict.existing = ConflictComparison::snapshot({destination, version}, existing);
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
Result abandon_stage(Progress &p, TransferLog &log, TransferPlan &plan, TransferPlan::Step &s,
                     const std::string &retained = {}) {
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
        auto &entry = plan.tree[s.index + s.ready];
        auto &scratch = entry.staged;
        unsigned long epoch = 0;
        if (!retained.empty()) {
            epoch = szpont_tree_epoch();
            r = check(retained + entry.suffix.substr(plan.tree[s.index].suffix.size()), entry.source);
            if (!epoch || !r.ok) return fail(EAGAIN, tr("source changed before cleanup", "źródło zmieniono przed sprzątaniem"));
        }
        if (szpont_publish_tree(s.scratch.c_str(), nullptr, &scratch, nullptr, epoch))
            return fail(errno, tr("remove temporary document", "usuwanie dokumentu tymczasowego"));
        scratch = {};
        s.scratch.clear();
    }
    auto *previous = p.log;
    p.log = &log;
    r = erase(p, tree, s.temporary, true, {}, nullptr, false, nullptr, nullptr, nullptr, nullptr, retained);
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
    result.detail = Message(result.error == ECANCELED ? tr("Cancelled. ", "Anulowano. ") : uncertain ? tr("Unverified publication. ", "Niezweryfikowana publikacja. ") :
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
        Message state = r.conflict ? tr("Conflict: ", "Konflikt: ") : r.partial ? tr("Partially removed: ", "Częściowo usunięto: ") : "";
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
    summary.detail = Message(p.stop && !summary.ok ? tr("Cancelled. ", "Anulowano. ") : "") + tr("Undone ", "Cofnięto ") +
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
        if (request.manifest && !request.manifest->hits.empty()) {
            // A late collision may leave a rename intent. Preserve it for
            // reconciliation, rather than treating Skip as a completed item.
            auto &pending = *p.log->current->plan;
            pending.deferred = ENOSPC;
            if (!pending.steps.empty()) pending.steps.front().review_target = true;
        } else p.log->current->skipped = true;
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
    summary.detail = Message(p.stop && !summary.ok ? tr("Cancelled. ", "Anulowano. ") : "") +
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
    result.detail = Message(apply ? tr("Saved: ", "Zapisano: ") : tr("Read: ", "Odczytano: ")) + std::to_string(success) +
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

constexpr int tree_flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;

bool tree_component(const std::string &name) {
    return !name.empty() && name != "." && name != ".." && name.size() <= component_limit &&
           name.find('/') == std::string::npos &&
           std::none_of(name.begin(), name.end(), [](unsigned char c) { return c < 32 || c == 127; });
}

// Reopen from the namespace root, never through a multi-component open.
// A descriptor alone would remain usable after its ancestor was moved away.
Result tree_parent(const Request &request, const std::vector<DirectoryLevel> &levels,
                   size_t count, int &fd, file_version_t &version) {
    fd = retry([] { return open("/", tree_flags); });
    if (fd < 0) return fail(errno, tr("open root", "otwarcie katalogu głównego"));
    auto descend = [&](const std::string &name) {
        int next = retry([&] { return openat(fd, name.c_str(), tree_flags); });
        if (next < 0) return fail(errno, name.c_str());
        Result r = ok();
        finish(fd, r);
        fd = next;
        return r;
    };
    auto identify = [&](const file_version_t &expected) {
        if (retry([&] { return fversion(fd, &version); })) return fail(errno, tr("identify folder", "identyfikacja katalogu"));
        return same_object(expected, version) ? ok() : fail(EAGAIN, tr("folder replaced", "katalog podmieniony"));
    };
    const auto &base = request.destination;
    for (size_t start = 1; start < base.size();) {
        auto end = base.find('/', start);
        auto name = base.substr(start, end - start);
        if (!tree_component(name)) return fail(EINVAL, tr("base folder", "katalog bazowy"));
        auto r = descend(name);
        if (!r.ok) return r;
        if (end == std::string::npos) break;
        start = end + 1;
    }
    auto r = identify(request.directory);
    for (size_t i = 0; r.ok && i < count; ++i) {
        r = descend(levels[i].name);
        if (r.ok) r = identify(levels[i].identity);
    }
    return r;
}

Result tree_level(Progress &progress, int parent, file_version_t before,
                  DirectoryLevel &level, bool preview) {
    const char *name = level.name.c_str();
    const bool publish = !preview && !level.identity.filesystem;
    if (publish) {
        if (level.created) return fail(EAGAIN, tr("unknown folder identity", "nieznana tożsamość katalogu"));
        progress.phase = Phase::Publishing;
        if (progress.stop || !progress.commit()) return cancelled();
        if (retry([&] { return mkdirat(parent, name, 0755); })) return fail(errno, name);
        level.created = level.needs_sync = true;
    }

    int child = retry([&] { return openat(parent, name, tree_flags); });
    file_version_t actual{};
    Result r = ok();
    if (child < 0) {
        if (preview && errno == ENOENT) return ok();
        r = fail(errno, name);
    } else if (retry([&] { return fversion(child, &actual); })) r = fail(errno, name);
    else if (!actual.filesystem) r = fail(ENOTSUP, name);
    else if (publish) {
        // mkdirat has no returned handle. Require exactly one parent mutation
        // between the snapshot and opening the child, as in create_entry.
        ++before.changes;
        r = check({}, before, parent);
        if (r.ok && actual.filesystem != before.filesystem) r = fail(EAGAIN, name);
    } else if (!preview && !same_object(level.identity, actual)) r = fail(EAGAIN, name);
    if (r.ok) level.identity = actual;

    // Never interrupt a publication between mkdir and the two sync attempts.
    // On retry, only sync an already published directory after reidentifying it.
    if (publish || (r.ok && level.needs_sync)) {
        progress.phase = Phase::Syncing;
        Result child_sync = ok(), parent_sync = ok();
        if (child >= 0) flush(child, child_sync);
        flush(parent, parent_sync);
        if (r.ok) r = child_sync.ok ? parent_sync : child_sync;
    }
    if (child >= 0) finish(child, r);
    return r;
}

Result directory_tree(Progress &progress, const Request &request) {
    const auto &base = request.destination;
    const auto &name = request.name;
    if (base.empty() || base.front() != '/' || (base.size() > 1 && base.back() == '/') ||
        name.empty() || name.front() == '/') return fail(EINVAL, tr("relative path required", "wymagana ścieżka względna"));
    const auto target = (base == "/" ? "" : base) + "/" + name;
    if (target.size() > path_limit || std::count(target.begin(), target.end(), '/') > depth_limit)
        return fail(ENAMETOOLONG, tr("destination", "cel"));
    if (reserved_trash_path(target) || (!request.trash_root.empty() && inside(target, request.trash_root)))
        return fail(EACCES, tr("reserved Trash location", "lokalizacja zastrzeżona dla kosza"));

    const bool preview = request.levels.empty();
    std::vector<DirectoryLevel> levels;
    for (size_t start = 0;;) {
        auto end = name.find('/', start);
        auto part = name.substr(start, end - start);
        if (!tree_component(part)) return fail(part.size() > component_limit ? ENAMETOOLONG : EINVAL, tr("folder name", "nazwa katalogu"));
        if (preview) levels.push_back({part});
        else {
            size_t i = levels.size();
            if (i >= request.levels.size() || request.levels[i].name != part) return fail(EINVAL, tr("folder plan", "plan katalogów"));
            levels.push_back(request.levels[i]);
        }
        if (end == std::string::npos) break;
        start = end + 1;
    }
    if (!preview && levels.size() != request.levels.size()) return fail(EINVAL, tr("folder plan", "plan katalogów"));

    progress.count = levels.size();
    Result r = ok();
    size_t i = 0;
    for (; i < levels.size(); ++i) {
        progress.item = i + 1;
        progress.phase = Phase::Verifying;
        if (progress.stop || progress.cancelled()) { r = cancelled(); break; }
        int fd;
        file_version_t parent{};
        r = tree_parent(request, levels, i, fd, parent);
        if (r.ok) r = tree_level(progress, fd, parent, levels[i], preview);
        if (fd >= 0) finish(fd, r);
        if (!r.ok || (preview && !levels[i].identity.filesystem)) break;
        levels[i].needs_sync = false;
        // Each directory is its own commit boundary. stop latches cancellation
        // requested while the gate was closed for the preceding mkdir/sync.
        if (progress.gate == Gate::Committed) progress.gate = Gate::Open;
    }
    if (r.ok && !preview) {
        int fd;
        file_version_t leaf{};
        r = tree_parent(request, levels, levels.size(), fd, leaf);
        if (fd >= 0) finish(fd, r);
        if (r.ok) r.created = leaf;
    }

    if (r.ok) r.detail = preview ? tr("Folder hierarchy plan", "Plan hierarchii katalogów") : tr("Destination folder: ", "Katalog docelowy: ") + target;
    else {
        r.report.push_back(r.detail);
        r.report.push_back(tr("Stopped at: ", "Zatrzymano przy: ") + levels[std::min(i, levels.size() - 1)].name);
    }
    r.report.push_back(tr("Base folder: ", "Katalog bazowy: ") + base);
    bool resumable = !preview, missing = false;
    for (const auto &level : levels) {
        if (level.created) {
            r.published = true;
            r.sync_failed |= level.needs_sync;
            if (!level.identity.filesystem) resumable = false;
        } else if (!level.identity.filesystem && !missing && !preview) {
            missing = true;
            if (!r.ok) r.report.push_back(tr("First not created: ", "Pierwszy nieutworzony: ") + level.name);
        }
        Message label = level.created ? (!level.identity.filesystem ? tr("Created, uncertain identity: ", "Utworzono, niepewna tożsamość: ") :
            level.needs_sync ? tr("Created, save unconfirmed: ", "Utworzono, zapis niepotwierdzony: ") : tr("Created: ", "Utworzono: ")) :
            level.identity.filesystem ? tr("Exists: ", "Istnieje: ") : preview && !r.ok ? tr("Unverified: ", "Niezweryfikowany: ") : tr("To create: ", "Do utworzenia: ");
        r.report.push_back(label + level.name);
    }
    r.partial = r.published && !r.ok;
    if ((preview && r.ok) || resumable) r.levels = std::move(levels);
    return r;
}

Result clipboard_document(Progress &p, const Request &req) {
    const auto &path = req.destination;
    if (!req.clipboard_owner || !req.clipboard_bytes || req.clipboard_bytes->empty() ||
        req.clipboard_bytes->size() > (8u << 20) || !req.directory.filesystem ||
        !fits(path) || path.front() != '/' || path.find('\0') != std::string::npos || reserved_trash_path(path))
        return fail(EINVAL, tr("Invalid clipboard document or destination", "Błędny dokument schowka lub cel"));
    const auto &bytes = *req.clipboard_bytes;
    p.phase = Phase::Verifying;
    p.total_entries = 1;
    p.total_bytes = bytes.size();
    if (req.clipboard_png) {
        if (!readable_clipboard_png(bytes, p.stop))
            return p.stop ? cancelled() : fail(EINVAL, tr("Invalid or unsupported PNG", "Błędny lub nieobsługiwany PNG"));
    } else if (!SzpontUI::Utf8::valid(bytes)) {
        return fail(EINVAL, tr("Clipboard is not UTF-8 text", "Schowek nie zawiera tekstu UTF-8"));
    }
    if (p.cancelled()) return cancelled();
    Source parent;
    auto r = pin_parent(path, parent, req.directory);
    if (!r.ok) return r;
    Publication target(path, Naming::Fixed);
    auto replace = req.target_version;
    if (replace.filesystem) {
        struct stat st{};
        if (lstat(path.c_str(), &st)) return fail(errno, tr("inspect destination", "sprawdzanie celu"));
        if (!S_ISREG(st.st_mode)) return fail(EINVAL, tr("Not a regular document", "To nie jest zwykły dokument"));
        r = check(path, replace);
        if (!r.ok) return r;
        Conflict conflict{};
        conflict.incoming = {{req.clipboard_png ? "Clipboard.png" : "Clipboard.txt"}, bytes.size(), time(nullptr)};
        conflict.existing = ConflictComparison::snapshot({path, replace}, st);
        conflict.encoding = req.clipboard_png ? "PNG" : "UTF-8";
        conflict.keep_only = st.st_nlink != 1;
        auto choice = ask_conflict(p, std::move(conflict));
        if (p.stop) return cancelled();
        if (choice == Decision::KeepBoth) {
            target.limit = std::min(component_limit, path_limit - target.prefix.size());
            r = target.alternate(p);
            if (!r.ok) return r;
            replace = {};
        } else if (choice != Decision::Replace || st.st_nlink != 1) {
            r.skipped = true;
            return r;
        }
    }

    unsigned long nonce{};
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("temporary document name", "nazwa dokumentu tymczasowego"));
    auto leaf = ".szp-clip-" + std::to_string(nonce);
    auto tmp = target.prefix + leaf;
    if (!fits(tmp) || tmp == target.path) return fail(ENAMETOOLONG, tr("temporary document", "dokument tymczasowy"));
    int dir = retry([&] { return open(parent.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
    if (dir < 0) return fail(errno, tr("open destination folder", "otwieranie katalogu docelowego"));
    r = check(parent.path, parent.version, dir);
    auto verify = [&](size_t pending) {
        if (int error = check_export_destination(dir, parent.path, target.path, replace.filesystem, pending))
            return fail(error, tr("check destination space and access", "kontrola miejsca i dostępu do celu"));
        if (replace.filesystem) return check(target.path, replace);
        struct stat st{};
        if (!lstat(target.path.c_str(), &st)) return fail(EEXIST, tr("destination appeared", "cel pojawił się"));
        return errno == ENOENT ? ok() : fail(errno, tr("inspect destination", "sprawdzanie celu"));
    };
    if (r.ok) r = verify(bytes.size());
    if (r.ok && p.cancelled()) r = cancelled();
    int fd = -1;
    if (r.ok) {
        fd = retry([&] { return openat(dir, leaf.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600); });
        if (fd < 0) r = fail(errno, tr("create temporary document", "tworzenie dokumentu tymczasowego"));
    }
    if (!r.ok) { finish(dir, r); return r; }
    ++parent.version.changes; // Our exclusive insertion is the only expected mutation.
    Entry entry{};
    auto &staged = entry.source;
    if (retry([&] { return fversion(fd, &staged); })) r = fail(errno, tr("identify temporary document", "rozpoznawanie dokumentu tymczasowego"));
    else if (staged.changes) {
        staged = {};
        r = fail(EAGAIN, tr("temporary document changed", "dokument tymczasowy zmieniony"));
    }
    p.phase = Phase::Copying;
    for (size_t pos = 0; r.ok && pos < bytes.size();) {
        if (p.cancelled()) { r = cancelled(); break; }
        auto count = std::min<size_t>(65536, bytes.size() - pos);
        auto n = retry([&] { return write(fd, bytes.data() + pos, count); });
        if (n <= 0) { r = fail(n ? errno : EIO, tr("write clipboard document", "zapis dokumentu schowka")); break; }
        ++staged.changes;
        pos += n;
        p.bytes = pos;
    }
    p.phase = Phase::Syncing;
    flush(fd, r);
    if (r.ok && fstat(fd, &entry.st)) r = fail(errno, tr("inspect temporary document", "sprawdzanie dokumentu tymczasowego"));
    if (r.ok && (entry.st.st_nlink != 1 || size_t(entry.st.st_size) != bytes.size()))
        r = fail(EAGAIN, tr("temporary document changed", "dokument tymczasowy zmieniony"));
    if (r.ok) r = check(tmp, staged, fd);
    finish(fd, r);
    flush(dir, r);

    bool published = false;
    p.phase = Phase::Verifying;
    if (p.stop) r = cancelled();
    for (int attempt = 0; r.ok && attempt < 8; ++attempt) {
        auto epoch = szpont_tree_epoch();
        if (!epoch) { r = fail(EAGAIN, tr("verify destination namespace", "sprawdzanie przestrzeni nazw celu")); break; }
        Source current;
        r = pin_parent(target.path, current, parent.version);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, tr("destination folder changed", "katalog docelowy zmieniony"));
        if (r.ok) r = verify(0);
        if (!r.ok) break;
        if (!p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        if (!szpont_publish_sibling(tmp.c_str(), target.path.c_str(), &staged,
                                    replace.filesystem ? &replace : nullptr, &parent.version, epoch)) {
            published = true;
            break;
        }
        int error = errno;
        if (error == EAGAIN && attempt < 7 && epoch != szpont_tree_epoch()) continue;
        r = fail(error, tr("publish clipboard document", "publikowanie dokumentu schowka"));
        // A filesystem may report a late flush error after the rename.
        published = !r.conflict && check(target.path, staged).ok && szpont_lversion(tmp.c_str(), &current.version) && errno == ENOENT;
    }
    if (!published) {
        p.phase = Phase::Cleanup;
        if (!staged.filesystem || szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr)) {
            r.cleanup_failed = true;
            r.detail += tr("; check temporary document: ", "; sprawdź dokument tymczasowy: ") + tmp;
        }
        finish(dir, r);
        return r;
    }
    p.phase = Phase::Syncing;
    auto synced = ok();
    flush(dir, synced);
    finish(dir, synced);
    if (r.ok) r = synced;
    r.sync_failed = !r.ok;
    r.published = true;
    r.created = staged;
    r.published_name = target.path.substr(target.prefix.size());
    p.entries = 1;
    // Never adopt the version of a subsequent edit or undo a replacement.
    if (replace.filesystem) p.irreversible = true;
    else p.journal.push_back(std::make_shared<Receipt>(Receipt{target.path, {}, parent.version, {}, Tree{entry}}));
    return r;
}

Result read_archive(Progress &p, ArchiveExtraction &archive, int fd) {
    char block[run_buffer_size];
    size_t end_blocks = 0, headers = 0;
    auto invalid = [] { return fail(EINVAL, tr("Invalid, truncated or unsafe USTAR archive", "Niepoprawne, ucięte lub niebezpieczne archiwum USTAR")); };
    if (archive.length < 1024 || archive.length % 512) return invalid();
    p.total_bytes = archive.length;
    for (size_t offset = 0; offset < archive.length;) {
        auto r = read_block(p, fd, block, 512, offset, false);
        if (!r.ok) return r;
        offset += 512;
        if (!memcmp(block, zeros, 512)) { ++end_blocks; continue; }
        size_t size;
        if (end_blocks || ++headers > 16384 || !archive.header(block, offset, size)) return invalid();
        // Consume the payload as well as the padding. A declared length is
        // never used to allocate memory or seek past a short read.
        while (size) {
            auto bytes = std::min(size, sizeof(block));
            auto padded = (bytes + 511) & ~size_t(511);
            r = read_block(p, fd, block, padded, offset, false);
            if (!r.ok) return r;
            if (memcmp(block + bytes, zeros, padded - bytes)) return invalid();
            offset += padded;
            size -= bytes;
            p.bytes = offset;
        }
        p.total_entries = archive.members.size();
    }
    if (end_blocks < 2 || archive.members.empty()) return invalid();
    for (const auto &[key, m] : archive.members) {
        if (p.cancelled()) return cancelled();
        if (!archive.safe_link(m, false)) return fail(EINVAL, tr("Unsafe archive link: ", "Niebezpieczne dowiązanie: ") + m.path);
    }
    return ok();
}

Result archive_plan(Progress &p, const Request &req, Publication &target, TransferPlan &plan) {
    auto &a = *req.archive;
    auto &tree = plan.tree;
    tree.emplace_back();
    tree.front().st.st_mode = S_IFDIR | 0700;
    tree.front().st.st_atime = tree.front().st.st_mtime = time(nullptr);
    std::map<std::string, size_t> indices{{"", 0}};
    // Create aliases last. No archive symlink can ever be a write ancestor.
    for (bool links : {false, true}) for (const auto &[key, m] : a.members) {
        if (p.cancelled()) return cancelled();
        if (!m.selected || links != !m.link.empty()) continue;
        auto parent = indices.find(m.path.substr(0, m.path.rfind('/') + 1));
        if (parent == indices.end() || !a.safe_link(m, true))
            return fail(EINVAL, tr("Select the parent and link target: ", "Zaznacz katalog nadrzędny i cel dowiązania: ") + m.path);
        auto i = tree.size();
        indices.emplace(key, i);
        auto &e = tree.emplace_back();
        e.suffix = '/' + m.path;
        e.parent = parent->second;
        e.first = e.staged_owner = i;
        e.st.st_mode = m.directory() ? S_IFDIR | 0700 : m.type == '2' ? S_IFLNK | 0777 : S_IFREG | 0600 | (m.mode & 0100);
        e.st.st_atime = e.st.st_mtime = m.offset ? m.modified : tree.front().st.st_mtime;
        e.st.st_nlink = 1;
        e.st.st_size = m.size;
        if (m.type == '2') e.link = m.link;
        if (m.type == '1') {
            e.first = indices.at(m.link + '/');
            auto &owner = tree[e.first];
            ++owner.st.st_nlink;
            e.st = owner.st;
        }
        p.total_bytes += m.size;
    }
    if (tree.size() == 1) return fail(EINVAL, tr("Empty selection", "Puste zaznaczenie"));
    p.total_entries = tree.size();
    auto r = target.prepare(p, tree);
    if (!r.ok) return r;
    struct stat st{};
    if (!lstat(target.path.c_str(), &st)) {
        r = target.next(p, req.source, {}, false);
        if (!r.ok || r.skipped) return r;
    } else if (errno != ENOENT) return fail(errno, target.path);
    plan.steps.push_back({0, tree.size()});
    VolumeBudget budget;
    r = plan_capacity(p, plan, {}, false, false, false, &budget);
    if (r.ok && p.capacity.state == SpaceState::Shortage) r = fail(ENOSPC, target.path);
    return r;
}

Result archive_file(Progress &p, int input, int parent, Entry &e, size_t offset) {
    auto name = e.suffix.substr(e.suffix.rfind('/') + 1);
    int fd = retry([&] { return openat(parent, name.c_str(), O_CREAT | O_EXCL | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600); });
    if (fd < 0) return fail(errno, e.suffix);
    struct stat initial{};
    auto r = ok();
    if (retry([&] { return fversion(fd, &e.staged); }) || fstat(fd, &initial)) r = fail(errno, e.suffix);
    else if (e.staged.changes || initial.st_size || initial.st_nlink != 1) {
        e.staged = {};
        r = fail(EAGAIN, e.suffix);
    }
    char data[run_buffer_size], actual[run_buffer_size];
    for (size_t pos = 0; r.ok && pos < size_t(e.st.st_size);) {
        size_t count = std::min(sizeof(data), size_t(e.st.st_size) - pos);
        r = read_block(p, input, data, count, offset + pos, false);
        for (size_t written = 0; r.ok && written < count;) {
            if (p.cancelled()) { r = cancelled(); break; }
            auto n = retry([&] { return write(fd, data + written, count - written); });
            if (n <= 0) { r = fail(n ? errno : EIO, e.suffix); break; }
            ++e.staged.changes;
            written += n;
            p.bytes += n;
        }
        if (r.ok) r = read_block(p, fd, actual, count, pos, false);
        if (r.ok && memcmp(actual, data, count)) r = fail(EIO, e.suffix);
        pos += count;
    }
    if (r.ok) r = finalize(e, e.suffix, fd, initial.st_mode);
    finish(fd, r);
    return r;
}

Result recover_archive(Progress &p, const Request &req) {
    auto &a = *req.archive;
    if (!a.published.empty()) {
        p.phase = Phase::Syncing;
        auto r = check(a.published, req.target_version);
        if (r.ok) r = sync_folder(req.destination, req.directory);
        r.published = true;
        r.sync_failed = !r.ok;
        return r;
    }
    if (!a.stage) return fail(EINVAL, req.destination);
    Source parent;
    auto r = pin_parent(a.temporary, parent, req.directory);
    if (r.ok) {
        auto &tree = a.stage->tree;
        size_t remaining = tree.size();
        r = erase(p, tree, a.temporary, true, {}, &parent.version, false, &remaining);
        tree.resize(remaining);
        if (r.ok) r = sync_folder(req.destination, req.directory);
        if (r.ok) a.stage.reset();
    }
    r.cleanup_failed = !r.ok;
    return r;
}

Result unpack_archive(Progress &p, Request &req, int input, Publication &target, Source parent) {
    auto &a = *req.archive;
    if (!a.reviewed || a.stage || !a.published.empty()) return fail(EINVAL, req.source);
    auto plan = std::make_shared<TransferPlan>();
    plan->destination_parent = parent;
    auto r = archive_plan(p, req, target, *plan);
    if (!r.ok || r.skipped) return r;
    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, req.destination);
    auto &tmp = a.temporary;
    tmp = target.prefix + ".szp-tar-" + std::to_string(nonce);
    auto &tree = plan->tree;
    if (tmp == target.path || !fits(tmp)) return fail(ENAMETOOLONG, tmp);
    for (auto &e : tree) if (!fits(tmp + e.suffix)) return fail(ENAMETOOLONG, e.suffix);
    p.phase = Phase::Copying;
    size_t ready = 0;
    for (size_t i = 0; r.ok && i < tree.size(); ++i) {
        if (p.cancelled()) { r = cancelled(); break; }
        auto &e = tree[i];
        auto path = tmp + e.suffix;
        auto &folder = i ? tree[e.parent].staged : parent.version;
        auto base = parent_of(path);
        int dir = retry([&] { return open(base.c_str(), tree_flags); });
        if (dir < 0) { r = fail(errno, base); break; }
        r = check(base, folder, dir);
        if (r.ok && !S_ISREG(e.st.st_mode)) r = stage_entry(p, tree, i, {}, tmp, path);
        else if (r.ok && e.first == i) r = archive_file(p, input, dir, e, a.members.at(e.suffix.substr(1) + '/').offset);
        else if (r.ok) {
            auto &owner = tree[e.first];
            auto from = tmp + owner.suffix;
            r = check(from, owner.staged);
            if (r.ok && retry([&] { return link(from.c_str(), path.c_str()); })) r = fail(errno, path);
            if (r.ok) { ++owner.staged.changes; e.staged_owner = e.first; }
        }
        if (tree[e.staged_owner].staged.filesystem) {
            ++folder.changes;
            ready = i + 1;
            if (r.ok) r = check(path, tree[e.staged_owner].staged);
        }
        finish(dir, r);
        p.entries = ready;
    }
    p.phase = Phase::Syncing;
    if (r.ok) r = finalize_directories(p, tree, tmp, 0);
    if (r.ok) r = sync_folder(req.destination, req.directory);
    bool published = false;
    for (int pass = 0; r.ok && pass < 8; ++pass) {
        p.phase = Phase::Verifying;
        auto epoch = szpont_tree_epoch();
        Source current;
        r = pin_parent(target.path, current, req.directory);
        if (r.ok && (!epoch || !same(current.version, parent.version))) r = fail(EAGAIN, req.destination);
        if (r.ok) r = check(req.source, req.version, input);
        if (r.ok) r = check(req.source, req.version);
        if (r.ok) r = validate(p, tree, tmp, true);
        if (!r.ok) break;
        if (!p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        if (!szpont_publish_tree(tmp.c_str(), target.path.c_str(), &tree.front().staged, &parent.version, epoch)) {
            published = true;
            break;
        }
        int error = errno;
        if (error == EAGAIN && pass < 7 && epoch != szpont_tree_epoch()) continue;
        r = fail(error, target.path);
        published = !r.conflict && check(target.path, tree.front().staged).ok &&
                    szpont_lversion(tmp.c_str(), &current.version) && errno == ENOENT;
    }
    if (!published) {
        if (ready) {
            tree.resize(ready);
            a.stage = plan;
            auto cleanup = recover_archive(p, req);
            if (!cleanup.ok) { r.cleanup_failed = true; r.report.push_back(cleanup.detail); }
        }
        return r;
    }
    a.published = target.path;
    p.phase = Phase::Syncing;
    auto synced = sync_folder(req.destination, req.directory);
    if (r.ok) r = synced;
    r.published = true;
    r.sync_failed = !r.ok;
    r.created = tree.front().staged;
    for (auto &e : tree) e.source = tree[e.staged_owner].staged;
    p.journal.push_back(std::make_shared<Receipt>(Receipt{target.path, {}, req.directory, {}, std::move(tree)}));
    return r;
}

Result archive_operation(Progress &p, Request &req) {
    if (!req.archive || !tree_component(req.name) || !req.directory.filesystem) return fail(EINVAL, req.name);
    if (req.operation == Operation::RecoverArchive) return recover_archive(p, req);
    Publication target((req.destination == "/" ? "" : req.destination) + '/' + req.name, Naming::Ask);
    if (!fits(target.path) || reserved_trash_path(target.path)) return fail(EINVAL, target.path);
    Source parent;
    auto r = pin_parent(target.path, parent, req.directory);
    if (!r.ok) return r;
    int fd = retry([&] { return open(req.source.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK); });
    if (fd < 0) return fail(errno, req.source);
    auto &a = *req.archive;
    struct stat st{};
    r = check(req.source, req.version, fd);
    if (r.ok && fstat(fd, &st)) r = fail(errno, req.source);
    if (r.ok && (!S_ISREG(st.st_mode) || st.st_size < 0)) r = fail(EINVAL, req.source);
    if (r.ok && req.operation == Operation::PreviewArchive) {
        a = {};
        a.length = st.st_size;
        r = read_archive(p, a, fd);
        if (r.ok) r = check(req.source, req.version, fd);
        if (r.ok) r = check(req.source, req.version);
        if (r.ok) {
            struct statfs stats{};
            r = sample_volume(parent, stats, a.known);
            a.available = volume_bytes(stats.f_bavail, stats.f_frsize ? stats.f_frsize : stats.f_bsize);
            a.occupied = !lstat(target.path.c_str(), &st);
            if (!a.occupied && errno != ENOENT) r = fail(errno, target.path);
        }
        a.reviewed = r.ok;
    } else if (r.ok) {
        if (size_t(st.st_size) != a.length) r = fail(EAGAIN, req.source);
        else r = unpack_archive(p, req, fd, target, parent);
    }
    finish(fd, r);
    return r;
}

// Keep the mount pinned across
// both samples, including the journal sync (which can itself consume blocks).
struct VolumeSample {
    int fd{-1};
    ~VolumeSample() { if (fd >= 0) close(fd); }

    void pin(const std::string &path, const file_version_t &expected) {
        fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW); });
        if (fd >= 0 && !check(path, expected, fd).ok) {
            close(fd);
            fd = -1;
        }
    }

    void sample(DiskUsage &usage) const {
        struct statvfs stats{};
        usage.known = false;
        if (fd < 0 || retry([&] { return fstatvfs(fd, &stats); })) return;
        size_t unit = stats.f_frsize ? stats.f_frsize : stats.f_bsize;
        if (!unit || !stats.f_blocks || stats.f_bavail > stats.f_blocks || stats.f_blocks > SIZE_MAX / unit) return;
        usage.available = stats.f_bavail * unit;
        usage.total = stats.f_blocks * unit;
        usage.known = true;
    }
};

void find_volume_trashes(DiskUsage &usage, const std::string &path, unsigned long fs, const std::string &home) {
    auto add = [&](const std::string &root) {
        Trash trash{root};
        if (!root.empty() && trash.open(false, fs).ok) usage.trashes.push_back(trash.files);
    };
    add(home);
    std::string volume;
    if (mount_root(path, fs, volume).ok) {
        add(local_root(volume, true));
        add(local_root(volume, false));
    }
}

struct UsageScan {
    Progress &p;
    const Request &req;
    DiskUsage data{};
    Result result = ok();
    dev_t device{};
    // Only multiply linked inodes require persistent state. Once full, omit
    // unknown aliases from allocated bytes rather than risk counting twice.
    std::set<ino_t> links{};
    static constexpr size_t link_limit = 65536;
    std::vector<DiskUsage::Branch> logical_files{}, logical_branches{};

    void issue(const std::string &path, int code) {
        if (++data.errors <= 16) result.report.push_back(encode_path(path) + ": " + error_text(code));
    }

    static void rank(DiskUsage::Ranking &ranking, std::vector<DiskUsage::Branch> &by_size,
                     const DiskUsage::Branch &entry) {
        ++ranking.count;
        // Truncating before changing sort order would lose sparse files.
        auto insert = [&](auto &rows, bool logical) {
            auto larger = [logical](const auto &a, const auto &b) {
                return DiskUsage::Ranking::larger(a, b, logical);
            };
            if (rows.size() == ranking.limit && !larger(entry, rows.back())) return;
            rows.insert(std::lower_bound(rows.begin(), rows.end(), entry, larger), entry);
            if (rows.size() > ranking.limit) rows.pop_back();
        };
        insert(ranking.rows, false);
        insert(by_size, true);
    }

    // Keep the union so changing sort order never drops a marked file.
    static void combine(DiskUsage::Ranking &ranking, std::vector<DiskUsage::Branch> &by_size) {
        std::set<std::string> paths;
        for (auto &row : ranking.rows) paths.insert(row.source.path);
        for (auto &row : by_size)
            if (paths.insert(row.source.path).second) ranking.rows.push_back(std::move(row));
    }

    void visit(int parent, const char *leaf, const std::string &path, const file_version_t &location,
               const file_version_t *expected = nullptr,
               bool top = false) {
        if (p.cancelled()) return;
        if (!fits(path)) return issue(path, ENAMETOOLONG);
        // Capture the approval token before sampling sizes, so a concurrent
        // write cannot pair an old size with an already updated version.
        file_version_t version{};
        if (retry([&] { return szpont_lversion(path.c_str(), &version); })) return issue(path, errno);
        if (version.filesystem != req.directory.filesystem) { ++data.mounts; return; }
        struct stat st{};
        if (retry([&] { return fstatat(parent, leaf, &st, AT_SYMLINK_NOFOLLOW); })) return issue(path, errno);
        if (st.st_dev != device) { ++data.mounts; return; }
        bool folder = S_ISDIR(st.st_mode);
        if (version.inode != st.st_ino || (expected && !same(version, *expected))) return issue(path, EAGAIN);
        const size_t logical = data.logical, allocated = data.allocated, errors = data.errors;
        ++p.total_entries;
        if (st.st_size < 0 || size_t(st.st_size) > SIZE_MAX - logical) issue(path, EOVERFLOW);
        else data.logical += st.st_size;
        bool count = true;
        if (!folder && st.st_nlink > 1) {
            if (links.count(st.st_ino)) { ++data.aliases; count = false; }
            else if (links.size() == link_limit) { issue(path, E2BIG); count = false; }
            else links.insert(st.st_ino);
        }
        if (count) {
            if (st.st_blocks > (SIZE_MAX - allocated) / 512) issue(path, EOVERFLOW);
            else data.allocated += st.st_blocks * 512;
        }
        p.total_bytes = data.allocated;
        // One representative per inode: a move cannot take two aliases, and
        // removing this name alone cannot release a multiply linked file.
        if (S_ISREG(st.st_mode) && count && st.st_size >= 0 && st.st_blocks <= SIZE_MAX / 512)
            rank(data.files, logical_files, {{path, version}, size_t(st.st_size), size_t(st.st_blocks) * 512,
                              0, false, false, location, size_t(st.st_nlink)});
        if (folder) {
            int fd = retry([&] { return openat(parent, leaf, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC); });
            if (fd < 0) issue(path, errno);
            else if (!check(path, version, fd).ok) { close(fd); issue(path, EAGAIN); }
            else walk(fd, path, version, false);
        }
        if (!top || p.cancelled()) return;
        rank(data.largest, logical_branches, {{path, version}, data.logical - logical, data.allocated - allocated,
                            data.errors - errors, folder, false, location});
    }

    void walk(int fd, const std::string &path, const file_version_t &version, bool top) {
        DIR *dir = fdopendir(fd);
        if (!dir) { issue(path, errno); close(fd); return; }
        while (!p.cancelled()) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) issue(path, errno);
                break;
            }
            auto name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            if (!*name || strchr(name, '/')) { issue(path, EIO); break; }
            visit(fd, name, (path == "/" ? "" : path) + "/" + name, version, nullptr, top);
        }
        if (!p.cancelled() && !check(path, version, fd).ok) issue(path, EAGAIN);
        if (closedir(dir)) issue(path, errno);
    }

    Result run() {
        if (req.sources.size() > DiskUsage::selection_limit) return fail(E2BIG, tr("selection", "zaznaczenie"));
        Source root;
        auto r = directories(req.source, root);
        if (!r.ok) return r;
        VolumeSample volume;
        volume.pin(req.source, req.directory);
        if (volume.fd < 0) return fail(EAGAIN, tr("open scan root", "otwarcie katalogu skanowania"));
        struct stat st{};
        if (fstat(volume.fd, &st)) return fail(errno, tr("inspect scan root", "kontrola katalogu skanowania"));
        device = st.st_dev;
        if (req.sources.empty()) {
            int fd = dup(volume.fd);
            if (fd < 0) return fail(errno, tr("scan directory", "skan katalogu"));
            walk(fd, req.source, req.directory, true);
        } else {
            for (auto &source : req.sources) {
                if (p.cancelled()) return cancelled();
                ++p.item;
                if (parent_of(source.path) != req.source) return fail(EINVAL, tr("selection outside scan root", "zaznaczenie poza katalogiem skanowania"));
                visit(volume.fd, source.path.c_str() + source.path.rfind('/') + 1, source.path, req.directory, &source.version, true);
            }
            if (!check(req.source, req.directory, volume.fd).ok) issue(req.source, EAGAIN);
        }
        if (p.cancelled()) return cancelled();
        combine(data.files, logical_files);
        combine(data.largest, logical_branches);
        volume.sample(data);
        find_volume_trashes(data, req.source, req.directory.filesystem, req.trash_root);
        result.partial = data.errors != 0;
        result.usage = std::make_shared<DiskUsage>(std::move(data));
        return std::move(result);
    }
};

Result execute(Progress &progress, Request &request) {
    Result result;
    progress.journal.clear();
    if (request.operation == Operation::Usage) return UsageScan{progress, request}.run();
    if (request.operation == Operation::PreviewArchive || request.operation == Operation::RecoverArchive)
        return archive_operation(progress, request);
    if (request.operation == Operation::FindDuplicates)
        result = DuplicateSearch::Scan(progress, request.trash_root).run(request.sources);
    else if (request.operation == Operation::ExtractArchive) result = archive_operation(progress, request);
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

// Only a missing suffix is relocatable. Never collapse '..' across an alias
// or a missing directory, or guess a replacement from a matching basename.
Result missing_link_path(const std::string &link, const std::string &text, std::string &path) {
    if (text.empty() || text.size() > path_limit) return fail(EINVAL, tr("Invalid link text", "Błędna treść dowiązania"));
    path = text.front() == '/' ? "/" : parent_of(link);
    bool missing = false;
    for (size_t pos = 0; pos < text.size();) {
        auto end = text.find('/', pos);
        auto part = text.substr(pos, end - pos);
        pos = end == text.npos ? text.size() : end + 1;
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            if (missing) return fail(EINVAL, tr("Ambiguous parent traversal", "Niejednoznaczne przejście do rodzica"));
            path = parent_of(path);
            continue;
        }
        path += (path == "/" ? "" : "/") + part;
        if (!fits(path)) return fail(ENAMETOOLONG, tr("Old target", "Stary cel"));
        if (missing) continue;
        struct stat st{};
        if (lstat(path.c_str(), &st)) {
            if (errno != ENOENT) return fail(errno, tr("Inspect old target", "Kontrola starego celu"));
            missing = true;
        } else if (S_ISLNK(st.st_mode)) return fail(ELOOP, tr("Ambiguous or cyclic target", "Cel niejednoznaczny lub cykliczny"));
        else if (end != text.npos && !S_ISDIR(st.st_mode)) return fail(ENOTDIR, tr("Old target", "Stary cel"));
    }
    return missing ? ok() : fail(EAGAIN, tr("Target already exists", "Cel już istnieje"));
}

Result verify_repair_target(const Request &, const std::string &);
struct UndoJournal;
Result replace_link(Progress &, UndoJournal &, const Receipt &, const Request *, unsigned long);

Request link_request(const LinkProposal &item, const std::string &trash) {
    Request req{Operation::RepairLinks, item.link.path, item.target.path, item.link.version, item.parent};
    req.previous_link = item.before;
    req.link_text = item.after;
    req.target_version = item.target.version;
    req.target_parent = item.target_parent;
    req.trash_root = trash;
    return req;
}

constexpr size_t repair_limit = 256;

// Keep each proposal on one logical report row even for unusual filenames.
std::string repair_label(const std::string &path) {
    return std::any_of(path.begin(), path.end(), [](unsigned char c) {
        return c < 32 || c == 127 || c == '%';
    }) ? encode_path(path) : path;
}

struct LinkScan {
    Progress &p;
    const Request &req;
    Result result{ok()};
    std::set<std::pair<dev_t, ino_t>> visited{};
    size_t links{}, skipped{};
    bool limited{};

    bool excluded(const std::string &path) const {
        return reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root));
    }

    void skip(const std::string &path, const Message &reason) {
        if (++skipped <= 512) result.report.push_back(tr("Skipped: ", "Pominięto: ") + repair_label(path) + " · " + repair_label(reason));
    }

    void inspect_link(Source link, file_version_t parent) {
        if (++links > repair_limit) { limited = true; return; }
        const auto &path = link.path;
        Source folder;
        auto r = pin_parent(path, folder, parent);
        if (!r.ok || !parent.filesystem || !check(path, link.version).ok) return skip(path, tr("Link or parent changed", "Dowiązanie lub katalog nadrzędny zmieniony"));
        struct stat st{};
        if (!stat(path.c_str(), &st)) {
            if (!req.sources.empty()) skip(path, tr("Target already exists", "Cel już istnieje"));
            return;
        }
        if (errno != ENOENT) return skip(path, errno == ELOOP ? tr("Cyclic link", "Cykliczne dowiązanie") : error_text(errno));
        char bytes[path_limit + 1];
        auto n = retry([&] { return readlink(path.c_str(), bytes, sizeof(bytes)); });
        if (n <= 0 || size_t(n) > path_limit) return skip(path, tr("Unreadable or oversized link", "Dowiązanie nieczytelne lub zbyt duże"));
        LinkProposal item{link, {}, folder.version, {}, std::string(bytes, n), {}};
        std::string old;
        r = missing_link_path(path, item.before, old);
        if (!r.ok) return skip(path, r.detail);
        if (!inside(old, req.old_prefix) || excluded(old)) return skip(path, tr("Outside old folder: ", "Poza starym katalogiem: ") + old);
        auto suffix = old.substr(req.old_prefix.size());
        auto &target = item.target.path;
        target = req.destination == "/" && !suffix.empty() ? suffix : req.destination + suffix;
        if (target != "/" && !fits(target)) return skip(path, tr("Target too long", "Cel za długi"));
        Source owner;
        r = pin_parent(target, owner);
        if (!r.ok) return skip(path, target + " · " + r.detail);
        item.target_parent = owner.version;
        if (lstat(target.c_str(), &st) || szpont_lversion(target.c_str(), &item.target.version))
            return skip(path, target + " · " + error_text(errno));
        if (S_ISLNK(st.st_mode)) return skip(path, tr("Ambiguous or cyclic destination: ", "Cel niejednoznaczny lub cykliczny: ") + target);
        if ((suffix.empty() || item.before.back() == '/' || (n >= 2 && item.before.substr(n - 2) == "/.")) && !S_ISDIR(st.st_mode))
            return skip(path, tr("Expected a folder: ", "Wymagany katalog: ") + target);
        item.after = item.before.front() == '/' ? target : relative_link(path, target);
        r = verify_repair_target(link_request(item, req.trash_root), {});
        if (!r.ok) return skip(path, target + " · " + r.detail);
        if (!check(path, link.version).ok || !check(folder.path, folder.version).ok)
            return skip(path, tr("Link or folder changed", "Dowiązanie lub katalog zmieniony"));
        result.report.push_back(repair_label(path) + " · " + repair_label(item.before) + " → " +
                                repair_label(item.after) + " [" + repair_label(target) + "]");
        result.repairs.push_back(std::move(item));
    }

    void walk(int fd, const std::string &path) {
        struct stat st{};
        file_version_t parent{};
        if (fstat(fd, &st) || fversion(fd, &parent) || !visited.emplace(st.st_dev, st.st_ino).second) {
            close(fd);
            return skip(path, tr("Unavailable or repeated folder", "Katalog niedostępny lub powtórzony"));
        }
        DIR *dir = fdopendir(fd);
        if (!dir) { close(fd); return skip(path, tr("Cannot read folder", "Nie można odczytać katalogu")); }
        while (!p.stop && !limited) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) skip(path, error_text(errno));
                break;
            }
            auto name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            if (++p.total_entries > 32768) { limited = true; break; }
            Source child{(path == "/" ? path : path + "/") + name};
            if (excluded(child.path)) continue;
            if (!fits(child.path)) { skip(child.path, tr("Path limit", "Limit ścieżki")); continue; }
            if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { skip(child.path, error_text(errno)); continue; }
            if (S_ISDIR(st.st_mode)) {
                int sub = openat(fd, name, O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
                if (sub < 0) skip(child.path, error_text(errno));
                else walk(sub, child.path);
            } else if (S_ISLNK(st.st_mode)) {
                if (szpont_lversion(child.path.c_str(), &child.version)) skip(child.path, error_text(errno));
                else inspect_link(child, parent);
            }
        }
        if (closedir(dir)) skip(path, tr("Folder close failed", "Błąd zamykania katalogu"));
    }

    Result run() {
        std::string checked;
        if (!decode_path(encode_path(req.old_prefix), checked) || excluded(checked) || excluded(req.destination))
            return fail(EINVAL, tr("Invalid folder mapping", "Błędne mapowanie katalogów"));
        Source root;
        auto r = directories(req.destination, root);
        if (!r.ok || !same_object(root.version, req.target_version)) return fail(EAGAIN, tr("New folder changed", "Nowy katalog zmieniony"));
        auto destination_version = root.version;
        result.report.push_back(repair_label(req.old_prefix) + " → " + repair_label(req.destination));
        if (req.sources.empty()) {
            r = directories(req.source, root);
            if (!r.ok || excluded(req.source) || !same_object(root.version, req.version)) return fail(EAGAIN, tr("Scan root changed", "Katalog skanowania zmieniony"));
            int fd = open(root.path.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
            if (fd < 0) return fail(errno, tr("Open scan root", "Otwarcie katalogu skanowania"));
            if (!check(root.path, root.version, fd).ok) { close(fd); return fail(EAGAIN, tr("Scan root changed", "Katalog skanowania zmieniony")); }
            walk(fd, root.path);
        } else {
            if (req.sources.size() != req.source_parents.size()) return fail(EINVAL, tr("Missing link parents", "Brak katalogów dowiązań"));
            for (size_t i = 0; i < req.sources.size() && !p.stop && !limited; ++i) {
                p.item = i + 1;
                auto &link = req.sources[i];
                if (excluded(link.path)) skip(link.path, tr("Protected location", "Lokalizacja chroniona"));
                else inspect_link(link, req.source_parents[i]);
            }
        }
        if (p.stop) return cancelled();
        if (!check(req.destination, destination_version).ok) return fail(EAGAIN, tr("New folder changed during scan", "Nowy katalog zmieniony podczas skanowania"));
        if (limited) result.report.push_back(tr("Incomplete scan: limit of 256 links or 32768 entries reached.", "Niepełny skan: limit 256 dowiązań lub 32768 wpisów."));
        if (skipped > 512) result.report.push_back(tr("Only the first 512 skipped paths are listed.", "Pokazano tylko 512 pierwszych pominiętych ścieżek."));
        result.detail = Message(limited ? tr("Partial preview", "Częściowy podgląd") : tr("Preview", "Podgląd")) + tr(" · ready: ", " · gotowe: ") +
            std::to_string(result.repairs.size()) + tr(" · skipped: ", " · pominięto: ") + std::to_string(skipped);
        return std::move(result);
    }
};

// Each forward publish saves its staged identity in the same locked group.
// Undo consumes only confirmed publications, retaining conflicts for retry.
Result repair_group(Progress &p, UndoJournal &journal, const Request &req, unsigned long id, Receipts *undo) {
    const size_t count = undo ? undo->size() : req.repairs.size();
    if (!count || count > repair_limit) return fail(EINVAL, tr("Invalid repair count", "Błędna liczba napraw"));
    Result result = ok();
    size_t changed = 0;
    std::vector<file_version_t> published_parents;
    for (size_t i = 0; i < count; ++i) {
        if (p.stop) { result.error = ECANCELED; break; }
        p.item = i + 1;
        size_t index = count - i - 1;
        Result step;
        std::string path;
        if (undo) {
            path = (*undo)[index]->published;
            step = replace_link(p, journal, *(*undo)[index], nullptr, 0);
            if (step.published) undo->erase(undo->begin() + index);
        } else {
            auto one = link_request(req.repairs[i], req.trash_root);
            path = one.source;
            // Earlier siblings mutate the same directory. Refresh its counter
            // only after verifying the identity frozen by the preview.
            Source parent;
            step = one.directory.filesystem ? pin_parent(path, parent, one.directory) : fail(EINVAL, tr("Missing link parent", "Brak katalogu dowiązania"));
            if (step.ok) {
                one.directory = parent.version;
                // A moved folder can itself contain links in this batch. Only
                // discount our own stage + rename, never external mutations.
                for (const auto &published : published_parents)
                    if (same_object(published, one.target_version)) one.target_version.changes += 2;
                Receipt receipt;
                receipt.published = path;
                receipt.parent = parent.version;
                receipt.repair = {one.version, one.previous_link, one.link_text};
                step = replace_link(p, journal, receipt, &one, id);
                if (step.published) published_parents.push_back(parent.version);
            }
        }
        if (step.published) ++changed;
        result.report.push_back(repair_label(path) + " · " + step.detail);
        if (!step.ok) result.error = step.error;
        result.cleanup_failed |= step.cleanup_failed;
        result.sync_failed |= step.sync_failed;
        if (step.cleanup_failed || step.sync_failed || step.error == ECANCELED || step.error == ENOSPC) break;
        Gate committed = Gate::Committed;
        p.gate.compare_exchange_strong(committed, Gate::Open);
    }
    result.published = changed != 0;
    result.ok = changed == count && !result.error;
    result.partial = !result.ok && result.published;
    result.detail = Message(result.error == ECANCELED ? tr("Cancelled · ", "Anulowano · ") : "") +
        (undo ? tr("Restored: ", "Przywrócono: ") : tr("Repaired: ", "Naprawiono: ")) + std::to_string(changed) + " / " + std::to_string(count);
    return result;
}

// Only small descriptions cross the worker boundary. Never rebuild a receipt
// by inspecting the current occupant of a path.
struct UndoGroup {
    unsigned long id{}, revision{};
    std::vector<TrashItem> trash;
    Receipts transfers;
    std::vector<PositionHit> hits{}; // Reindexed against the undo receipts.
    time_t recorded{time(nullptr)};

    HistoryEntry describe() const {
        Message label;
        if (!trash.empty()) label = tr("Trash: ", "Kosz: ") + trash.front().target.original;
        else {
            auto &r = *transfers.front();
            label = transfers.back()->published.empty() ? tr("Merge: ", "Scalanie: ") + transfers.back()->original :
                    r.independent.filesystem ? tr("Split: ", "Rozdzielenie: ") + r.published + " ← " + r.original :
                    r.repair.version.filesystem ? (transfers.size() > 1 ? tr("Repair links: ", "Naprawa dowiązań: ") : tr("Repair link: ", "Naprawa dowiązania: ")) + r.published :
                    r.original.empty() ? tr("Copy: ", "Kopiowanie: ") + r.published : tr("Move: ", "Przenoszenie: ") + r.original + " → " + r.published;
        }
        HistoryEntry entry{id, revision, trash.size() + transfers.size(), std::move(label)};
        entry.recorded = recorded;
        if (!hits.empty()) {
            auto project = std::make_shared<PositionProject>();
            project->hits = hits;
            for (const auto &r : transfers)
                project->documents.push_back({{r->published, r->tree.front().source}, r->parent});
            entry.positions = std::move(project);
            entry.label = ".positions0 · " + entry.label;
        }
        return entry;
    }
};

constexpr size_t journal_limit = 8 * 1024 * 1024, group_limit = 32;

// SZU1: length-prefixed strings and LP64 scalar fields, no struct padding,
// pointers or raw stat images. Check the envelope before allocating trees.
unsigned long checksum(const std::string &data) {
    unsigned long value = 14695981039346656037UL;
    for (unsigned char c : data) value = (value ^ c) * 1099511628211UL;
    return value;
}

struct Archive {
    std::string &bytes;
    bool reading;
    size_t pos{4};
    size_t limit{journal_limit};
    bool mutation_intents{true};

    template<class T> bool number(T &value) {
        if (reading) {
            if (bytes.size() - pos < sizeof(T)) return false;
            memcpy(&value, bytes.data() + pos, sizeof(T));
            pos += sizeof(T);
        } else {
            if (bytes.size() + sizeof(T) > limit) return false;
            bytes.append(reinterpret_cast<const char *>(&value), sizeof(T));
        }
        return true;
    }

    bool text(std::string &s, size_t limit = path_limit) {
        size_t n = s.size();
        if (!number(n) || n > limit) return false;
        if (reading) {
            if (n > bytes.size() - pos) return false;
            s.assign(bytes, pos, n);
            pos += n;
        } else bytes += s;
        return s.find('\0') == std::string::npos;
    }

    bool path(std::string &s, bool optional = false) {
        if (!text(s)) return false;
        if (s.empty()) return optional;
        std::string checked;
        return fits(s) && decode_path(encode_path(s), checked);
    }

    bool version(file_version_t &v, bool optional = false) {
        return number(v.filesystem) && number(v.inode) && number(v.generation) && number(v.changes) &&
               (optional || v.filesystem);
    }

    bool trash_item(TrashItem &item) {
        auto &target = item.target;
        if (!path(item.source.path) || !version(item.source.version) || !path(target.original) ||
            !version(target.metadata) || !version(target.ancestor.version) || !version(item.files) || !version(item.info))
            return false;
        if (reading) target.ancestor.path = parent_of(target.original);
        return target.ancestor.path == parent_of(target.original);
    }

    bool tree(Receipt &r, bool plan = false) {
        size_t n = r.tree.size();
        if (!number(n) || n > 65536 || (!n != r.published.empty())) return false;
        for (size_t i = 0; i < n; ++i) {
            if (reading) r.tree.emplace_back();
            auto &e = r.tree[i];
            auto &st = e.st;
            if (!path(e.suffix, !i) || (!i && !e.suffix.empty()) || !text(e.link, 4096) ||
                !number(e.parent) || !number(e.first) || !number(e.staged_owner) ||
                e.parent > i || e.first > i || e.staged_owner > i ||
                !number(st.st_mode) || !number(st.st_nlink) || !number(st.st_size) || st.st_size < 0 ||
                !number(st.st_atim.tv_sec) || !number(st.st_atim.tv_nsec) ||
                !number(st.st_mtim.tv_sec) || !number(st.st_mtim.tv_nsec) ||
                !version(e.source) || !version(e.staged, !r.retained || e.staged_owner != i) || !path(e.merged_suffix, true) ||
                (!S_ISDIR(st.st_mode) && !S_ISREG(st.st_mode) && !S_ISLNK(st.st_mode)) ||
                !fits(r.published + e.suffix)) return false;
            if (plan && !number(st.st_blocks)) return false;
            if (i && (e.parent >= i || !S_ISDIR(r.tree[e.parent].st.st_mode) ||
                e.suffix.substr(0, e.suffix.find_last_of('/')) != r.tree[e.parent].suffix)) return false;
        }
        return true;
    }

    bool positions(std::vector<PositionHit> &hits, size_t documents) {
        size_t n = hits.size();
        // Legacy streams contain triples, or triples with a mandatory encoding.
        // Bound streams also allow automatic encoding and pin each revision.
        constexpr size_t encoded = 1UL << 32, bound = 1UL << 33, numbered = 1UL << 34;
        if (!reading) n |= encoded | bound | numbered;
        if (!number(n)) return false;
        bool versioned = n & encoded;
        bool pinned = n & bound;
        bool ordered = n & numbered;
        if ((pinned && !versioned) || (ordered && !pinned)) return false;
        n &= ~(encoded | bound | numbered);
        if (!documents || documents > n || n > 4096) return false;
        if (reading) hits.resize(n);
        std::vector<bool> referenced(documents);
        size_t previous = 0;
        for (auto &hit : hits) {
            if (!number(hit.document) || hit.document >= documents ||
                !number(hit.line) || !hit.line || hit.line > LONG_MAX ||
                !number(hit.column) || !hit.column || hit.column > LONG_MAX) return false;
            if (versioned) {
                if (!text(hit.encoding, 16) || ((!pinned || !hit.encoding.empty()) &&
                    !SzpontDesktop::DocumentLaunch::position_encoding(hit.encoding))) return false;
            } else if (!hit.encoding.empty()) return false;
            if (pinned && !version(hit.expected)) return false;
            // Older journals kept stream order but not excluded record numbers.
            if (!ordered) hit.ordinal = previous + 1;
            else if (!number(hit.ordinal) || hit.ordinal <= previous || hit.ordinal > 4096) return false;
            previous = hit.ordinal;
            referenced[hit.document] = true;
        }
        return std::find(referenced.begin(), referenced.end(), false) == referenced.end();
    }

    bool group(UndoGroup &g) {
        size_t trash = g.trash.size(), count = g.transfers.size();
        // Outside the legacy count range so old readers reject the extension.
        constexpr size_t positioned = 1UL << 32, dated = 1UL << 33;
        if (!g.hits.empty()) count |= positioned;
        if (!reading && g.recorded >= 0) count |= dated;
        if (!number(g.id) || !g.id || !number(g.revision) || !g.revision || !number(trash) || !number(count)) return false;
        bool project = count & positioned;
        if (count & dated) {
            if (!number(g.recorded) || g.recorded < 0) return false;
        } else if (reading) g.recorded = -1; // Never date legacy receipts at load time.
        count &= ~(positioned | dated);
        if (bool(trash) == bool(count) || trash > 32768 || count > 32768 ||
            (project && !positions(g.hits, count))) return false;
        for (size_t i = 0; i < trash; ++i) {
            if (reading) g.trash.emplace_back();
            if (!trash_item(g.trash[i])) return false;
        }
        // Parents are consumed first (reverse order). After a partial undo a
        // recreated parent is no longer pending: fold its identity into the child.
        std::map<const Receipt *, size_t> indices;
        if (reading) g.transfers.resize(count);
        else for (size_t i = 0; i < count; ++i) indices.emplace(g.transfers[i].get(), i);
        for (size_t i = count; i-- > 0;) {
            if (reading) g.transfers[i] = std::make_shared<Receipt>();
            auto &r = *g.transfers[i];
            // 0/1 are the original transfer flags. Tag 2 carries a standalone
            // link receipt instead of a transfer tree; old readers fail closed.
            size_t container = count, retained = r.empty_container ? 4 : r.independent.filesystem ? 3 : r.repair.version.filesystem ? 2 : r.retained;
            auto parent = r.original_parent;
            if (r.container) {
                if (r.container->recreated.filesystem) parent = r.container->recreated;
                else if (auto it = indices.find(r.container.get()); it != indices.end()) container = it->second;
                else return false;
            }
            if (!path(r.published, true) || !path(r.original, true) || (r.published.empty() && r.original.empty()) ||
                !version(r.parent, r.published.empty()) || !version(parent, r.original.empty()) ||
                !number(r.folder_mode) || (r.folder_mode & ~0777) || !number(retained) || retained > 4 ||
                !number(container) || container <= i || container > count) return false;
            if (i + 1 < count && (retained == 2) != bool(g.transfers.back()->repair.version.filesystem)) return false;
            if (project && (retained || r.published.empty() || container != count)) return false;
            if (retained == 3) {
                r.original_parent = parent;
                return count == 1 && !r.original.empty() && !r.published.empty() && r.original != r.published &&
                       version(r.independent) && version(r.shared) && r.independent.filesystem == r.shared.filesystem &&
                       !same_object(r.independent, r.shared);
            }
            if (retained == 2) {
                auto &link = r.repair;
                if (container != count || r.published.empty() || !r.original.empty() || !version(link.version) ||
                    !text(link.before) || link.before.empty() || !text(link.after) || link.after.empty()) return false;
                continue;
            }
            if (reading) {
                r.empty_container = retained == 4;
                r.retained = retained == 1;
                r.original_parent = parent;
                if (container != count) r.container = g.transfers[container];
            }
            if (container != count && (!r.container->published.empty() || parent_of(r.original) != r.container->original))
                return false;
            if (!tree(r)) return false;
            if (project && (r.tree.size() != 1 || !S_ISREG(r.tree.front().st.st_mode))) return false;
            if (r.empty_container && (!r.original.empty() || r.tree.size() != 1 || !S_ISDIR(r.tree.front().st.st_mode))) return false;
        }
        for (auto &hit : g.hits) {
            const auto &published = g.transfers[hit.document]->tree.front().source;
            if (reading && !hit.expected.filesystem) hit.expected = published;
            if (!same(hit.expected, published)) return false;
        }
        return true;
    }
};

bool archive_transfer(Archive &, TransferLog &);

struct TrashLog {
    Source base{};
    unsigned long id{}, revision{}, cookie{};
    unsigned restoring{};
    std::vector<TrashStep> steps;
    int error{};
    bool archive(Archive &a);
};

// SZU6 stores a direction per row; Skipped is a terminal decision. SZU5
// stored one direction for the queue. Both keep the active copy in the same
// envelope. A promotion can never retire the transfer without its receipt.
using SyncState = Comparison::State;
constexpr size_t comparison_limit = 8192;

bool archive_comparison(Archive &a, Comparison &data, TransferLog &log, const std::string &dir,
                        bool legacy = false) {
    for (auto &root : data.roots)
        if (!a.path(root.path) || !a.version(root.version) || inside(root.path, dir) ||
            reserved_trash_path(root.path)) return false;
    auto &left = data.roots[0], &right = data.roots[1];
    size_t count = data.rows.size();
    unsigned global{};
    if (inside(left.path, right.path) || inside(right.path, left.path) || same_object(left.version, right.version) ||
        (legacy && (!a.number(global) || global > 1)) || !a.number(data.boot_cookie) ||
        !a.number(count) || !count || count > comparison_limit) return false;
    bool linked = false, files = false;
    auto it = data.rows.begin();
    for (size_t i = 0; i < count; ++i) {
        std::string path = a.reading ? "" : it->first;
        if (!a.text(path) || path.empty() || path.front() == '/') return false;
        if (a.reading) {
            auto entry = data.rows.try_emplace(path);
            if (!entry.second) return false;
            it = entry.first;
        }
        auto &row = (it++)->second;
        auto slash = path.rfind('/');
        if (!tree_component(path.substr(slash + 1))) return false;
        Comparison::Row *parent = nullptr;
        if (slash != path.npos) {
            auto found = data.rows.find(path.substr(0, slash));
            if (found == data.rows.end() || found->second.state < SyncState::Existing) return false;
            parent = &found->second;
        }
        if (!a.number(row.state) || row.state > SyncState::Created) return false;
        if (legacy) row.from = global;
        else if (!a.number(row.from) || row.from > 1) return false;
        const unsigned from = row.from, to = 1 - from;
        bool folder = row.state >= SyncState::Existing;
        files |= !folder;
        for (unsigned side = 0; side < 2; ++side) {
            auto full = data.roots[side].path + "/" + path;
            auto &v = row.sides[side].version;
            if (!fits(full) || inside(full, dir) || reserved_trash_path(full) || !a.version(v, side == to) ||
                (v.filesystem && (v.filesystem != data.roots[side].version.filesystem ||
                 (parent && !parent->sides[side].version.filesystem)))) return false;
            if (a.reading) row.sides[side].mode = v.filesystem ? (folder ? S_IFDIR : S_IFREG) : 0;
        }
        auto &target = row.sides[to].version;
        if (folder && bool(target.filesystem) != (row.state != SyncState::Missing && row.state != SyncState::Creating))
            return false;
        if (row.state == SyncState::Done) {
            auto &pub = row.publication;
            if (!a.text(pub.path, component_limit) || !tree_component(pub.path) || !a.version(pub.version) ||
                pub.version.filesystem != data.roots[to].version.filesystem) return false;
        }
        if (row.state != SyncState::Active) continue;
        if (linked || !log.id || log.batch || log.operation != Operation::Copy || log.items.size() != 1) return false;
        linked = true;
        auto &item = log.items.front();
        auto &plan = *item.plan;
        auto expected = [&](unsigned side) { return parent ? parent->sides[side].version : data.roots[side].version; };
        if (item.source.path != data.roots[from].path + "/" + path || item.target != data.roots[to].path + "/" + path ||
            !same(item.source.version, row.sides[from].version) || plan.tree.size() != 1 ||
            !S_ISREG(plan.tree.front().st.st_mode) || !same_object(expected(from), plan.source_parent.version) ||
            !same_object(expected(to), plan.destination_parent.version)) return false;
        if (!plan.steps.empty()) {
            auto &step = plan.steps.front();
            if (step.replace.filesystem && !same(step.replace, target)) return false;
        }
    }
    return files && linked == bool(log.id);
}

Result guard_boot(TransferLog &, bool);
Result comparison_boot(Comparison &data, bool fresh) {
    TransferLog guard;
    auto &item = guard.items.emplace_back();
    item.source.version = item.plan->source_parent.version = data.roots[0].version;
    item.plan->destination_parent.version = data.roots[1].version;
    guard.boot_cookie = data.boot_cookie;
    auto r = guard_boot(guard, fresh);
    if (r.ok) data.boot_cookie = guard.boot_cookie;
    return r;
}

struct UndoJournal {
    std::shared_ptr<Comparison> comparison;
    TrashLog trash;
    TransferLog active{};
    std::string dir, path;
    int fd{-1};
    file_version_t base{}, directory{};
    std::vector<UndoGroup> groups;
    ~UndoJournal() { if (fd >= 0) close(fd); }

    bool decode(std::string &data) {
        unsigned long sum;
        const bool mapped = !data.compare(0, 4, "SZU8");
        const bool has_trash = mapped || !data.compare(0, 4, "SZU4") || !data.compare(0, 4, "SZU7");
        const bool legacy_sync = !data.compare(0, 4, "SZU5");
        const bool syncing = legacy_sync || !data.compare(0, 4, "SZU6");
        const bool latest = syncing || !data.compare(0, 4, "SZU3");
        const bool pending = latest || !data.compare(0, 4, "SZU2");
        if (data.size() < 20 || (!pending && !has_trash && data.compare(0, 4, "SZU1"))) return false;
        memcpy(&sum, data.data() + data.size() - sizeof(sum), sizeof(sum));
        data.resize(data.size() - sizeof(sum));
        if (sum != checksum(data)) return false;
        Archive in{data, true};
        in.mutation_intents = latest || mapped;
        size_t n{};
        if (!in.number(n) || n > group_limit) return false;
        std::set<unsigned long> ids;
        groups.resize(n);
        for (auto &g : groups) if (!in.group(g) || !ids.insert(g.id).second) return false;
        active.owner = this;
        unsigned copying = pending;
        if (syncing && (!in.number(copying) || copying > 1)) return false;
        if (copying && (!archive_transfer(in, active) || ids.count(active.id))) return false;
        if (syncing) {
            comparison = std::make_shared<Comparison>();
            if (!archive_comparison(in, *comparison, active, dir, legacy_sync)) return false;
            comparison->checkpoint = base;
        }
        if (has_trash && !trash.archive(in)) return false;
        return in.pos == data.size();
    }

    Result load(bool allow_trash = false) {
        active.owner = this;
        const char *state = getenv("XDG_STATE_HOME"), *home = getenv("HOME");
        if (state && *state == '/') dir = state;
        else if (home && *home == '/') {
            dir = home;
            while (!dir.empty() && dir.back() == '/') dir.pop_back();
            dir += "/.local/state";
        } else return fail(EINVAL, tr("missing state directory", "brak katalogu stanu"));
        while (!dir.empty() && dir.back() == '/') dir.pop_back();
        dir += "/szponter";
        path = dir + "/undo";
        Source folder;
        auto r = directories(dir, folder, dir, true);
        if (!r.ok) return r;
        directory = folder.version;
        fd = open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return fail(errno, tr("open state directory", "otwarcie katalogu stanu"));
        // The directory survives atomic file replacement. Never wait behind a
        // second window that may itself be waiting for a conflict decision.
        if (flock(fd, LOCK_EX | LOCK_NB)) return fail(errno, tr("undo history busy; retry", "historia cofania zajęta; ponów"));
        r = check(dir, directory, fd);
        if (!r.ok) return r;
        int input = openat(fd, "undo", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (input < 0) return errno == ENOENT ? ok() : fail(errno, tr("open undo history", "otwarcie historii cofania"));
        struct stat st{};
        if (fstat(input, &st) || fversion(input, &base)) r = fail(errno, tr("inspect undo history", "kontrola historii cofania"));
        else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
                 st.st_size < 0 || size_t(st.st_size) > 3 * journal_limit) r = fail(EINVAL, tr("unsafe or oversized undo history", "niebezpieczna lub zbyt duża historia cofania"));
        std::string bytes;
        if (r.ok) bytes.resize(st.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return read(input, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("read undo history", "odczyt historii cofania")); break; }
            pos += n;
        }
        if (r.ok) r = check(path, base, input);
        finish(input, r);
        if (r.ok) r = check(path, base);
        if (r.ok && !decode(bytes)) r = fail(EINVAL, tr("corrupt undo history; file preserved", "historia cofania uszkodzona; zachowano plik"));
        if (r.ok && trash.id && !allow_trash) return fail(EBUSY, tr("Review pending Trash operation first", "Najpierw sprawdź oczekującą operację kosza"));
        if (r.ok && comparison && !allow_trash) return fail(EBUSY, tr("Check sync in history", "Sprawdź synchronizację w historii"));
        return r;
    }

    Result save() {
        // Evict whole oldest operations, never a subset of a receipt tree.
        std::vector<std::string> records;
        size_t size = 4 + sizeof(size_t) + sizeof(unsigned long);
        for (auto it = groups.rbegin(); it != groups.rend(); ++it) {
            std::string record;
            Archive writer{record, false};
            if (!writer.group(*it)) return fail(EFBIG, tr("cannot encode undo history", "nie można zakodować historii cofania"));
            if (size + record.size() > journal_limit) {
                if (records.empty()) return fail(EFBIG, tr("operation too large for undo history", "operacja zbyt duża dla historii cofania"));
                break;
            }
            size += record.size();
            records.push_back(std::move(record));
        }
        groups.erase(groups.begin(), groups.end() - records.size());
        std::string bytes = comparison ? "SZU6" : trash.id ? (trash.base.path.empty() ? "SZU7" : "SZU8") : active.id ? "SZU3" : "SZU1";
        bytes.reserve(size);
        Archive out{bytes, false};
        size_t count = groups.size();
        out.number(count);
        for (auto it = records.rbegin(); it != records.rend(); ++it) bytes += *it;
        if (comparison) {
            unsigned copying = active.id != 0;
            out.limit = 2 * journal_limit;
            if (trash.id || !out.number(copying) || (copying && !archive_transfer(out, active)))
                return fail(EFBIG, tr("Sync transfer", "Transfer synchronizacji"));
            out.limit = 3 * journal_limit;
            if (!archive_comparison(out, *comparison, active, dir)) return fail(EINVAL, tr("Sync plan", "Plan synchronizacji"));
        } else if (trash.id) {
            out.limit = bytes.size() + journal_limit;
            if (active.id || !trash.archive(out)) return fail(EFBIG, tr("cannot encode Trash operation", "nie można zakodować operacji kosza"));
        } else if (active.id) {
            out.limit = bytes.size() + journal_limit;
            if (!archive_transfer(out, active)) return fail(EFBIG, tr("cannot encode active transfer", "nie można zakodować aktywnego transferu"));
        }
        auto sum = checksum(bytes);
        if (!out.number(sum)) return fail(EFBIG, tr("undo history too large", "historia cofania zbyt duża"));
        unsigned long nonce;
        if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("undo staging name", "nazwa tymczasowa cofania"));
        auto name = ".undo-" + std::to_string(nonce);
        auto temp = dir + "/" + name;
        int output = openat(fd, name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
        if (output < 0) return fail(errno, tr("stage undo history", "przygotowanie historii cofania"));
        auto r = ok();
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return write(output, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("write undo history", "zapis historii cofania")); break; }
            pos += n;
        }
        flush(output, r);
        file_version_t staged{};
        if (fversion(output, &staged) && r.ok) r = fail(errno, tr("identify undo history", "identyfikacja historii cofania"));
        finish(output, r);
        for (int pass = 0; r.ok && pass < 8; ++pass) {
            auto epoch = szpont_tree_epoch();
            Source current;
            r = directories(dir, current, dir);
            if (r.ok && !same_object(directory, current.version)) r = fail(EAGAIN, tr("state directory replaced", "katalog stanu podmieniony"));
            if (!r.ok || !szpont_publish_sibling(temp.c_str(), path.c_str(), &staged, base.filesystem ? &base : nullptr,
                                                 &current.version, epoch)) break;
            int error = errno;
            if (pass == 7 || error != EAGAIN || epoch == szpont_tree_epoch()) r = fail(error, tr("publish undo history", "publikacja historii cofania"));
        }
        if (!r.ok) {
            if (staged.filesystem) szpont_publish_file(temp.c_str(), nullptr, 0, &staged, nullptr);
            return r;
        }
        base = staged;
        flush(fd, r);
        return r;
    }
};

// SZU2 extends the SZU1 group list with one in-flight transaction. SZU3
// also records hard-link and directory metadata intents. The same
// directory lock and compare-and-publish cover checkpoints and promotion.
using LogItem = TransferLog::Item;
using LogStep = TransferPlan::Step;
using Cleanup = LogStep::Cleanup;

// Select whole unpublished steps and only their necessary merge ancestors.
// The same projection is checked when decoding the journal: a continuation
// cannot introduce a new source, a previous publication or a skipped name.
bool project_remaining(const TransferPlan &origin, TransferPlan &tail, bool verify) {
    const auto &tree = origin.tree;
    std::vector<bool> keep(tree.size()), ancestor(tree.size());
    for (const auto &s : origin.steps) {
        if (s.folder.filesystem) ancestor[s.index] = true;
        else if (!s.done && !s.skipped) {
            if (!s.published_name.empty() || s.sync_failed || !s.backup.empty()) return false;
            std::fill(keep.begin() + s.index, keep.begin() + s.end, true);
        }
    }
    for (size_t i = tree.size(); i-- > 1;) if (keep[i]) keep[tree[i].parent] = true;
    std::vector<size_t> indices(tree.size());
    size_t n = 0;
    for (size_t i = 0; i < tree.size(); ++i) {
        if (!keep[i]) continue;
        indices[i] = n;
        const auto &e = tree[i];
        if (verify) {
            if (n >= tail.tree.size() || tail.tree[n].suffix != e.suffix ||
                !same(tail.tree[n].source, e.source) || tail.tree[n].parent != indices[e.parent]) return false;
        } else {
            auto &out = tail.tree.emplace_back(e);
            out.parent = indices[e.parent];
            out.first = out.staged_owner = n;
            out.staged = {};
            out.merged_suffix.clear();
        }
        tail.tree[n++].shared_parent = ancestor[i];
    }
    return n > 1 && n == tail.tree.size();
}

// The snapshot is preorder. Project it twice, keeping a directory in both
// projections only when it has descendants on both sides of the selection.
Result select_branches(Progress &p, Request &request, TransferPlan &plan, Result &report) {
    auto &tree = plan.tree;
    if (request.sources.size() != 1 || request.operation != Operation::Copy || tree.size() < 2) {
        request.branch_rows.clear();
        return ok();
    }
    struct Cost {
        size_t bytes{}, count{1}, depth{}, selected_count{};
        bool enabled{}, selected{}, held{}, visible{}, open{};
    };
    std::vector<Cost> costs(tree.size());
    for (size_t i = 0; i < tree.size(); ++i) {
        if (p.stop) return cancelled();
        const auto &e = tree[i];
        auto &c = costs[i];
        const auto &parent = costs[e.parent];
        c.depth = i ? parent.depth + 1 : 0;
        c.visible = !i || (parent.visible && parent.open);
        auto open = request.expanded.find(e.suffix);
        c.open = open == request.expanded.end() ? !i : open->second;
        auto choice = request.included.find(e.suffix);
        c.enabled = choice == request.included.end() ? !i || parent.enabled : choice->second;
        c.bytes = payload(e);
    }
    for (size_t i = tree.size(); i-- > 0;) {
        auto &c = costs[i];
        if (c.count == 1) { c.selected = c.enabled; c.held = !c.enabled; }
        if (c.selected) ++c.selected_count;
        if (!i) break;
        auto &parent = costs[tree[i].parent];
        parent.selected |= c.selected;
        parent.held |= c.held;
        parent.count += c.count;
        parent.selected_count += c.selected_count;
        parent.bytes += c.bytes;
    }
    auto &rows = request.branch_rows;
    std::string focus;
    bool disclosure = false;
    if (request.review_focus < rows.size()) {
        focus = rows[request.review_focus].suffix;
        disclosure = rows[request.review_focus].disclosure;
    }
    rows.clear();
    request.review_focus = 0;
    for (size_t i = 0; i < tree.size(); ++i) {
        const auto &c = costs[i];
        if (!c.visible) continue;
        const auto &path = tree[i].suffix;
        std::string indent(std::min<size_t>(c.depth, 12) * 2, ' ');
        auto label = encode_path(i ? path.substr(path.rfind('/') + 1) : request.sources.front().path);
        auto row = [&](bool expand, bool state, Message text) {
            if (path == focus && disclosure == expand) request.review_focus = rows.size();
            rows.push_back({path, expand, state});
            report.report.push_back(indent + text);
        };
        row(false, c.selected && !c.held, std::string(!c.selected ? "[ ] " : c.held ? "[~] " : "[x] ") + label +
            " · " + std::to_string(c.selected_count) + "/" + std::to_string(c.count) + tr(" entries · ", " wpisów · ") +
            std::to_string(c.bytes) + tr(" B logical", " B logicznie") +
            (S_ISREG(tree[i].st.st_mode) && tree[i].st.st_nlink > 1 ? tr(" · hard link", " · dowiązanie twarde") : ""));
        if (c.count > 1) row(true, c.open, c.open ? tr("  − Collapse", "  − Zwiń") : tr("  + Expand", "  + Rozwiń"));
    }
    if (!costs.front().selected) return fail(EINVAL, tr("Select at least one branch", "Wybierz przynajmniej jedną gałąź"));
    if (!costs.front().held) return ok();
    // Each projection gets local owner indices. On resume, index_copies
    // supplies the verified owner for aliases already published in part one.
    Tree now;
    std::vector<size_t> current(tree.size()), pending(tree.size());
    for (size_t i = 0; i < tree.size(); ++i) {
        auto append = [&](Tree &out, std::vector<size_t> &indices) {
            indices[i] = out.size();
            auto &entry = out.emplace_back(tree[i]);
            entry.parent = indices[entry.parent];
            entry.first = entry.staged_owner = indices[i];
        };
        if (costs[i].selected) {
            append(now, current);
            now.back().shared_parent = costs[i].held;
        }
        if (costs[i].held) append(plan.later, pending);
    }
    plan.subset = true;
    tree.swap(now);
    return ok();
}

// A manifest is a projection, not a recursive copy of its base. Only the
// listed roots own transfer steps. Shared ancestors are created once.
bool below_base(const std::string &path, const std::string &base) {
    return path != base && (base == "/" ? path.size() > 1 && path.front() == '/' : inside(path, base));
}

Result manifest_roots(const ManifestTransfer &m, bool reviewing) {
    for (auto root : {&m.base, &m.destination}) {
        Source now;
        auto r = directories(root->path, now);
        if (!r.ok) return r;
        if (!same_object(now.version, root->version) || (reviewing && root == &m.base && !same(now.version, root->version)))
            return fail(EAGAIN, tr("collection base changed", "baza kolekcji zmieniona"));
    }
    if (reviewing) return check(m.list.path, m.list.version);
    return ok();
}

Result manifest_fence(const TransferLog &log) {
    if (!log.sidecar.path.empty()) {
        Source base;
        auto r = directories(log.restore_base.path, base);
        if (!r.ok) return r;
        if (!same_object(base.version, log.restore_base.version)) return fail(EAGAIN, tr("Restore base replaced", "Podmieniono bazę przywracania"));
        return check(log.sidecar.path, log.sidecar.version);
    }
    if (!log.manifest) return ok();
    auto &m = *log.manifest;
    auto r = manifest_roots(m, false);
    if (!r.ok || !log.current) return r;
    if (!m.hits.empty()) {
        const auto &src = log.current->source;
        auto checked = check(src.path, src.version);
        if (!checked.ok) return checked.error == EAGAIN ? position_conflict(src.path) : checked;
    }
    for (auto path = parent_of(log.current->target); path != m.destination.path; path = parent_of(path)) {
        auto branch = m.folders.find(path);
        file_version_t id{};
        if (branch == m.folders.end() || szpont_lversion(path.c_str(), &id) || !same_object(branch->second, id))
            return fail(EAGAIN, tr("collection branch replaced", "gałąź kolekcji podmieniona"));
    }
    return ok();
}

Result map_manifest(Progress &p, Request &request, const std::set<std::string> &sources) {
    auto &m = *request.manifest;
    m.folders.clear();
    m.targets.clear();
    m.skipped.clear();
    std::map<std::string, std::string> branches;
    std::set<std::string> reserved, used, deferred_branches;
    const auto offset = m.base.path.size() + (m.base.path != "/");
    for (const auto &src : request.sources) {
        p.item = m.targets.size() + 1;
        if (!below_base(src.path, m.base.path) || inside(m.list.path, src.path))
            return fail(EINVAL, tr("source outside base or contains collection list", "źródło poza bazą lub zawiera listę kolekcji"));
        auto start = m.flatten ? src.path.rfind('/') + 1 : offset;
        std::string parent = m.destination.path;
        bool skip = false;
        bool defer = false;
        for (;;) {
            if (p.stop) return cancelled();
            auto slash = src.path.find('/', start);
            const bool folder = slash != std::string::npos;
            auto key = src.path.substr(0, slash);
            auto path = parent + (parent == "/" ? "" : "/") + src.path.substr(start, slash - start);
            if (!fits(path)) return fail(ENAMETOOLONG, tr("collection path", "ścieżka kolekcji"));
            if (reserved_trash_path(path) || (!request.trash_root.empty() && inside(path, request.trash_root)))
                return fail(EACCES, tr("protected collection destination", "chroniony cel kolekcji"));
            auto known = branches.find(key);
            if (known != branches.end()) {
                defer |= deferred_branches.count(key) != 0;
                if (known->second.empty()) skip = true;
                else path = known->second;
            } else if (!skip) {
                struct stat st{};
                bool exists = !retry([&] { return lstat(path.c_str(), &st); });
                if (!exists && errno != ENOENT) return fail(errno, tr("inspect collection path", "kontrola ścieżki kolekcji"));
                file_version_t id{};
                if (reserved.count(path) || (exists && !(folder && S_ISDIR(st.st_mode)))) {
                    Conflict conflict{};
                    conflict.existing.file.path = path;
                    conflict.keep_only = true;
                    if (ask_conflict(p, conflict) != Decision::KeepBoth) skip = true;
                    if (p.stop) return cancelled();
                    // A skipped hit remains selectable on resume. Reserve a
                    // collision-free proposal but do not admit its document.
                    if (skip && !m.hits.empty()) {
                        defer = true;
                        if (folder) deferred_branches.insert(key);
                        skip = false;
                    }
                    if (!skip) {
                        Publication name(path, Naming::Alternate);
                        name.folder = folder;
                        name.limit = std::min(name.limit, path_limit - name.prefix.size());
                        do {
                            auto r = name.alternate(p);
                            if (!r.ok) return r;
                        } while (reserved.count(name.path));
                        path = name.path;
                    }
                } else if (exists) {
                    Source pinned;
                    auto r = directories(path, pinned);
                    if (!r.ok) return r;
                    id = pinned.version;
                }
                if (!skip) {
                    for (auto ancestor = path; ancestor != "/"; ancestor = parent_of(ancestor))
                        if (sources.count(ancestor)) return fail(EINVAL, tr("target overlaps collection source", "cel pokrywa się ze źródłem kolekcji"));
                    reserved.insert(path);
                    if (folder) m.folders.emplace(path, id);
                }
                if (folder) branches.emplace(key, skip ? std::string{} : path);
            }
            if (!folder) {
                if (defer) {
                    request.held.resize(request.sources.size());
                    request.held[m.targets.size()] = true;
                }
                m.targets.emplace(src.path, path);
                m.skipped.push_back(skip);
                if (!skip) for (; parent != m.destination.path; parent = parent_of(parent)) used.insert(parent);
                break;
            }
            parent = path;
            start = slash + 1;
        }
    }
    for (auto it = m.folders.begin(); it != m.folders.end();) {
        if (!used.count(it->first)) it = m.folders.erase(it);
        else ++it;
    }
    return ok();
}

Source manifest_parent(const ManifestTransfer &m, const std::string &target) {
    for (auto path = parent_of(target); path != m.destination.path; path = parent_of(path)) {
        auto it = m.folders.find(path);
        if (it == m.folders.end()) return {};
        if (it->second.filesystem) return {path, it->second};
    }
    return m.destination;
}

// Checkpoint an empty sibling before publishing it. A restart can then
// distinguish our own directory from an unrelated arrival at the same name.
template<class Save>
Result publish_planned_folder(Progress &p, const ManifestTransfer &roots, const std::string &path,
                              const Source &parent, file_version_t &version, Source &temp,
                              std::string &publishing, Save save) {
    if (publishing.empty()) {
        unsigned long nonce{};
        if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("collection staging name", "tymczasowa nazwa kolekcji"));
        DirectoryLevel level{".sz-dir-" + std::to_string(nonce)};
        auto name = parent.path + (parent.path == "/" ? "" : "/") + level.name;
        if (!fits(name) || name == path) return fail(ENAMETOOLONG, tr("collection staging name", "tymczasowa nazwa kolekcji"));
        Request root{Operation::DirectoryTree, {}, parent.path, {}, parent.version};
        int fd = -1;
        file_version_t before{};
        auto r = tree_parent(root, {}, 0, fd, before);
        p.gate = Gate::Open;
        if (r.ok) r = tree_level(p, fd, before, level, false);
        if (fd >= 0) finish(fd, r);
        if (!r.ok) return r;
        temp = {name, level.identity};
        publishing = path;
        r = save();
        if (!r.ok) return r;
    }
    if (publishing != path || parent_of(temp.path) != parent.path) return fail(EAGAIN, tr("collection intent changed", "plan kolekcji zmieniony"));
    for (int pass = 0;; ++pass) {
        auto epoch = szpont_tree_epoch();
        auto r = manifest_roots(roots, false);
        Source current;
        if (r.ok) r = pin_parent(path, current, parent.version);
        if (!r.ok) return r;
        file_version_t id{};
        if (szpont_lversion(temp.path.c_str(), &id)) {
            if (errno == ENOENT && check(path, temp.version).ok) break;
            return fail(EAGAIN, tr("collection staging folder changed", "tymczasowy katalog kolekcji zmieniony"));
        }
        if (!same(id, temp.version)) return fail(EAGAIN, tr("collection staging folder replaced", "tymczasowy katalog kolekcji podmieniony"));
        if (!epoch) return fail(EAGAIN, tr("collection publication fence", "bariera publikacji kolekcji"));
        if (p.stop || !p.commit()) return cancelled();
        if (!szpont_publish_tree(temp.path.c_str(), path.c_str(), &id, &current.version, epoch)) break;
        int error = errno;
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) return fail(error, tr("publish collection folder", "publikacja katalogu kolekcji"));
    }
    auto r = sync_folder(parent.path, parent.version);
    if (r.ok) r = check(path, temp.version);
    if (!r.ok) return r;
    version = temp.version;
    temp = {};
    publishing.clear();
    return ok();
}

Result publish_manifest_folder(Progress &p, TransferLog &log, const std::string &path,
                               const Source &parent, file_version_t &version) {
    auto &m = *log.manifest;
    auto r = publish_planned_folder(p, m, path, parent, version, m.staging, m.publishing, [&] { return checkpoint(log); });
    if (!r.ok) return r;
    return checkpoint(log);
}

Result abandon_manifest_folder(TransferLog &log) {
    auto &m = *log.manifest;
    if (m.publishing.empty()) return ok();
    const auto &temp = m.staging;
    auto parent = manifest_parent(m, m.publishing);
    auto epoch = szpont_tree_epoch();
    Source current;
    auto r = pin_parent(temp.path, current, parent.version);
    if (!r.ok) return r;
    file_version_t id{};
    if (szpont_lversion(temp.path.c_str(), &id)) {
        if (errno != ENOENT) return fail(errno, tr("inspect staged collection folder", "kontrola tymczasowego katalogu kolekcji"));
    } else if (!epoch || !same(id, temp.version) ||
               szpont_publish_tree(temp.path.c_str(), nullptr, &id, &current.version, epoch)) {
        return fail(EAGAIN, tr("cannot retire staged collection folder", "nie można usunąć tymczasowego katalogu kolekcji"));
    }
    return sync_folder(parent.path, parent.version);
}

// Preview uses the nearest existing ancestor for statvfs/access. Once the
// intent is durable, bind each plan to its actual parent before staging.
Result manifest_folders(Progress &p, TransferLog &log, bool create, Result *preview = nullptr) {
    auto &m = *log.manifest;
    auto r = manifest_roots(m, !create);
    if (!r.ok) return r;
    for (auto &[path, v] : m.folders) {
        if (p.stop) return cancelled();
        if (v.filesystem) {
            Source current;
            r = directories(path, current);
            if (!r.ok) return r;
            if (!same_object(current.version, v)) return fail(EAGAIN, tr("collection branch replaced", "gałąź kolekcji podmieniona"));
        } else if (!create) {
            if (!fits(path.substr(0, path.rfind('/') + 1) + ".sz-dir-18446744073709551615"))
                return fail(ENAMETOOLONG, tr("collection staging name", "tymczasowa nazwa kolekcji"));
            struct stat st{};
            if (!lstat(path.c_str(), &st) || errno != ENOENT) return fail(EAGAIN, tr("collection branch appeared", "pojawiła się gałąź kolekcji"));
            if (preview) preview->report.push_back(tr("Create folder: ", "Utwórz katalog: ") + encode_path(path));
        } else {
            auto parent = manifest_parent(m, path);
            if (parent.path != parent_of(path)) return fail(EINVAL, tr("missing collection parent", "brak katalogu nadrzędnego kolekcji"));
            r = publish_manifest_folder(p, log, path, parent, v);
            if (!r.ok) return r;
        }
    }
    if (create) for (auto &item : log.items) {
        if (item.skipped) continue;
        auto parent = manifest_parent(m, item.target);
        if (parent.path != parent_of(item.target)) return fail(EINVAL, tr("invalid collection parent", "błędny katalog nadrzędny kolekcji"));
        item.plan->destination_parent = parent;
    }
    return ok();
}

// An intent with an exact final name but no publication acknowledgement
// straddles rename. Only reconciliation may classify that outcome.
enum class PublicationState : unsigned { Before, Ambiguous, NeedsSync, Confirmed, Skipped };

PublicationState publication_state(const LogStep &s) {
    if (s.skipped) return PublicationState::Skipped;
    if (s.sync_failed) return PublicationState::NeedsSync;
    if (s.done) return PublicationState::Confirmed;
    return s.published_name.empty() ? PublicationState::Before : PublicationState::Ambiguous;
}

std::string branch_path(const LogItem &item, const LogStep &step) {
    auto path = item.target + item.plan->tree[step.index].suffix;
    if (!step.published_name.empty()) path.replace(path.find_last_of('/') + 1, std::string::npos, step.published_name);
    return path;
}

void index_copies(TransferLog &log, LogItem &item, const LogStep &s) {
    if ((log.operation == Operation::Move && !item.plan->subset && !item.plan->continuation) ||
        item.skipped || !s.done || s.temporary.empty()) return;
    auto &tree = item.plan->tree;
    const auto root = branch_path(item, s);
    for (size_t i = s.index; i < s.end; ++i) {
        auto &e = tree[i];
        if (!S_ISREG(e.st.st_mode) || e.st.st_nlink < 2 || same_object(e.source, e.staged)) continue;
        auto &copies = log.copies[{e.staged.filesystem, version_key(e.source)}];
        copies.push_back({&e, root + e.suffix.substr(tree[s.index].suffix.size())});
    }
}

bool archive_transfer(Archive &a, TransferLog &log) {
    // Tag 2 is a single exclusive project copy. Older readers reject it
    // rather than offering merge or replacement on recovery.
    // Tag 3 is an ordered pair of disjoint projections of one source.
    // The only repeated names are the shared ancestor directories.
    // Tag 4 keeps the original manifest intact and appends a linked projection.
    // Tag 5 pins a collection's two roots and its shared destination tree.
    // Tag 6 adds an ordered hit stream to tag 5, indexed by log item.
    size_t count = log.items.size(), batch = log.manifest ? (log.manifest->hits.empty() ? 5 : 6) : log.split ? 4 : log.project ? 2 : count && log.items.front().plan->subset ? 3 : log.batch;
    unsigned op = static_cast<unsigned>(log.operation);
    if (!a.number(log.id) || !log.id || !a.number(log.revision) || !log.revision || !a.number(op) ||
        op > static_cast<unsigned>(Operation::Move) || !a.number(batch) || batch > 6 ||
        !a.number(count) || !count || count > 32768 || ((batch == 0 || batch == 2) && count != 1) ||
        (batch == 3 && (count != 2 || !a.mutation_intents || op == unsigned(Operation::Duplicate)))) return false;
    log.operation = static_cast<Operation>(op);
    if (batch == 4 && (!a.mutation_intents || op == unsigned(Operation::Duplicate) ||
        !a.number(log.split) || !log.split || log.split >= count)) return false;
    log.batch = batch == 1 || batch >= 3;
    log.project = batch == 2;
    if (batch >= 5) {
        if (!a.mutation_intents || op == unsigned(Operation::Duplicate)) return false;
        if (a.reading) log.manifest = std::make_shared<ManifestTransfer>();
        auto &m = *log.manifest;
        if (batch == 6 && !a.positions(m.hits, count)) return false;
        for (auto root : {&m.base, &m.destination}) {
            if (!a.text(root->path) || !a.version(root->version)) return false;
            std::string checked;
            if (root->path != "/" && !decode_path(encode_path(root->path), checked)) return false;
        }
        size_t dirs = m.folders.size();
        if (!a.number(dirs) || dirs > 32768) return false;
        auto it = m.folders.begin();
        for (size_t i = 0; i < dirs; ++i) {
            std::string path;
            file_version_t version{};
            if (!a.reading) { path = it->first; version = it->second; ++it; }
            if (!a.path(path) || !below_base(path, m.destination.path) || reserved_trash_path(path) ||
                !a.version(version, true) || (parent_of(path) != m.destination.path && !m.folders.count(parent_of(path)))) return false;
            if (a.reading && !m.folders.emplace(path, version).second) return false;
        }
        if (!a.path(m.publishing, true)) return false;
        if (!m.publishing.empty() && (!m.folders.count(m.publishing) || m.folders.at(m.publishing).filesystem ||
            !a.path(m.staging.path) || !a.version(m.staging.version) || parent_of(m.staging.path) != parent_of(m.publishing) ||
            m.staging.path == m.publishing || m.staging.path.compare(m.staging.path.rfind('/') + 1, 8, ".sz-dir-"))) return false;
    }
    std::set<std::string> sources;
    for (size_t n = 0; n < count; ++n) {
        if (a.reading) log.items.emplace_back();
        auto &item = log.items[n];
        auto &p = *item.plan;
        p.subset = batch == 3 && !n;
        p.continuation = batch == 3 && n;
        p.split_origin = batch == 4 && n + 1 == log.split;
        p.split_tail = batch == 4 && n + 1 == count;
        // Bit 2: deferred before a complete snapshot. Older readers reject
        // this record rather than interpreting an empty tree as completed.
        unsigned flags = item.skipped | (item.removing << 1) | (p.tree.empty() ? 4 : 0);
        if (!a.path(item.source.path) || !a.version(item.source.version, true) ||
            !a.path(item.target) || !a.version(p.source_parent.version, true) || !a.version(p.destination_parent.version) ||
            !a.number(flags) || flags > 4 || !a.number(item.remaining)) return false;
        item.skipped = flags & 1;
        if (p.split_tail ? item.source.path != log.items[log.split - 1].source.path :
            p.continuation ? item.source.path != log.items.front().source.path : !sources.insert(item.source.path).second)
            return false;
        item.removing = flags & 2;
        p.source_parent.path = parent_of(item.source.path);
        p.destination_parent.path = parent_of(item.target);
        if (log.manifest) {
            auto &m = *log.manifest;
            if (!below_base(item.source.path, m.base.path) || !below_base(item.target, m.destination.path) ||
                reserved_trash_path(item.target) || flags == 4 || (!item.skipped &&
                p.destination_parent.path != m.destination.path && !m.folders.count(p.destination_parent.path))) return false;
            if (a.reading) {
                m.targets.emplace(item.source.path, item.target);
                if (!item.skipped) p.destination_parent = manifest_parent(m, item.target);
            }
        }
        if (flags == 4) {
            if (batch == 3 || p.split_origin || p.split_tail) return false;
            if (!log.batch || !a.mutation_intents || item.remaining || !p.steps.empty() ||
                (!item.source.version.filesystem && log.operation != Operation::Copy) ||
                !a.number(p.deferred) || (!access_failure(p.deferred) && p.deferred != EAGAIN)) return false;
            continue;
        }
        if (!item.source.version.filesystem || !p.source_parent.version.filesystem) return false;
        Receipt snapshot;
        snapshot.published = item.source.path;
        snapshot.tree.swap(p.tree);
        bool valid = a.tree(snapshot, true);
        snapshot.tree.swap(p.tree);
        if (!valid || p.tree.empty() || !same(p.tree.front().source, item.source.version) ||
            item.remaining > p.tree.size()) return false;
        if (batch == 6 && (p.tree.size() != 1 || !S_ISREG(p.tree.front().st.st_mode) ||
            !a.number(p.deferred) || (p.deferred && p.deferred != ENOSPC))) return false;
        size_t steps = p.steps.size(), next = 0;
        if (!a.number(steps) || steps > p.tree.size()) return false;
        std::vector<size_t> ends(p.tree.size());
        for (size_t i = p.tree.size(); i-- > 0;) {
            ends[i] = std::max(ends[i], i + 1);
            auto parent = p.tree[i].parent;
            ends[parent] = std::max(ends[parent], ends[i]);
        }
        std::set<std::string> names;
        std::vector<size_t> ancestors{0};
        for (size_t i = 1; i < p.tree.size(); ++i) {
            const auto &e = p.tree[i];
            while (!ancestors.empty() && ancestors.back() != e.parent) ancestors.pop_back();
            if (ancestors.empty() || !names.insert(e.suffix).second ||
                e.source.filesystem != item.source.version.filesystem) return false;
            if (S_ISDIR(e.st.st_mode)) ancestors.push_back(i);
        }
        for (size_t i = 0; i < steps; ++i) {
            if (a.reading) p.steps.emplace_back();
            auto &s = p.steps[i];
            unsigned naming = static_cast<unsigned>(s.naming);
            auto state = publication_state(s);
            if (!a.number(s.index) || s.index != next || next >= p.tree.size() || !a.number(s.end) ||
                s.end != ends[next] || !a.version(s.folder, true) || !a.version(s.replace, true) ||
                !a.number(naming) || naming > static_cast<unsigned>(Naming::Alternate) || !a.number(state) ||
                state > PublicationState::Skipped ||
                !a.number(s.reclaim_sectors) || !a.number(s.target_links) || !a.text(s.published_name, component_limit) ||
                s.published_name.find('/') != std::string::npos || !a.path(s.temporary, true) || !a.number(s.ready) ||
                s.ready > s.end - s.index || (s.ready && s.temporary.empty()) ||
                !a.number(s.finalized) || s.finalized > s.ready || (s.finalized && s.ready != s.end - s.index) ||
                !a.path(s.scratch, true)) return false;
            s.naming = static_cast<Naming>(naming);
            s.skipped = state == PublicationState::Skipped;
            s.done = state == PublicationState::Confirmed;
            s.sync_failed = state == PublicationState::NeedsSync;
            // High bits distinguish local merge intents from legacy review
            // flags. Older readers reject them rather than replaying a move.
            unsigned review = s.review_target | (!s.backup.empty() << 1) | (s.protected_target << 2) |
                              (static_cast<unsigned>(s.cleanup) << 3);
            if (a.mutation_intents && (!a.number(s.mutation) || !a.number(s.alias_owner) ||
                !a.number(s.initial_mode) || !a.number(review) || review > 31)) return false;
            s.review_target = review & 1;
            s.protected_target = review & 4;
            s.cleanup = static_cast<Cleanup>(review >> 3);
            const bool local = p.local_merge(log.operation == Operation::Move);
            if ((!local && review > 1) || (s.protected_target && !(review & 2)) ||
                (s.cleanup != Cleanup::Pending && !s.folder.filesystem)) return false;
            if (local && (p.source_parent.version.filesystem != item.source.version.filesystem ||
                !s.temporary.empty() || (s.folder.filesystem && s.folder.filesystem != item.source.version.filesystem) ||
                (s.replace.filesystem && (!next || s.replace.filesystem != item.source.version.filesystem ||
                 !S_ISREG(p.tree[next].st.st_mode) || (!s.published_name.empty() && !s.protected_target))))) return false;
            if (review & 2) {
                if (!s.replace.filesystem || s.skipped || !a.path(s.backup) ||
                    parent_of(s.backup) != parent_of(branch_path(item, s)) ||
                    s.backup.find(parent_of(branch_path(item, s)) + "/.szponter-undo-") != 0 ||
                    s.backup == branch_path(item, s)) return false;
            }
            if (s.mutation) {
                if (s.mutation <= next || s.mutation > s.end || s.temporary.empty() || !s.scratch.empty() ||
                    state != PublicationState::Before) return false;
                const auto &entry = p.tree[s.mutation - 1];
                if (s.alias_owner) {
                    // A self-owner denotes a link from an earlier confirmed
                    // branch. Its pre-link version is stored in the entry.
                    if (s.alias_owner == s.mutation && ((log.operation == Operation::Move && batch != 3) || !entry.staged.filesystem ||
                        same_object(entry.staged, entry.source) || entry.st.st_nlink < 2)) return false;
                    if (s.mutation != next + s.ready + 1 || s.alias_owner <= next || s.alias_owner > s.mutation ||
                        !S_ISREG(entry.st.st_mode) || !same(entry.source, p.tree[s.alias_owner - 1].source)) return false;
                } else if (s.ready != s.end - next || !S_ISDIR(entry.st.st_mode) || !S_ISDIR(s.initial_mode) ||
                           s.mutation > s.end - s.finalized) return false;
            } else if (s.alias_owner || s.initial_mode) return false;
            if (!s.scratch.empty() && (!s.ready || s.ready == s.end - s.index ||
                parent_of(s.scratch) != parent_of(s.temporary) || !p.tree[next + s.ready].staged.filesystem)) return false;
            if (publication_state(s) != state || s.published_name == "." || s.published_name == ".." ||
                ((s.done || s.sync_failed) && s.published_name.empty()) || (s.folder.filesystem && !S_ISDIR(p.tree[next].st.st_mode)) ||
                (!s.temporary.empty() && parent_of(s.temporary) != parent_of(branch_path(item, s))) ||
                (!s.published_name.empty() && (!fits(branch_path(item, s)) || !p.tree[next].staged.filesystem))) return false;
            for (size_t j = 0; j < s.ready; ++j) {
                const auto &e = p.tree[next + j];
                if (e.staged_owner < next || !e.staged.filesystem ||
                    !same(e.staged, p.tree[e.staged_owner].staged) || !same(e.source, p.tree[e.staged_owner].source)) return false;
            }
            if (!s.published_name.empty()) {
                if (s.folder.filesystem || (s.temporary.empty() ? log.operation != Operation::Move ||
                    (!local && (next || s.replace.filesystem)) : s.ready != s.end - next)) return false;
                const auto path = branch_path(item, s);
                for (size_t j = next; j < s.end; ++j) {
                    const auto &e = p.tree[j];
                    if (local && !same(renamed_version(e, j == next), e.staged)) return false;
                    if (path + e.suffix.substr(p.tree[next].suffix.size()) !=
                        (next ? item.target : path) + e.destination_suffix()) return false;
                }
            }
            next = s.folder.filesystem ? next + 1 : s.end;
        }
        if (steps && next != p.tree.size()) return false;
        if (log.project && (log.operation != Operation::Copy || steps != 1 || flags ||
            p.steps.front().naming != Naming::Fixed || p.steps.front().replace.filesystem ||
            p.steps.front().folder.filesystem || p.steps.front().skipped || branch_path(item, p.steps.front()) != item.target ||
            !S_ISDIR(p.tree.front().st.st_mode) || inside(item.target, item.source.path) ||
            item.source.version.filesystem != p.source_parent.version.filesystem ||
            std::any_of(p.tree.begin(), p.tree.end(), [](const Entry &e) {
                return S_ISLNK(e.st.st_mode) || (S_ISREG(e.st.st_mode) && e.st.st_nlink != 1) || (e.st.st_mode & 0022);
            }))) return false;
        if (item.removing && (log.operation != Operation::Move || !steps || item.skipped || p.split_tail ||
            (!p.split_origin &&
            std::any_of(p.steps.begin(), p.steps.end(), [](const auto &s) {
                return s.skipped || (!s.folder.filesystem && !s.done);
            })))) return false;
    }
    if (batch == 6) for (auto &hit : log.manifest->hits) {
        const auto &approved = log.items[hit.document].source.version;
        // Upgrade old journals from their immutable snapshot, never from disk.
        if (a.reading && !hit.expected.filesystem) hit.expected = approved;
        if (!same(hit.expected, approved)) return false;
    }
    if (batch == 4) {
        auto &old = log.items[log.split - 1];
        auto &tail = log.items.back();
        if (old.skipped || old.plan->steps.empty() || !old.plan->steps.front().folder.filesystem ||
            tail.plan->steps.empty() || !same_object(old.plan->source_parent.version, tail.plan->source_parent.version) ||
            inside(old.target, tail.target) || inside(tail.target, old.target) || inside(tail.target, old.source.path) ||
            !project_remaining(*old.plan, *tail.plan, true) ||
            std::any_of(tail.plan->steps.begin(), tail.plan->steps.end(), [](const auto &s) {
                return s.replace.filesystem || (!s.published_name.empty() && s.temporary.empty());
            })) return false;
        if (old.removing && (tail.skipped || tail.plan->unfinished() ||
            std::any_of(old.plan->steps.begin(), old.plan->steps.end(), [](const auto &s) { return s.skipped; }) ||
            std::any_of(tail.plan->steps.begin(), tail.plan->steps.end(), [](const auto &s) { return s.skipped; }))) return false;
    }
    if (batch == 3) {
        auto &first = log.items.front();
        auto &second = log.items.back();
        if (first.target != second.target || !same_object(first.source.version, second.source.version) ||
            !same_object(first.plan->destination_parent.version, second.plan->destination_parent.version) ||
            first.plan->steps.empty() || first.plan->tree.size() < 2 || second.plan->tree.size() < 2) return false;
        std::map<std::string, Entry *> shared;
        for (auto &e : first.plan->tree) shared.emplace(e.suffix, &e);
        for (const auto &e : second.plan->tree) {
            auto it = shared.find(e.suffix);
            if (it == shared.end()) continue;
            if (!S_ISDIR(e.st.st_mode) || !same_object(e.source, it->second->source)) return false;
            it->second->shared_parent = true;
        }
        for (const auto &s : first.plan->steps) if (first.plan->tree[s.index].shared_parent &&
            (s.skipped || s.naming == Naming::Alternate || (!s.published_name.empty() &&
             branch_path(first, s) != first.target + first.plan->tree[s.index].suffix))) return false;
        if (second.plan->tree.front().staged.filesystem &&
            (first.plan->unfinished() || !first.plan->has_publications() ||
             (log.operation == Operation::Move && (!first.removing || first.remaining)))) return false;
    }
    return !a.mutation_intents || a.number(log.boot_cookie);
}

// Ext2 version keys incorporate the volume UUID. Ramfs/tmpfs mount numbers
// and generations can repeat after boot. Bind such plans to a private token
// on the kernel's volatile /tmp, shared by all windows of this account.
Result guard_boot(TransferLog &log, bool creating) {
    for (const auto &item : log.items) {
        if (log.operation == Operation::Move && persistent_volume(item.source.version) &&
            !persistent_volume(item.plan->destination_parent.version))
            return fail(EXDEV, tr("volatile destination; use Copy to retain the original", "cel nietrwały; użyj Kopiuj, aby zachować oryginał"));
    }
    if ((!log.manifest || (persistent_volume(log.manifest->base.version) &&
         persistent_volume(log.manifest->destination.version))) &&
        std::all_of(log.items.begin(), log.items.end(), [](const auto &item) {
        return (!item.source.version.filesystem || persistent_volume(item.source.version)) &&
               (!item.plan->source_parent.version.filesystem || persistent_volume(item.plan->source_parent.version)) &&
               persistent_volume(item.plan->destination_parent.version);
    })) return ok();
    if (!creating && !log.boot_cookie) return fail(EAGAIN, tr("unconfirmed volatile volume", "niepotwierdzony wolumin nietrwały"));
    const auto path = "/tmp/.szponter-boot-" + std::to_string(geteuid());
    const int flags = O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    int fd = open(path.c_str(), flags | O_RDONLY);
    bool fresh = false;
    if (fd < 0 && errno == ENOENT && creating) {
        fd = open(path.c_str(), flags | O_WRONLY | O_CREAT | O_EXCL, 0600);
        fresh = fd >= 0;
    }
    if (fd < 0) return fail(errno, tr("volatile volume session unavailable", "sesja woluminu nietrwałego niedostępna"));
    auto r = ok();
    struct stat st{};
    struct statfs fs{};
    unsigned long cookie{};
    if (fstat(fd, &st) || fstatfs(fd, &fs)) r = fail(errno, tr("inspect volatile session", "kontrola sesji nietrwałej"));
    else if (fs.f_type != tmpfs_magic || !S_ISREG(st.st_mode) || st.st_uid != geteuid() ||
             st.st_nlink != 1 || (st.st_mode & 0077)) r = fail(EACCES, tr("unsafe volatile session", "niebezpieczna sesja nietrwała"));
    else if (fresh) {
        if (getentropy(&cookie, sizeof(cookie)) || !cookie ||
            retry([&] { return write(fd, &cookie, sizeof(cookie)); }) != sizeof(cookie))
            r = fail(EIO, tr("create volatile session", "tworzenie sesji nietrwałej"));
    } else if (st.st_size != sizeof(cookie) || retry([&] { return read(fd, &cookie, sizeof(cookie)); }) != sizeof(cookie) || !cookie)
        r = fail(EIO, tr("read volatile session", "odczyt sesji nietrwałej"));
    finish(fd, r);
    if (r.ok && !creating && cookie != log.boot_cookie) return fail(EAGAIN, tr("volatile volume restarted", "wolumin nietrwały uruchomiony ponownie"));
    if (r.ok) log.boot_cookie = cookie;
    return r;
}

Result checkpoint(TransferLog &log) {
    if (log.error) return fail(log.error, tr("transfer journal stopped", "dziennik transferu zatrzymany"));
    ++log.revision;
    if (log.owner->trash.id) ++log.owner->trash.revision;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    return r;
}

std::string pending_document(TransferLog &log) { return log.step->scratch; }

Result stage_mutation(TransferLog &log, size_t index, mode_t initial, size_t owner) {
    auto &s = *log.step;
    s.mutation = s.index + index + 1;
    s.initial_mode = initial;
    s.alias_owner = initial ? 0 : s.index + owner + 1;
    return checkpoint(log);
}

Result stage_intent(TransferLog &log, const std::string &scratch, const file_version_t &version) {
    auto &s = *log.step;
    const auto &plan = *log.current->plan;
    const auto &folder = s.index ? plan.tree[plan.tree[s.index].parent].staged : plan.destination_parent.version;
    auto r = sync_folder(parent_of(scratch), folder);
    if (!r.ok) return r;
    s.mutation = s.alias_owner = s.initial_mode = 0;
    s.scratch = scratch;
    log.current->plan->tree[s.index + s.ready].staged = version;
    return checkpoint(log);
}

Result staged_prefix(TransferLog &log, const Tree &tree, const std::string &tmp, size_t ready, size_t finalized) {
    auto &s = *log.step;
    // The state directory may be on a different disk. Its fsync cannot
    // establish durability of the name we just added to the staging tree.
    if (ready > s.ready) {
        const auto &plan = *log.current->plan;
        const auto &parent = ready > 1 ? tree[tree[ready - 1].parent].staged :
            s.index ? plan.tree[plan.tree[s.index].parent].staged : plan.destination_parent.version;
        auto r = sync_folder(parent_of(tmp + tree[ready - 1].suffix), parent);
        if (!r.ok) return r;
    }
    s.mutation = s.alias_owner = s.initial_mode = 0;
    s.temporary = tmp;
    s.scratch.clear();
    s.ready = ready;
    s.finalized = finalized;
    for (size_t i = 0; i < ready; ++i) {
        auto &e = log.current->plan->tree[s.index + i];
        e.staged = tree[tree[i].staged_owner].staged;
        e.staged_owner = s.index + tree[i].staged_owner;
    }
    return checkpoint(log);
}

Result before_publish(TransferLog &log, const Tree &tree, const std::string &dst,
                      const std::string &temporary, Naming naming) {
    auto &item = *log.current;
    auto &step = *log.step;
    step.temporary = temporary;
    step.ready = temporary.empty() ? 0 : tree.size();
    if (!step.index || !temporary.empty()) step.naming = naming;
    step.published_name = dst.substr(dst.find_last_of('/') + 1);
    for (size_t i = 0; i < tree.size(); ++i) {
        auto &e = item.plan->tree[step.index + i];
        e.staged = temporary.empty() ? tree[i].source : tree[tree[i].staged_owner].staged;
        if (temporary.empty() && !i) e.staged = renamed_version(tree[i], step.index ||
            !same_object(item.plan->source_parent.version, item.plan->destination_parent.version));
        e.staged_owner = step.index + (temporary.empty() ? i : tree[i].staged_owner);
        if (step.index) e.merged_suffix = dst.substr(item.target.size()) + tree[i].suffix;
    }
    // This write changes the global tree epoch. Take the publication fence
    // only after the intent and exact staged versions are durable.
    return checkpoint(log);
}

Result awaiting_sync(TransferLog &log) {
    log.step->sync_failed = true;
    return checkpoint(log);
}

void account_rename(LogItem &item, const LogStep &step) {
    if (!step.index) { item.removing = true; return; }
    auto &tree = item.plan->tree;
    ++tree[tree[step.index].parent].source.changes;
    item.source.version = tree.front().source;
}

Result published_step(TransferLog &log, bool renamed) {
    log.step->sync_failed = false;
    log.step->done = true;
    if (renamed) account_rename(*log.current, *log.step);
    auto r = checkpoint(log);
    if (r.ok) index_copies(log, *log.current, *log.step);
    return r;
}

Result removal_checkpoint(TransferLog &log, size_t remaining) {
    auto &item = *log.current;
    item.removing = true;
    item.remaining = remaining;
    if (!remaining) {
        auto r = sync_folder(item.plan->source_parent.path, item.plan->source_parent.version);
        if (!r.ok) { log.error = r.error; return r; }
    }
    return checkpoint(log);
}

Result writable_folder(const std::string &path) {
    struct statvfs fs{};
    if (!statvfs(path.c_str(), &fs) && (fs.f_flag & ST_RDONLY)) return fail(EROFS, tr("read-only volume", "wolumin tylko do odczytu"));
    if (retry([&] { return access(path.c_str(), W_OK | X_OK); })) return fail(errno, tr("write folder", "zapis katalogu"));
    return ok();
}

Result transfer_access(Progress &p, const LogItem &item, bool moving) {
    auto &plan = *item.plan;
    auto r = writable_folder(plan.destination_parent.path);
    if (r.ok && moving) r = writable_folder(plan.source_parent.path);
    if (!r.ok || (!plan.steps.empty() && rename_only(plan, moving))) return r;
    auto readable = [&](size_t first, size_t end) {
        for (size_t i = first; i < end; ++i) {
            if (p.stop) return cancelled();
            const auto &entry = plan.tree[i];
            if (S_ISLNK(entry.st.st_mode)) continue;
            auto path = item.source.path + entry.suffix;
            int mode = S_ISDIR(entry.st.st_mode) ? R_OK | X_OK | (moving ? W_OK : 0) : R_OK;
            if (retry([&] { return access(path.c_str(), mode); })) {
                auto denied = fail(errno, tr("source access", "dostęp do źródła"));
                denied.detail += ": " + encode_path(path);
                return denied;
            }
        }
        return ok();
    };
    if (plan.steps.empty()) return readable(0, plan.tree.size());
    for (const auto &step : plan.steps) {
        if (step.done || step.skipped) continue;
        if (step.folder.filesystem) {
            if (plan.local_merge(moving) && step.cleanup == Cleanup::Pending) {
                r = writable_folder(item.source.path + plan.tree[step.index].suffix);
                if (!r.ok) return r;
            }
            continue;
        }
        if (step.index) {
            r = writable_folder(parent_of(branch_path(item, step)));
            if (!r.ok) return r;
        }
        if (plan.local_merge(moving)) {
            if (step.replace.filesystem && !fits(parent_of(branch_path(item, step)) + "/.szponter-undo-18446744073709551615"))
                return fail(ENAMETOOLONG, tr("undo name", "nazwa cofania"));
            continue;
        }
        r = readable(step.index + step.ready, step.end);
        if (!r.ok) return r;
    }
    return ok();
}

// A preview owns no journal lock and performs no checkpoint, staging or
// cleanup. Admission repeats the checks against the exact reviewed trees.
Result plan_collection(Progress &p, Request &request, TransferLog &log, bool recovering,
                       std::vector<std::pair<Source, Capacity>> *reservations = nullptr) {
    const bool approved = !request.planned.empty();
    const bool moving = request.operation == Operation::Move;
    if (!recovering && request.operation != Operation::Copy &&
        (!request.included.empty() || std::any_of(request.planned.begin(), request.planned.end(),
            [](const auto &plan) { return plan && (plan->subset || plan->continuation); })))
        return fail(EINVAL, tr("Branch selection requires Copy", "Wybór gałęzi wymaga kopiowania"));
    if (!request.held.empty() && request.held.size() != request.sources.size()) return fail(EINVAL, tr("invalid root selection", "błędny wybór korzeni"));
    if (approved && request.planned.size() != request.sources.size()) return fail(EINVAL, tr("invalid transfer plan", "błędny plan transferu"));
    std::set<std::string> paths;
    std::map<std::string, int> unavailable;
    auto result = validate_group(p, request, paths, unavailable);
    if (!result.ok) return result;
    paths.insert(request.protected_sources.begin(), request.protected_sources.end());
    std::map<std::string, LogItem *> pending;
    if (recovering) for (auto &item : log.items)
        if (!item.plan->continuation || !item.plan->steps.empty() || item.plan->tree.front().staged.filesystem)
            pending[item.source.path] = &item;
    std::map<unsigned long, VolumeBudget> volumes;
    if (request.manifest) {
        log.manifest = request.manifest;
        auto &m = *log.manifest;
        if (request.destination != m.destination.path || !same_object(request.directory, m.destination.version))
            return fail(EAGAIN, tr("collection destination changed", "cel kolekcji zmieniony"));
        if (!recovering && !m.hits.empty()) {
            for (const auto &hit : m.hits) {
                if (hit.document >= request.sources.size()) return fail(EINVAL, tr("Invalid position index", "Błędny indeks pozycji"));
                const auto &src = request.sources[hit.document];
                if (!same(hit.expected, src.version)) return position_conflict(src.path);
            }
            for (const auto &src : request.sources) {
                if (p.stop) return cancelled();
                auto checked = check(src.path, src.version);
                if (!checked.ok) return checked.error == EAGAIN ? position_conflict(src.path) : checked;
            }
            if (approved) {
                auto checked = check(m.list.path, m.list.version);
                if (!checked.ok) return checked;
            }
        }
        if (!approved && !recovering) {
            auto r = manifest_roots(m, true);
            if (r.ok) r = map_manifest(p, request, paths);
            if (!r.ok) return r;
        }
        if (!recovering) {
            auto r = manifest_folders(p, log, false, &result);
            if (!r.ok) return r;
            for (const auto &[path, v] : m.folders) if (!v.filesystem) {
                auto &budget = volumes[manifest_parent(m, path).version.filesystem];
                // The first root on this volume identifies its allocation policy.
                ++budget.manifest_dirs;
            }
        }
    }
    std::set<std::string> reserved;
    p.count = request.sources.size();
    const auto prefix = request.destination == "/" ? "/" : request.destination + "/";
    for (size_t i = 0; i < request.sources.size(); ++i) {
        if (p.stop) return cancelled();
        p.item = i + 1;
        const auto &source = request.sources[i];
        const auto target = request.manifest ? request.manifest->targets.at(source.path) :
            prefix + source.path.substr(source.path.find_last_of('/') + 1);
        LogItem *record;
        if (recovering) {
            auto found = pending.find(source.path);
            if (found == pending.end() || found->second->target != target) return fail(EAGAIN, tr("transfer intent changed", "zamiar transferu zmieniony"));
            record = found->second;
        } else {
            record = &log.items.emplace_back();
            record->source = source;
            record->target = target;
            if (approved) record->plan = request.planned[i];
            if (!record->plan) return fail(EINVAL, tr("missing transfer snapshot", "brak migawki transferu"));
        }
        auto &plan = *record->plan;
        const bool held = !request.held.empty() && request.held[i];
        if (approved && plan.deferred) {
            ++result.deferred;
            result.report.push_back(tr("[ ] Deferred: ", "[ ] Odłożono: ") + encode_path(source.path));
            continue;
        }
        bool deferrable = !request.manifest && !approved && !recovering && request.operation != Operation::Duplicate;
        bool complete_tree = false, complete_plan = false, changed_source = false;
        auto inspect = [&]() -> Result {
            if (!request.source_parents.empty() && (!request.source_parents[i].filesystem ||
                reserved_trash_path(source.path) || reserved_trash_path(target) || (!request.trash_root.empty() &&
                (inside(source.path, request.trash_root) || inside(target, request.trash_root))))) {
                deferrable = false;
                return fail(EACCES, tr("protected move location", "chroniona lokalizacja przenoszenia"));
            }
            if (!approved && !recovering) {
                auto parent = request.source_parents.empty() ? file_version_t{} : request.source_parents[i];
                plan.destination_parent = {request.destination, request.directory};
                plan.source_parent = {parent_of(source.path), parent};
                Source pinned;
                auto r = pin_parent(source.path, pinned, parent);
                if (r.ok) plan.source_parent = pinned;
                if (auto missing = unavailable.find(source.path); missing != unavailable.end())
                    return fail(missing->second, tr("identify source", "identyfikacja źródła"));
                file_version_t current{};
                if (r.ok && szpont_lversion(source.path.c_str(), &current)) return fail(errno, tr("identify source", "identyfikacja źródła"));
                if (r.ok && !same(current, source.version)) {
                    changed_source = true;
                    return fail(EAGAIN, tr("source changed", "źródło zmienione"));
                }
                if (r.ok) r = snapshot(p, plan.tree, source.path);
                if (!r.ok) return r;
                complete_tree = true;
                if (request.manifest) {
                    if (!request.manifest->skipped[i]) {
                        plan.destination_parent = manifest_parent(*request.manifest, target);
                        plan.steps.emplace_back().end = plan.tree.size();
                    }
                } else r = select_branches(p, request, plan, result);
                if (!r.ok) return r;
                if (plan.subset) deferrable = false;
            }
            if (plan.tree.empty() || !same(plan.tree.front().source, source.version) ||
                (!request.manifest && !same_object(plan.destination_parent.version, request.directory))) return fail(EAGAIN, tr("snapshot changed", "migawka zmieniona"));
            if (request.manifest && !recovering && request.manifest->skipped[i]) {
                record->skipped = true;
                return ok();
            }
            // Keep the full snapshot, but no decisions about names or
            // replacements. Recovery resolves those against live targets.
            if (held) {
                if (approved || !fits(target)) return fail(EINVAL, tr("invalid deferred target", "błędny odłożony cel"));
                plan.deferred = ENOSPC;
                ++result.deferred;
                return ok();
            }
            if (approved || recovering) {
                Source parent;
                auto r = pin_parent(source.path, parent, plan.source_parent.version);
                if (r.ok) r = validate_source(p, plan, source.path, moving);
                if (r.ok && approved && plan.subset) r = validate(p, plan.later, source.path, false);
                if (!r.ok) return r;
            }
            auto child = paths.lower_bound(target + "/");
            bool protect = paths.count(target) || (child != paths.end() && inside(*child, target));
            if (plan.steps.empty()) {
                if (approved) record->skipped = true;
                else {
                    auto r = prepare_transfer(p, request, source, target, protect, plan);
                    if (!r.ok) return r;
                    record->skipped = r.skipped;
                }
            }
            if (record->skipped) return ok();
            if (plan.subset) {
                ++result.deferred;
                if (std::any_of(plan.steps.begin(), plan.steps.end(), [](const auto &s) { return s.skipped; }))
                    return fail(EINVAL, tr("Uncheck skipped branches before confirming", "Odznacz pominięte gałęzie przed potwierdzeniem"));
            }
            complete_plan = true;
            auto &root = plan.steps.front();
            // On recovery a changed target can turn a cheap rename into a
            // staged replacement. Resolve that choice before measuring it.
            // Staged branches retain their cleanup path in run_transfer_item.
            if (recovering && root.review_target && !root.ready && !root.folder.filesystem) {
                if (plan.subset) return fail(EAGAIN, tr("shared destination changed", "wspólny cel zmieniony"));
                Request local{request.operation, {}, plan.destination_parent.path, {}, plan.destination_parent.version};
                local.preserve_conflicts = true;
                auto r = resolve_target(p, request.manifest ? local : request, source, target, protect, root, plan.source_parent.version, nullptr, true);
                if (!r.ok) return r;
                root.review_target = false;
                if (r.skipped) {
                    if (request.manifest && !request.manifest->hits.empty()) {
                        root.review_target = true;
                        return fail(EAGAIN, tr("Conflict skipped; document remains pending", "Pominięto konflikt; dokument nadal oczekuje"));
                    }
                    record->skipped = true;
                    return ok();
                }
            }
            if (root.naming == Naming::Ask && !root.folder.filesystem && reserved.count(target) &&
                !approved && !root.ready && !root.review_target) {
                // An earlier item will create this currently absent name.
                Conflict conflict{};
                conflict.existing.file.path = target;
                conflict.keep_only = true;
                if (ask_conflict(p, conflict) != Decision::KeepBoth) {
                    record->skipped = true;
                    plan.steps.clear();
                    return ok();
                }
                root.naming = Naming::Alternate;
            }
            paths.insert(target);
            for (auto &step : plan.steps) {
                if (p.stop) return cancelled();
                if (step.skipped || step.done) continue;
                const auto path = target + plan.tree[step.index].suffix;
                if (step.folder.filesystem) {
                    file_version_t v{};
                    if (szpont_lversion(path.c_str(), &v)) return fail(errno, tr("inspect merge folder", "kontrola katalogu scalania"));
                    if (!same_object(v, step.folder)) return fail(EAGAIN, tr("merge folder replaced", "katalog scalania podmieniony"));
                    if (approved && (plan.subset || plan.local_merge(moving)) && !same(v, step.folder))
                        return fail(EAGAIN, tr("reviewed merge folder changed", "sprawdzony katalog scalania zmieniony"));
                    plan.tree[step.index].staged = v;
                } else {
                    if (approved && step.naming == Naming::Ask) {
                        struct stat existing{};
                        if (!retry([&] { return lstat(path.c_str(), &existing); })) return fail(EAGAIN, tr("destination appeared", "pojawił się cel"));
                        if (errno != ENOENT) return fail(errno, tr("inspect destination", "sprawdzanie celu"));
                    }
                    if (step.protected_target) {
                        auto r = check(step.backup, step.replace);
                        if (!r.ok) return r;
                    } else if (step.replace.filesystem && !step.review_target) {
                        auto r = check(path, step.replace);
                        if (!r.ok) return r;
                    }
                    Publication name(path, step.naming);
                    auto r = name.prepare(p, plan.tree, step.index, step.end);
                    while (r.ok && step.naming == Naming::Alternate && reserved.count(name.path))
                        r = name.alternate(p);
                    if (!r.ok) return r;
                    reserved.insert(name.path);
                    paths.insert(name.path);
                }
            }
            auto access = transfer_access(p, *record, moving);
            if (!access.ok) return access;
            // A race during sparse measurement can leave a partial link or
            // replacement balance. Never admit another root on that basis.
            deferrable = false;
            auto &budget = volumes[plan.destination_parent.version.filesystem];
            return plan_capacity(p, plan, source.path, moving, true, false, &budget);
        };
        auto r = inspect();
        if (p.stop || r.error == ECANCELED) return cancelled();
        Message status;
        if (!r.ok && deferrable && (access_failure(r.error) || changed_source) && fits(target)) {
            if (!complete_tree) plan.tree.clear();
            if (!complete_plan || !plan.unfinished()) plan.steps.clear(); // Never archive a prefix of a merge plan.
            plan.deferred = r.error;
            ++result.deferred;
            status = tr("Deferred · ", "Odłożono · ") + r.detail;
        } else if (!r.ok) {
            if (result.ok) {
                result.ok = false;
                result.error = r.error;
                result.conflict = r.conflict;
            }
            status = r.detail;
        } else if (held) status = tr("Pending in Undo history", "Oczekuje w historii cofania");
        else if (record->skipped) status = tr("Skip", "Pomiń");
        else if (rename_only(plan, moving)) status = tr("Rename · no staging", "Zmiana nazwy · bez kopii tymczasowej");
        else {
            status = plan.steps.front().folder.filesystem ? tr("Merge", "Scal") : plan.steps.front().replace.filesystem ?
                tr("Replace", "Zastąp") : plan.steps.front().naming == Naming::Alternate ? tr("Keep both", "Zachowaj oba") : moving ? tr("Move", "Przenieś") : tr("Copy", "Kopiuj");
            status += " · " + std::to_string(plan.tree.size()) + tr(" entries", " wpisów");
        }
        auto line = std::string(held ? "[ ] " : plan.deferred || record->skipped ? "[-] " : "[x] ") + status + ": " + encode_path(source.path);
        if (request.manifest) {
            auto &m = *request.manifest;
            auto offset = m.flatten ? source.path.rfind('/') + 1 : m.base.path.size() + (m.base.path != "/");
            bool renamed = target != prefix + source.path.substr(offset);
            line += " → " + encode_path(target);
            if (record->skipped || renamed) line += record->skipped ? tr(" (conflict)", " (konflikt)") : tr(" (keep both)", " (zachowaj oba)");
        }
        if (!request.branch_rows.empty()) result.report.insert(result.report.begin(), line);
        else result.report.push_back(line);
    }
    p.item = 0;
    for (auto &[fs, volume] : volumes) {
        auto &c = volume.peak;
        if (volume.tmpfs_parent.version.filesystem) {
            auto sampled = refresh_tmpfs(volume.tmpfs_parent, c);
            if (!sampled.ok) return sampled;
            if (reservations) reservations->emplace_back(volume.tmpfs_parent, c);
        }
        if (c.state == SpaceState::Shortage && result.ok) {
            result.ok = false;
            result.error = ENOSPC;
            show_capacity(p, c);
        }
        if (result.capacity.state != SpaceState::Shortage) result.capacity = c;
        auto usage = [](bool known, size_t needed, size_t free) {
            if (!known) return tr("unknown", "nieznane");
            return std::to_string(needed) + " / " + std::to_string(free) + (needed > free ? tr(" (insufficient)", " (za mało)") : "");
        };
        result.report.insert(result.report.begin(), tr("FS ", "System plików ") + std::to_string(fs) + tr(" · peak / available · blocks", " · szczyt / dostępne · bloki") +
            (c.blocks_known ? " (" + std::to_string(c.unit) + " B)" : "") + ": " +
            usage(c.blocks_known, c.blocks, c.free_blocks) + tr(" · inodes: ", " · i-węzły: ") + usage(c.nodes_known, c.nodes, c.free_nodes));
    }
    if (result.deferred && std::none_of(log.items.begin(), log.items.end(), [](const auto &item) {
        return !item.skipped && !item.plan->deferred;
    })) {
        result.ok = false;
        result.error = EACCES;
        result.detail = tr("Select at least one available root", "Wybierz przynajmniej jeden dostępny korzeń");
        return result;
    }
    result.detail = result.error == ENOSPC ? (!request.branch_rows.empty() ? tr("Insufficient space · toggle branches to fit", "Za mało miejsca · zmień wybór gałęzi") : !request.manifest && request.sources.size() > 1 ? tr("Insufficient space · toggle roots to fit", "Za mało miejsca · zmień wybór korzeni") : tr("Insufficient space", "Za mało miejsca")) :
        !result.ok ? tr("Transfer blocked · review sources", "Transfer zablokowany · sprawdź źródła") : result.deferred ?
        message_text(tr("Leave %1 pending in Undo history?", "Pozostawić oczekujące elementy (%1) w historii cofania?"),
                     std::to_string(result.deferred)) : tr("Review transfer", "Sprawdź transfer");
    return result;
}

Result collection_review(Request &request, TransferLog &log, Result r) {
    if (r.error == ECANCELED) return cancelled();
    if (r.report.size() < request.sources.size()) {
        r.report.push_back(r.detail);
        for (const auto &source : request.sources) r.report.push_back(encode_path(source.path));
    }
    r.report.insert(r.report.begin(), tr("Destination: ", "Cel: ") + encode_path(request.destination));
    if (!request.planned.empty() || request.branch_rows.size() >= r.report.size()) request.branch_rows.clear();
    if (!request.branch_rows.empty())
        r.report.insert(r.report.begin() + 1, tr("Enter or double-click to toggle a branch or expand folders. [~] = partial. Unchecked branches stay pending.", "Enter lub dwuklik zaznacza gałąź lub rozwija katalogi. [~] = część. Odznaczone gałęzie pozostaną oczekujące."));
    if (request.manifest) {
        r.report.insert(r.report.begin(), Message(request.operation == Operation::Move ? tr("Move", "Przenieś") : tr("Copy", "Kopiuj")) +
            (request.manifest->flatten ? tr(" · flatten: ", " · spłaszcz: ") : tr(" · keep tree: ", " · zachowaj drzewo: ")) + encode_path(request.manifest->base.path));
        if (!request.manifest->hits.empty()) {
            request.held.resize(request.sources.size());
            r.report.insert(r.report.begin() + 1, std::to_string(request.manifest->hits.size()) +
                tr(" hits · Enter toggles a document. Unchecked documents stay pending.", " trafień · Enter przełącza dokument. Odznaczone dokumenty pozostaną oczekujące."));
        }
    } else if (request.sources.size() > 1) {
        if (request.held.empty()) request.held.resize(request.sources.size());
        r.report.insert(r.report.begin() + 1, tr("Enter or double-click a root to toggle and recalculate. Unchecked roots stay pending.", "Enter lub dwuklik zmienia wybór korzenia i przelicza. Odznaczone korzenie pozostaną oczekujące."));
    }
    request.planned.clear();
    if (r.ok) for (auto &item : log.items) request.planned.push_back(std::move(item.plan));
    request.can_redirect = !request.manifest;
    r.review = std::make_shared<Request>(request);
    return r;
}

Result preview_collection(Progress &p, Request &request) {
    if (!request.source_parents.empty() && ((!request.manifest && request.operation != Operation::Move) ||
        request.source_parents.size() != request.sources.size())) return fail(EINVAL, tr("invalid move selection", "błędny wybór do przeniesienia"));
    TransferLog log;
    auto r = plan_collection(p, request, log, false);
    return p.stop ? cancelled() : collection_review(request, log, std::move(r));
}

Result begin_transfer(Progress &p, Request &request, TransferLog &log) {
    if (getentropy(&log.id, sizeof(log.id)) || !log.id ||
        std::any_of(log.owner->groups.begin(), log.owner->groups.end(), [&](auto &g) { return g.id == log.id; }))
        return fail(EIO, tr("transfer identifier", "identyfikator transferu"));
    log.operation = request.operation;
    log.batch = !request.sources.empty();
    log.project = bool(request.document_template.project);
    if (log.project && (log.operation != Operation::Copy || log.batch)) return fail(EINVAL, tr("invalid project transfer", "błędny transfer projektu"));
    if (!request.source_parents.empty() && ((!request.manifest && log.operation != Operation::Move) ||
        request.source_parents.size() != request.sources.size())) return fail(EINVAL, tr("invalid move selection", "błędny wybór do przeniesienia"));
    std::vector<std::pair<Source, Capacity>> reservations;
    if (log.batch) {
        auto r = plan_collection(p, request, log, false, &reservations);
        if (!r.ok) return collection_review(request, log, std::move(r));
        if (r.deferred) {
            request.sources.clear();
            for (const auto &item : log.items) {
                if (item.plan->deferred) request.protected_sources.push_back(item.source.path);
                else request.sources.push_back(item.source);
            }
            request.source_parents.clear();
            request.planned.clear();
            p.count = request.sources.size();
        }
        if (log.items.front().plan->subset) {
            auto &next = log.items.emplace_back();
            auto &first = log.items.front();
            next.source = first.source;
            next.target = first.target;
            next.plan->continuation = true;
            next.plan->source_parent = first.plan->source_parent;
            next.plan->destination_parent = first.plan->destination_parent;
            next.plan->tree.swap(first.plan->later);
        }
        request.snapshot_sources = false;
    } else {
        auto &item = log.items.emplace_back();
        item.source = {request.source, request.version};
        item.target = request.destination;
        auto &plan = *item.plan;
        if (log.project) {
            auto r = plan_project(p, request, plan);
            if (!r.ok) { r.capacity = p.capacity; return r; }
        } else {
            auto r = pin_parent(item.target, plan.destination_parent, request.directory);
            if (r.ok) r = pin_parent(item.source.path, plan.source_parent);
            if (r.ok) r = check(item.source.path, item.source.version);
            if (r.ok) r = snapshot(p, plan.tree, item.source.path);
            if (!r.ok) return r;
            if (!same(item.source.version, plan.tree.front().source)) return fail(EAGAIN, tr("source changed", "źródło zmienione"));
        }
    }
    if (p.stop) return cancelled();
    auto boot = guard_boot(log, true);
    if (!boot.ok) return boot;
    auto saved = checkpoint(log);
    // The journal itself may share the destination pool. Recheck the entire
    // batch after the durable intent, before publishing even a manifest folder.
    if (saved.ok) for (auto &[parent, c] : reservations) {
        auto r = refresh_tmpfs(parent, c);
        if (!r.ok) return r;
        if (c.state == SpaceState::Shortage) {
            show_capacity(p, c);
            r = fail(ENOSPC, tr("before staging", "przed przygotowaniem kopii"));
            r.capacity = c;
            return r;
        }
    }
    if (!saved.ok || !log.manifest) return saved;
    saved = manifest_folders(p, log, true);
    if (saved.ok) saved = checkpoint(log);
    return saved;
}

bool needs_removal(const TransferLog &log, const LogItem &item) {
    const auto &plan = *item.plan;
    if (plan.split_origin) return false;
    if (plan.split_tail) {
        const auto &old = log.items[log.split - 1];
        auto skipped = [](const auto &s) { return s.skipped; };
        return log.operation == Operation::Move && !item.skipped && !plan.unfinished() &&
            (!old.removing || old.remaining) && std::none_of(plan.steps.begin(), plan.steps.end(), skipped) &&
            std::none_of(old.plan->steps.begin(), old.plan->steps.end(), skipped);
    }
    if (plan.local_merge(log.operation == Operation::Move))
        return !item.skipped && !plan.unfinished() && (plan.steps.front().cleanup == Cleanup::Pending ||
                                                     plan.steps.front().cleanup == Cleanup::Removing);
    return log.operation == Operation::Move && !item.skipped && !plan.steps.empty() && !plan.unfinished() &&
        (!item.removing || item.remaining) &&
        std::none_of(plan.steps.begin(), plan.steps.end(), [](auto &s) { return s.skipped; });
}

bool pending_item(const TransferLog &log, const LogItem &item) {
    if (item.plan->split_origin) return false;
    if (item.plan->continuation && !item.plan->tree.front().staged.filesystem) return false;
    return !item.skipped && (item.plan->steps.empty() || item.plan->unfinished() || needs_removal(log, item));
}

// Bind the second projection only after the first has finished. Predict the
// effects of our own unlinks; never adopt a fresh source version on restart.
bool activate_branches(TransferLog &log) {
    auto &first = log.items.front();
    if (!first.plan->subset || pending_item(log, first) || first.skipped) return false;
    auto &next = log.items.back();
    if (next.plan->tree.front().staged.filesystem) return false;
    std::map<std::string, Entry *> parents;
    for (auto &e : next.plan->tree) parents.emplace(e.suffix, &e);
    const auto &tree = first.plan->tree;
    for (const auto &e : tree) {
        if (e.shared_parent) parents.at(e.suffix)->staged = e.staged;
        else if (first.removing && tree[e.parent].shared_parent) ++parents.at(tree[e.parent].suffix)->source.changes;
    }
    next.source.version = next.plan->tree.front().source;
    return true;
}

// erase consumes a preorder tree backwards. Only a missing suffix, with
// exactly the predicted parent/link counters, can extend a saved checkpoint.
Result remaining_source(Progress &p, LogItem &item, Tree &tree) {
    if (tree.empty()) tree = item.plan->tree;
    if (item.removing) {
        while (!tree.empty()) {
            const auto &e = tree.back();
            if (e.shared_parent) {
                auto checked = check(item.source.path + e.suffix, e.source);
                if (!checked.ok) return checked;
                tree.pop_back();
                continue;
            }
            file_version_t actual{};
            if (!szpont_lversion((item.source.path + e.suffix).c_str(), &actual)) break;
            if (errno != ENOENT) return fail(errno, tr("inspect remaining source", "kontrola pozostałego źródła"));
            if (tree.size() > 1) {
                ++tree[e.parent].source.changes;
                if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
                    for (size_t j = 0; j + 1 < tree.size(); ++j)
                        if (same(tree[j].source, e.source)) ++tree[j].source.changes;
            }
            tree.pop_back();
        }
        if (tree.size() > item.remaining) return fail(EAGAIN, tr("removed source reappeared", "usunięte źródło pojawiło się ponownie"));
    }
    auto r = validate(p, tree, item.source.path, false);
    if (r.ok && item.removing) item.remaining = tree.size();
    return r;
}

// link() advances the versions of already published names too. Resolve the
// one outstanding intent before checking any of those older snapshots.
Result reconcile_links(TransferLog &log, bool preview = false) {
    log.copies.clear();
    for (auto &item : log.items)
        for (auto &s : item.plan->steps) index_copies(log, item, s);
    for (auto &item : log.items) for (auto &s : item.plan->steps) {
        if (!s.alias_owner) continue;
        auto &tree = item.plan->tree;
        auto &entry = tree[s.mutation - 1];
        const auto owner = s.alias_owner - 1;
        const auto before = tree[owner].staged;
        if (s.alias_owner == s.mutation) {
            auto it = log.copies.find({item.plan->destination_parent.version.filesystem, version_key(entry.source)});
            if (it == log.copies.end() || !same(it->second.front().entry->staged, before))
                return fail(EAGAIN, tr("missing confirmed hard link owner", "brak potwierdzonego właściciela dowiązania twardego"));
        }
        auto path = s.temporary + entry.suffix.substr(tree[s.index].suffix.size());
        file_version_t actual{};
        if (!retry([&] { return szpont_lversion(path.c_str(), &actual); })) {
            auto expected = before;
            ++expected.changes;
            if (!same(actual, expected)) return fail(EAGAIN, tr("staged hard link changed", "tymczasowe dowiązanie twarde zmienione"));
            advance_copies(log, entry, before);
            for (size_t i = s.index; i < s.index + s.ready; ++i)
                if (tree[i].staged_owner == owner) tree[i].staged = expected;
            entry.staged = expected;
            entry.staged_owner = owner;
            if (s.ready) ++tree[entry.parent].staged.changes;
            const auto &folder = s.ready || s.index ? tree[entry.parent].staged : item.plan->destination_parent.version;
            auto r = preview ? ok() : sync_folder(parent_of(path), folder);
            if (!r.ok) return r;
            ++s.ready;
        } else if (errno != ENOENT) return fail(errno, tr("inspect staged hard link", "kontrola tymczasowego dowiązania twardego"));
        s.mutation = s.alias_owner = 0;
    }
    return ok();
}

Result reconcile_staging(Progress &p, TransferPlan &plan, LogStep &s) {
    const auto &root = plan.tree[s.index];
    auto path_of = [&](const Entry &e) { return s.temporary + e.suffix.substr(root.suffix.size()); };
    if (s.mutation) {
        auto &entry = plan.tree[s.mutation - 1];
        auto path = path_of(entry);
        file_version_t actual{};
        {
            struct stat st{};
            const auto epoch = szpont_tree_epoch();
            if (retry([&] { return szpont_lversion(path.c_str(), &actual); }) ||
                retry([&] { return lstat(path.c_str(), &st); })) return fail(errno, tr("inspect staged metadata", "kontrola tymczasowych metadanych"));
            const auto mode = entry.st.st_mode & 0777;
            const auto initial = s.initial_mode & 0777;
            auto expected = entry.staged;
            bool permitted = same(actual, expected) && (st.st_mode & 0777) == initial;
            if (mode != initial) {
                ++expected.changes;
                permitted |= same(actual, expected) && (st.st_mode & 0777) == mode;
            }
            ++expected.changes;
            permitted |= same(actual, expected) && (st.st_mode & 0777) == mode &&
                st.st_mtim.tv_sec == entry.st.st_mtim.tv_sec &&
                st.st_mtim.tv_nsec == (persistent_volume(actual) ? 0 : entry.st.st_mtim.tv_nsec);
            if (!permitted || !S_ISDIR(st.st_mode) || epoch != szpont_tree_epoch())
                return fail(EAGAIN, tr("staged directory metadata changed", "metadane tymczasowego katalogu zmienione"));
            // A matching counter alone could also mean a new child. Check
            // the direct names before accepting any metadata-only delta.
            if (!same(entry.staged, actual)) {
                Tree observed;
                std::vector<PendingEntry> children;
                auto r = inspect_entry(p, observed, path, {{}, 0}, children);
                if (!r.ok) return r;
                --p.total_entries;
                std::set<std::string> expected_names;
                for (size_t j = s.mutation; j < s.end; ++j) {
                    const auto &child = plan.tree[j];
                    if (child.parent == s.mutation - 1)
                        expected_names.insert(child.suffix.substr(entry.suffix.size()));
                }
                if (!same(observed.front().source, actual) || children.size() != expected_names.size())
                    return fail(EAGAIN, tr("staged directory contents changed", "zawartość tymczasowego katalogu zmieniona"));
                for (const auto &child : children)
                    if (!expected_names.erase(child.suffix)) return fail(EAGAIN, tr("unexpected staged child", "nieoczekiwany wpis tymczasowy"));
            }
            // Finalization is idempotent; retry the guarded metadata and sync.
            entry.staged = actual;
        }
        s.mutation = s.alias_owner = s.initial_mode = 0;
    }
    if (!s.scratch.empty()) {
        auto &entry = plan.tree[s.index + s.ready];
        const auto dst = path_of(entry);
        file_version_t v{};
        if (retry([&] { return szpont_lversion(s.scratch.c_str(), &v); })) {
            if (errno != ENOENT) return fail(errno, tr("inspect staged document", "kontrola tymczasowego dokumentu"));
            auto r = check(dst, entry.staged);
            if (!r.ok) return r;
            ++plan.tree[entry.parent].staged.changes;
            ++s.ready;
            s.scratch.clear();
        } else if (!same(v, entry.staged) || !retry([&] { return szpont_lversion(dst.c_str(), &v); }) || errno != ENOENT)
            return fail(EAGAIN, tr("ambiguous staged document", "niejednoznaczny dokument tymczasowy"));
    }
    for (size_t i = s.index; i < s.end; ++i) {
        if (p.stop) return cancelled();
        auto &e = plan.tree[i];
        if (i - s.index < s.ready) {
            auto r = check(path_of(e), e.staged);
            if (!r.ok) return fail(r.error, tr("temporary tree changed", "drzewo tymczasowe zmienione"));
        } else if (s.scratch.empty() || i != s.index + s.ready) {
            e.staged = {};
            e.staged_owner = i;
        }
        e.merged_suffix.clear();
    }
    return ok();
}

void account_folder(LogItem &item, LogStep &step) {
    step.cleanup = Cleanup::Removed;
    account_rename(item, step);
}

// A reverse pass touches containers only. No recursive deletion, even if
// an unexpected child was inserted between validation and the syscall.
Result cleanup_local_merge(Progress &p, TransferLog &log, LogItem &item) {
    auto &plan = *item.plan;
    std::set<size_t> kept;
    auto result = ok();
    for (auto it = plan.steps.rbegin(); it != plan.steps.rend(); ++it) {
        auto &s = *it;
        const auto &e = plan.tree[s.index];
        if (s.skipped || kept.count(s.index) || s.cleanup == Cleanup::Retained) {
            if (s.index) kept.insert(e.parent);
            if (s.folder.filesystem) s.cleanup = Cleanup::Retained;
            continue;
        }
        if (!s.folder.filesystem || s.cleanup == Cleanup::Removed) continue;
        p.gate = Gate::Open;
        if (p.stop) return cancelled();
        s.cleanup = Cleanup::Removing;
        auto r = checkpoint(log);
        if (!r.ok) return r;
        auto path = item.source.path + e.suffix;
        auto epoch = szpont_tree_epoch();
        Source parent, destination;
        const auto &expected = s.index ? plan.tree[e.parent].source : plan.source_parent.version;
        r = pin_parent(path, parent, expected);
        if (r.ok && s.index && !same(parent.version, expected)) return fail(EAGAIN, tr("merge parent changed", "katalog nadrzędny scalania zmieniony"));
        if (r.ok) r = check(path, e.source);
        if (r.ok) r = directories(branch_path(item, s), destination);
        if (!r.ok) return r;
        if (!same_object(destination.version, s.folder)) return fail(EAGAIN, tr("merge destination replaced", "cel scalania podmieniony"));
        if (!p.commit()) return cancelled();
        p.phase = Phase::Removing;
        if (szpont_publish_tree(path.c_str(), nullptr, &e.source, &parent.version, epoch))
            return fail(errno, tr("remove empty merge folder", "usuwanie pustego katalogu scalania"));
        account_folder(item, s);
        result.published = true;
        r = sync_folder(parent.path, parent.version);
        if (!r.ok) { r.sync_failed = true; return r; }
        r = checkpoint(log);
        if (!r.ok) return r;
    }
    if (plan.steps.front().cleanup == Cleanup::Retained) {
        auto saved = checkpoint(log);
        if (!saved.ok) return saved;
    }
    return result;
}

Result reconcile(Progress &p, TransferLog &log, LogItem &item, bool rollback = false, bool preview = false) {
    auto &plan = *item.plan;
    const bool local = plan.local_merge(log.operation == Operation::Move);
    Source parent;
    auto r = pin_parent(item.target, parent, plan.destination_parent.version);
    // A project never mutates the source. Validate it in run_transfer_item
    // on resume, so rollback can still remove verified staging without it.
    if (r.ok && !log.project) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    for (auto &step : plan.steps) {
        if (p.stop) return cancelled();
        if (step.skipped) continue;
        if (plan.split_origin && !step.folder.filesystem && !step.done) continue;
        auto &root = plan.tree[step.index];
        auto path = branch_path(item, step);
        file_version_t v{};
        bool exists = !retry([&] { return szpont_lversion(path.c_str(), &v); });
        if (!exists && errno != ENOENT) return fail(errno, tr("inspect transfer destination", "kontrola celu transferu"));
        if (step.folder.filesystem) {
            if (!same_object(v, step.folder)) return fail(EAGAIN, tr("merge folder replaced", "katalog scalania podmieniony"));
            root.staged = v;
            if (step.cleanup == Cleanup::Removing) {
                auto src = item.source.path + root.suffix;
                if (szpont_lversion(src.c_str(), &v)) {
                    if (errno != ENOENT) return fail(errno, tr("inspect merge removal", "kontrola usuwania przy scalaniu"));
                    if (!preview) r = sync_folder(parent_of(src), step.index ? plan.tree[root.parent].source : plan.source_parent.version);
                    if (!r.ok) return r;
                    account_folder(item, step);
                } else if (!same(v, root.source)) return fail(EAGAIN, tr("merge source changed", "źródło scalania zmienione"));
            }
            continue;
        }
        if (!step.backup.empty()) {
            file_version_t saved{};
            if (!szpont_lversion(step.backup.c_str(), &saved)) {
                if (!same(saved, step.replace) || (!step.protected_target && exists && same(v, saved)))
                    return fail(EAGAIN, tr("undo document changed", "dokument cofania zmieniony"));
                if (!step.protected_target) {
                    if (!preview) r = sync_folder(parent_of(path), plan.tree[root.parent].staged);
                    if (!r.ok) return r;
                    step.protected_target = true;
                }
            } else if (errno != ENOENT || step.protected_target) return fail(EAGAIN, tr("undo document missing", "brak dokumentu cofania"));
            else step.backup.clear();
        }
        if (!step.published_name.empty() && same(v, root.staged)) {
            // Never infer a commit from a matching name or file size.
            const bool rename = step.temporary.empty();
            auto old = rename ? item.source.path + root.suffix : step.temporary;
            if ((!step.done || rename) && (!szpont_lversion(old.c_str(), &v) || errno != ENOENT))
                return fail(EAGAIN, tr("ambiguous publication", "niejednoznaczna publikacja"));
            auto verify_publication = [&] {
                for (size_t i = step.index; i < step.end; ++i) {
                    if (p.stop) return cancelled();
                    const auto &e = plan.tree[i];
                    auto checked = check(path + e.suffix.substr(root.suffix.size()), e.staged);
                    if (!checked.ok) return checked;
                }
                return ok();
            };
            r = verify_publication();
            if (!r.ok) return r;
            if (!step.done) {
                step.sync_failed = true;
                const auto &folder = step.index ? plan.tree[root.parent].staged : plan.destination_parent.version;
                if (!preview) r = sync_folder(parent_of(path), folder);
                if (!preview && r.ok && rename) r = sync_folder(parent_of(old), step.index ? plan.tree[root.parent].source : plan.source_parent.version);
                if (!r.ok) return r;
                if (!preview) {
                    // A barrier is not an identity guard: a writer could have
                    // replaced a descendant while the directory was flushing.
                    file_version_t previous{};
                    if (!Session::observe(old, previous) || previous.filesystem)
                        return fail(EAGAIN, tr("publication name reused", "ponownie użyto nazwy publikacji"));
                    r = verify_publication();
                    if (!r.ok) return r;
                }
                step.sync_failed = false;
                if (rename) account_rename(item, step);
            }
            step.done = true;
        } else {
            if (step.done || step.sync_failed) return fail(EAGAIN, tr("published destination changed", "opublikowany cel zmieniony"));
            if (step.protected_target) {
                if (exists && !rollback) return fail(EAGAIN, tr("protected destination occupied", "chroniony cel zajęty"));
                step.published_name.clear();
                continue;
            }
            if (log.project) step.review_target = exists;
            else step.review_target |= step.replace.filesystem ? !same(v, step.replace) :
                exists && (step.naming != Naming::Alternate || !step.published_name.empty());
            step.published_name.clear();
            if (!step.ready) step.temporary.clear();
            r = reconcile_staging(p, plan, step);
            if (!r.ok) return r;
        }
    }
    if (plan.split_origin || (plan.split_tail && log.items[log.split - 1].removing)) return ok();
    if (local) return rollback ? ok() : validate_source(p, plan, item.source.path, true);
    if (!log.project && (pending_item(log, item) || item.removing)) {
        Tree rest;
        r = remaining_source(p, item, rest);
        if (!preview && r.ok && item.removing) r = sync_folder(plan.source_parent.path, plan.source_parent.version);
    }
    return r;
}

// Called inside erase's epoch fence, including after a checkpoint retry.
Result check_split_parents(const TransferLog &log) {
    if (!log.split || log.current != &log.items[log.split - 1]) return ok();
    Source pinned;
    for (const auto *part : {&log.items[log.split - 1], &log.items.back()}) {
        auto r = pin_parent(part->target, pinned, part->plan->destination_parent.version);
        if (!r.ok) return r;
    }
    return ok();
}

// Reconstruct a single reverse-unlink order from the frozen original tree.
// Paths below '/' are transient; never store an absolute override in a receipt.
Result remove_split_source(Progress &p, TransferLog &log, LogItem &tail) {
    auto &old = log.items[log.split - 1];
    auto &plan = *old.plan;
    std::map<std::string, std::pair<std::string, file_version_t>> published;
    for (auto *part : {&old, &tail}) {
        auto &manifest = *part->plan;
        auto r = reconcile(p, log, *part);
        if (!r.ok) return r;
        for (const auto &s : manifest.steps) {
            if (!s.done && !s.folder.filesystem) continue;
            auto path = branch_path(*part, s);
            const auto &root = manifest.tree[s.index];
            if (s.folder.filesystem) {
                r = sync_folder(path, s.folder);
                if (!r.ok) return r;
            }
            for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
                const auto &e = manifest.tree[i];
                published.emplace(e.suffix, std::make_pair(path + e.suffix.substr(root.suffix.size()), e.staged));
            }
        }
        r = sync_folder(manifest.destination_parent.path, manifest.destination_parent.version);
        if (!r.ok) return r;
    }
    Tree tree;
    std::vector<size_t> indices(plan.tree.size());
    for (const auto &s : plan.steps) {
        if (s.done && plan.local_merge(true)) continue; // Already renamed atomically.
        for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
            indices[i] = tree.size();
            auto &e = tree.emplace_back(plan.tree[i]);
            auto it = published.find(e.suffix);
            if (it == published.end()) return fail(EAGAIN, tr("Missing branch publication", "Brak publikacji gałęzi"));
            e.parent = indices[e.parent];
            e.first = e.staged_owner = indices[i];
            e.staged = it->second.second;
            e.merged_suffix = it->second.first.substr(1);
        }
    }
    auto r = remaining_source(p, old, tree);
    if (!r.ok) return r;
    log.current = &old;
    if (tree.empty()) return removal_checkpoint(log, 0);
    p.gate = Gate::Open;
    if (p.stop) return cancelled();
    r = compare_tree(p, tree, old.source.path, "/", Phase::ComparingPublished);
    Source parent;
    if (r.ok) r = pin_parent(old.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    return erase(p, tree, old.source.path, false, "/", &parent.version);
}

Result resume_removal(Progress &p, TransferLog &log, LogItem &item) {
    if (item.plan->split_tail) return remove_split_source(p, log, item);
    if (item.plan->local_merge(log.operation == Operation::Move)) return cleanup_local_merge(p, log, item);
    Tree tree;
    auto r = remaining_source(p, item, tree);
    if (!r.ok || tree.empty()) return r;
    auto &plan = *item.plan;
    auto dst = branch_path(item, plan.steps.front());
    p.gate = Gate::Open;
    if (p.stop) return cancelled();
    // A crash can precede the final merge directory flush even when all
    // individual branches are acknowledged. Sync the pinned containers too.
    p.phase = Phase::Syncing;
    for (auto it = plan.steps.rbegin(); it != plan.steps.rend(); ++it) {
        if (!it->folder.filesystem) continue;
        if (p.stop) return cancelled();
        r = sync_folder(branch_path(item, *it), it->folder);
        if (!r.ok) return r;
    }
    r = sync_folder(plan.destination_parent.path, plan.destination_parent.version);
    if (!r.ok) return r;
    r = compare_tree(p, tree, item.source.path, dst, Phase::ComparingPublished);
    Source parent;
    if (r.ok) r = pin_parent(item.source.path, parent, plan.source_parent.version);
    if (!r.ok) return r;
    log.current = &item;
    return erase(p, tree, item.source.path, false, dst, &parent.version, false, nullptr, &plan.destination_parent.version);
}

// Derive receipts only from pre-publication versions, never from a fresh
// snapshot. A retained move must guard both copies when undone.
Receipts confirmed(const TransferLog &log, bool &irreversible) {
    Receipts receipts;
    std::map<std::string, std::shared_ptr<Receipt>> split_folders;
    for (const auto &item : log.items) {
        auto &plan = *item.plan;
        const bool moving = log.operation == Operation::Move;
        const bool local = plan.local_merge(moving);
        const auto &removal = plan.split_tail ? log.items[log.split - 1] : item;
        const bool removed = removal.removing && !removal.remaining;
        std::map<size_t, std::shared_ptr<Receipt>> folders;
        for (const auto &s : plan.steps) {
            const auto &root = plan.tree[s.index];
            if (s.folder.filesystem && !(plan.split_tail && root.shared_parent) &&
                (local && !plan.split_origin ? s.cleanup == Cleanup::Removed : removed)) {
                auto folder = std::make_shared<Receipt>();
                folder->original = item.source.path + root.suffix;
                folder->original_parent = plan.source_parent.version;
                folder->folder_mode = root.st.st_mode & 0777;
                if (s.index) {
                    if (folders.count(root.parent)) folder->container = folders.at(root.parent);
                    else folder->original_parent = plan.tree[root.parent].source;
                }
                folders.emplace(s.index, folder);
            }
            if (s.protected_target) {
                // Receipts run backwards: vacate the publication before
                // restoring its predecessor. Both moves are no-clobber.
                auto backup = std::make_shared<Receipt>();
                backup->published = s.backup;
                backup->original = item.target + root.suffix;
                backup->parent = backup->original_parent = plan.tree[root.parent].staged;
                Entry entry{};
                entry.source = s.replace;
                entry.st.st_mode = S_IFREG;
                entry.st.st_nlink = s.target_links;
                backup->tree.push_back(entry);
                receipts.push_back(std::move(backup));
            }
            if (!s.done) continue;
            auto path = branch_path(item, s);
            if (root.shared_parent) {
                // A staged publication may contain both new containers and
                // complete branches. Undo branches first, then remove only
                // empty containers that this publication actually created.
                for (size_t i = s.index; i < s.end;) {
                    const auto &e = plan.tree[i];
                    auto part = std::make_shared<Receipt>();
                    part->published = path + e.suffix.substr(root.suffix.size());
                    part->parent = i ? plan.tree[e.parent].staged : plan.destination_parent.version;
                    part->empty_container = e.shared_parent;
                    if (!e.shared_parent && moving) {
                        part->original = item.source.path + e.suffix;
                        part->original_parent = plan.tree[e.parent].source;
                        part->retained = !removed;
                    }
                    size_t end = i + 1;
                    if (!e.shared_parent) while (end < s.end && plan.tree[end].parent >= i) ++end;
                    for (size_t j = i; j < end; ++j) {
                        auto &child = part->tree.emplace_back(plan.tree[j]);
                        child.suffix.erase(0, e.suffix.size());
                        child.merged_suffix.clear();
                        child.parent = j == i ? 0 : child.parent - i;
                        child.first = child.staged_owner = j - i;
                        std::swap(child.source, child.staged);
                    }
                    receipts.push_back(std::move(part));
                    i = end;
                }
                continue;
            }
            if (s.replace.filesystem && !s.protected_target) {
                irreversible = true;
                receipts.erase(std::remove_if(receipts.begin(), receipts.end(), [&](auto &r) {
                    return r->published == path;
                }), receipts.end());
                continue;
            }
            auto r = std::make_shared<Receipt>();
            r->published = path;
            r->parent = s.index ? plan.tree[root.parent].staged : plan.destination_parent.version;
            if (moving) {
                r->original = item.source.path + root.suffix;
                r->original_parent = s.index ? plan.tree[root.parent].source : plan.source_parent.version;
                r->retained = !local && !removed;
                if (s.index && folders.count(root.parent)) r->container = folders.at(root.parent);
            }
            for (size_t i = s.index; i < s.end; ++i) {
                auto &e = r->tree.emplace_back(plan.tree[i]);
                e.suffix.erase(0, root.suffix.size());
                e.merged_suffix.clear();
                e.parent = i == s.index ? 0 : e.parent - s.index;
                e.first = e.staged_owner = i - s.index;
                std::swap(e.source, e.staged);
            }
            receipts.push_back(std::move(r));
        }
        if (plan.continuation && moving) {
            std::map<std::string, std::shared_ptr<Receipt>> restored;
            for (auto &[index, folder] : folders) restored.emplace(folder->original, folder);
            for (auto &receipt : receipts) if (!receipt->original.empty() && !receipt->container) {
                auto it = restored.find(parent_of(receipt->original));
                if (it != restored.end()) receipt->container = it->second;
            }
        }
        if (plan.split_origin || plan.split_tail) {
            for (auto &[index, folder] : folders) split_folders.emplace(folder->original, folder);
        } else for (auto it = folders.rbegin(); it != folders.rend(); ++it) receipts.push_back(it->second);
    }
    // A newly staged continuation can contain shared ancestors. Restore
    // those once, before either volume's children, in reverse receipt order.
    for (auto it = split_folders.rbegin(); it != split_folders.rend(); ++it) receipts.push_back(it->second);
    if (!split_folders.empty()) for (auto &receipt : receipts) {
        if (receipt->original.empty() || receipt->container) continue;
        auto it = split_folders.find(parent_of(receipt->original));
        if (it != split_folders.end()) receipt->container = it->second;
    }
    return receipts;
}

// Only a durable publication with a completed move (including source
// removal) may own hits. Never infer a destination from the preview name.
std::shared_ptr<PositionProject> published_positions(const TransferLog &log, std::string *conflict = nullptr) {
    if (!log.manifest || log.manifest->hits.empty() || log.error) return {};
    auto project = std::make_shared<PositionProject>();
    std::vector<size_t> indices(log.items.size(), log.items.size());
    for (size_t i = 0; i < log.items.size(); ++i) {
        const auto &item = log.items[i];
        const auto &plan = *item.plan;
        if (item.skipped || pending_item(log, item) || plan.steps.size() != 1 || plan.tree.size() != 1) continue;
        const auto &step = plan.steps.front();
        if (publication_state(step) != PublicationState::Confirmed || step.published_name.empty() ||
            step.replace.filesystem || !plan.tree.front().staged.filesystem) continue;
        const auto path = branch_path(item, step);
        const auto &published = plan.tree.front().staged;
        Source parent;
        struct stat st{};
        if (!same(item.source.version, plan.tree.front().source) ||
            !pin_parent(path, parent, plan.destination_parent.version).ok ||
            lstat(path.c_str(), &st) || !S_ISREG(st.st_mode) || !check(path, published).ok) {
            // Recovery can still offer other completed documents. Promotion
            // must keep the journal until every receipt has been accounted for.
            if (conflict) *conflict = path;
            continue;
        }
        indices[i] = project->documents.size();
        project->documents.push_back({{path, published}, plan.destination_parent.version});
    }
    for (auto hit : log.manifest->hits) {
        hit.document = indices.at(hit.document);
        if (hit.document < project->documents.size()) {
            hit.expected = project->documents[hit.document].file.version;
            project->hits.push_back(std::move(hit));
        }
    }
    return project->hits.empty() ? nullptr : project;
}

Result promote(TransferLog &log, bool discard, bool rollback = false) {
    auto &groups = log.owner->groups;
    if (!discard) {
        bool irreversible = false;
        auto receipts = confirmed(log, irreversible);
        if (irreversible) groups.clear();
        if (!receipts.empty()) {
            std::string changed;
            auto project = rollback ? nullptr : published_positions(log, &changed);
            if (!changed.empty()) return fail(EAGAIN, tr("Published document changed: ", "Opublikowany dokument zmieniony: ") + encode_path(changed));
            if (project) {
                if (receipts.size() != project->documents.size()) return fail(EAGAIN, tr("Incomplete project receipts", "Niepełne potwierdzenia projektu"));
                for (size_t i = 0; i < receipts.size(); ++i) {
                    const auto &doc = project->documents[i];
                    const auto &receipt = *receipts[i];
                    if (receipt.published != doc.file.path || receipt.tree.size() != 1 ||
                        !same(receipt.tree.front().source, doc.file.version) || !same_object(receipt.parent, doc.parent))
                        return fail(EAGAIN, tr("Project receipt mismatch", "Niezgodne potwierdzenie projektu"));
                }
            }
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({log.id, log.revision, {}, std::move(receipts)});
            if (project) groups.back().hits = std::move(project->hits);
        }
    }
    const auto promoted = log.id;
    log.id = 0;
    auto r = log.owner->save();
    if (!r.ok) log.error = r.error;
    else if (!groups.empty() && groups.back().id == promoted && !groups.back().hits.empty())
        r.positions = groups.back().describe().positions;
    return r;
}

bool unstarted(const LogItem &item) {
    return !item.plan->split_origin && !item.plan->split_tail && !item.plan->subset && !item.plan->continuation &&
        !item.removing && !item.skipped && std::none_of(item.plan->steps.begin(), item.plan->steps.end(),
        [](const auto &s) { return s.done || s.skipped || s.sync_failed || !s.published_name.empty() ||
                                  !s.backup.empty() || s.cleanup != Cleanup::Pending ||
                                  !s.temporary.empty() || s.mutation || s.ready || !s.scratch.empty(); });
}

// A permission repair can advance an individual file's change counter in
// a partially merged folder. Never rebuild the tree or its publication
// decisions. Only refresh untouched, independent regular files in place.
Result merge_changes(Progress &p, LogItem &item, const std::vector<Source> *approved = nullptr) {
    auto &plan = *item.plan;
    if (item.removing || plan.steps.empty() || (!plan.split_tail && !plan.steps.front().folder.filesystem)) return ok();
    std::vector<Source> observed;
    for (const auto &s : plan.steps) {
        if (s.folder.filesystem || s.done || s.skipped || !s.temporary.empty() || !s.published_name.empty()) continue;
        for (size_t i = s.index; i < s.end; ++i) {
            if (p.stop) return cancelled();
            auto &entry = plan.tree[i];
            if (!S_ISREG(entry.st.st_mode) || entry.st.st_nlink != 1) continue;
            auto path = item.source.path + entry.suffix;
            file_version_t actual{};
            if (szpont_lversion(path.c_str(), &actual)) return fail(errno, tr("inspect merge source", "kontrola źródła scalania"));
            if (same(actual, entry.source)) continue;
            if (!same_object(actual, entry.source)) return fail(EAGAIN, tr("merge source replaced", "źródło scalania podmienione"));
            if (approved) {
                auto n = observed.size();
                if (n >= approved->size() || (*approved)[n].path != path || !same((*approved)[n].version, actual))
                    return fail(EAGAIN, tr("recheck merge changes", "sprawdź zmiany scalania ponownie"));
                struct stat st{};
                if (lstat(path.c_str(), &st)) return fail(errno, tr("inspect merge document", "kontrola dokumentu scalania"));
                if (!S_ISREG(st.st_mode) || st.st_nlink != 1 || st.st_ino != actual.inode || !check(path, actual).ok)
                    return fail(EAGAIN, tr("merge document changed", "dokument scalania zmieniony"));
                entry.st = st;
                entry.source = actual;
            }
            observed.push_back({path, actual});
        }
    }
    if (approved && observed.size() != approved->size()) return fail(EAGAIN, tr("merge plan changed", "plan scalania zmieniony"));
    if (!approved) item.changed_leaves = std::move(observed);
    return ok();
}

// Inspect without changing the durable source binding. A chmod can change
// the version counter too. A fresh tree must be explicitly selected and
// validated again under the journal lock before replacing that binding.
Result review_pending(Progress &p, TransferLog &log, LogItem &item) {
    auto &plan = *item.plan;
    if (unstarted(item)) {
        Source parent;
        auto r = pin_parent(item.source.path, parent, plan.source_parent.version);
        if (!r.ok) return r;
        file_version_t actual{};
        if (szpont_lversion(item.source.path.c_str(), &actual)) return fail(errno, tr("inspect source", "kontrola źródła"));
        if (!plan.tree.empty() && same(actual, item.source.version)) {
            r = validate(p, plan.tree, item.source.path, false);
            if (!r.ok && r.error != EAGAIN) return r;
        }
        if (!same(actual, item.source.version) || plan.tree.empty() || !r.ok) {
            if (log.manifest && !log.manifest->hits.empty()) return position_conflict(item.source.path);
            if (log.manifest) return fail(EAGAIN, tr("collection source changed", "źródło kolekcji zmienione"));
            auto candidate = std::make_shared<TransferPlan>();
            candidate->source_parent = parent;
            candidate->destination_parent = plan.destination_parent;
            r = snapshot(p, candidate->tree, item.source.path);
            if (!r.ok) return r;
            if (!same(actual, candidate->tree.front().source)) return fail(EAGAIN, tr("source changed during review", "źródło zmienione podczas przeglądu"));
            if (!same(actual, item.source.version) || !plan.tree.empty()) {
                item.replacement = std::move(candidate);
                return fail(EAGAIN, tr("source changed or previously unidentified · select to accept current contents", "źródło zmienione lub wcześniej nierozpoznane · zaznacz, aby przyjąć bieżącą zawartość"));
            }
            plan = std::move(*candidate);
        }
    }
    if (log.manifest && unstarted(item) && manifest_parent(*log.manifest, item.target).path != parent_of(item.target))
        return ok(); // The journaled parent will be created on resume.
    auto r = reconcile(p, log, item, false, true);
    if (!log.manifest && r.error == EAGAIN && !unstarted(item)) {
        auto checked = merge_changes(p, item);
        if (!checked.ok) return checked;
        if (!item.changed_leaves.empty()) return fail(EAGAIN, tr("pending merge files changed · select to accept", "zmienione pliki oczekujące na scalenie · zaznacz, aby przyjąć"));
    }
    if (r.ok && pending_item(log, item)) {
        if (needs_removal(log, item)) r = writable_folder(item.plan->source_parent.path);
        else r = transfer_access(p, item, log.operation == Operation::Move);
    }
    return r;
}

bool can_split(const TransferLog &log, const LogItem &item) {
    const auto &plan = *item.plan;
    return !log.split && !log.project && log.operation != Operation::Duplicate && log.items.size() < 32768 &&
        !plan.subset && !plan.continuation && !item.skipped && !item.removing && !plan.steps.empty() &&
        plan.steps.front().folder.filesystem && plan.unfinished() && !unstarted(item) &&
        std::none_of(plan.steps.begin(), plan.steps.end(), [](const auto &s) {
            return s.cleanup != Cleanup::Pending || (!s.done && !s.backup.empty());
        });
}

// Admission is a journal transition, not a publication. The next Resume
// revalidates the reviewed names, capacity and both destination identities.
Result split_merge(Progress &p, TransferLog &log, size_t index, const Request &request,
                   const PendingTransfer &choice) {
    auto &old = log.items[index];
    if (choice.target != old.target || !request.directory.filesystem) return fail(EAGAIN, tr("Recheck merge selection", "Sprawdź ponownie wybór scalania"));
    if (!choice.changed_leaves.empty()) {
        auto r = merge_changes(p, old, &choice.changed_leaves);
        if (!r.ok) return r;
    }
    auto r = reconcile(p, log, old);
    if (!r.ok) return r;
    if (!can_split(log, old)) return fail(EAGAIN, tr("Publication changed; recheck the transfer", "Publikacja zmieniona; sprawdź transfer"));
    TransferLog preview;
    auto &tail = preview.items.emplace_back();
    tail.source = old.source;
    tail.target = request.destination + (request.destination == "/" ? "" : "/") +
                  old.source.path.substr(old.source.path.rfind('/') + 1);
    if (!fits(tail.target) || reserved_trash_path(tail.target) ||
        same_object(request.directory, old.plan->destination_parent.version)) return fail(EINVAL, tr("Choose another folder", "Wybierz inny katalog"));
    for (const auto &item : log.items) {
        if (inside(tail.target, item.source.path) || inside(item.source.path, tail.target) ||
            inside(tail.target, item.target) || inside(item.target, tail.target))
            return fail(EINVAL, tr("Destination overlaps this transfer", "Cel pokrywa się z tym transferem"));
    }
    auto &plan = *tail.plan;
    plan.split_tail = true;
    plan.source_parent = old.plan->source_parent;
    r = pin_parent(tail.target, plan.destination_parent, request.directory);
    if (!r.ok) return r;
    if (!project_remaining(*old.plan, plan, false)) return fail(EAGAIN, tr("Recheck pending publications", "Sprawdź oczekujące publikacje"));
    Request review{Operation::Copy, {}, request.destination, {}, request.directory};
    review.preserve_conflicts = true;
    review.sources.push_back(tail.source);
    review.resume.push_back(tail.plan);
    r = plan_collection(p, review, preview, true);
    if (!r.ok) return r;
    if (tail.skipped || !plan.unfinished()) return fail(EINVAL, tr("No branches selected for continuation", "Nie wybrano gałęzi do kontynuacji"));
    preview.operation = log.operation;
    auto checked = guard_boot(preview, true);
    if (!checked.ok) return checked;
    // Recheck after interactive decisions. Only verified journal-owned
    // staging can be retired; never carry its inode or name across volumes.
    checked = reconcile(p, log, old);
    if (!checked.ok) return checked;
    if (!project_remaining(*old.plan, plan, true)) return fail(EAGAIN, tr("Recheck pending branches", "Sprawdź oczekujące gałęzie"));
    if (p.stop) return cancelled();
    log.split = index + 1;
    log.batch = true;
    old.plan->split_origin = true;
    if (preview.boot_cookie) log.boot_cookie = preview.boot_cookie;
    log.items.push_back(std::move(tail));
    checked = checkpoint(log);
    if (!checked.ok) return checked;
    r.report.push_back(tr("Continuation saved. Resume to publish only the pending branches.", "Zapisano kontynuację. Wznów, aby opublikować tylko oczekujące gałęzie."));
    return r;
}

// A saved split is also the retirement intent for the old staged prefix.
// At most one unlink can be ahead of the journal. Reconstruct its exact
// parent/link deltas before validating the next name, including on restart.
Result retire_split_stage(Progress &p, TransferLog &log) {
    auto &old = log.items[log.split - 1];
    auto &tree = old.plan->tree;
    for (auto &s : old.plan->steps) {
        if (s.done || !s.ready) continue;
        const auto &root = tree[s.index];
        const auto &folder = tree[root.parent].staged;
        Source parent;
        auto r = pin_parent(s.temporary, parent, folder);
        if (!r.ok) return r;
        while (s.ready) {
            if (p.stop) return cancelled();
            const bool scratch = !s.scratch.empty();
            size_t i = s.index + s.ready - !scratch;
            auto &e = tree[i];
            auto path = scratch ? s.scratch : s.temporary + e.suffix.substr(root.suffix.size());
            bool nested = !scratch && i != s.index;
            auto &container = tree[e.parent].staged;
            const auto epoch = szpont_tree_epoch();
            Source pinned;
            r = pin_parent(path, pinned, nested ? container : folder);
            if (!r.ok) return r;
            file_version_t actual{};
            if (!szpont_lversion(path.c_str(), &actual)) {
                if (!same(actual, e.staged) || (nested && !same(container, pinned.version)))
                    return fail(EAGAIN, tr("Temporary branch changed; recheck staging", "Gałąź tymczasowa zmieniona; sprawdź przygotowanie"));
                if (szpont_publish_tree(path.c_str(), nullptr, &e.staged, &pinned.version, epoch))
                    return fail(errno, tr("Retire temporary branch", "Usuń gałąź tymczasową"));
            } else if (errno != ENOENT) return fail(errno, tr("Inspect temporary branch", "Sprawdź gałąź tymczasową"));
            if (nested) ++container.changes;
            r = sync_folder(pinned.path, pinned.version);
            if (!r.ok) return r;
            if (S_ISREG(e.st.st_mode) && e.st.st_nlink > 1) {
                advance_copies(log, e, e.staged);
                for (size_t j = s.index; j < i; ++j)
                    if (same(tree[j].staged, e.staged)) ++tree[j].staged.changes;
            }
            e.staged = {};
            e.staged_owner = i;
            if (scratch) s.scratch.clear();
            else --s.ready;
            s.finalized = 0;
            if (!s.ready) s.temporary.clear();
            r = checkpoint(log);
            if (!r.ok) return r;
        }
    }
    return ok();
}

Result recovery_report(TransferLog &log, Result r, const std::set<const LogStep *> &published = {}) {
    r.project_recovery = log.project;
    r.recovery = {log.id, log.revision, 0, log.project ? tr("Project", "Projekt") : log.operation == Operation::Move ? tr("Move", "Przenieś") : tr("Copy", "Kopiuj")};
    r.recovery.positions = published_positions(log);
    if (!r.ok) r.report.insert(r.report.begin(), (r.conflict ? tr("Conflict: ", "Konflikt: ") : "") + r.detail);
    r.detail = tr("Interrupted transfer · ", "Przerwany transfer · ") + r.recovery.label;
    for (const auto &item : log.items) {
        if (item.skipped) {
            r.report.push_back(tr("Skipped: ", "Pominięto: ") + encode_path(item.source.path));
            continue;
        }
        auto &plan = *item.plan;
        const bool split = can_split(log, item);
        if ((log.batch || split) && pending_item(log, item)) {
            PendingTransfer row{item.source, item.target, item.issue};
            row.split_merge = split;
            row.redirectable = !log.manifest && (split || (log.operation != Operation::Duplicate && unstarted(item) && !plan.split_tail));
            row.selected = r.ok && row.issue.empty();
            row.replacement = item.replacement;
            row.changed_leaves = item.changed_leaves;
            row.changed = row.replacement || !row.changed_leaves.empty();
            if (row.replacement) row.source.version = row.replacement->tree.front().source;
            for (const auto &leaf : row.changed_leaves) r.report.push_back(tr("Changed: ", "Zmieniono: ") + encode_path(leaf.path));
            if (row.issue.empty() && plan.deferred) row.issue = plan.deferred == ENOSPC ?
                tr("Deferred by selection", "Odłożono zgodnie z wyborem") : error_text(plan.deferred);
            r.pending_transfers.push_back(std::move(row));
        }
        r.report.push_back(encode_path(item.source.path) + " → " + encode_path(item.target));
        if (plan.split_origin) r.report.push_back(tr("Pending branches redirected to ", "Oczekujące gałęzie przekierowano do ") + encode_path(log.items.back().target));
        if (plan.split_tail) r.report.push_back(tr("Continuation of ", "Kontynuacja ") + encode_path(log.items[log.split - 1].target));
        if (plan.continuation && plan.steps.empty()) {
            std::set<std::string> shared;
            for (const auto &e : log.items.front().plan->tree) if (e.shared_parent) shared.insert(e.suffix);
            for (const auto &e : plan.tree) if (!shared.count(e.suffix) && shared.count(plan.tree[e.parent].suffix))
                r.report.push_back(tr("Deferred: ", "Odłożono: ") + encode_path(e.suffix));
        }
        if (plan.steps.empty()) r.report.push_back(tr("Not started", "Nie rozpoczęto"));
        for (auto &s : plan.steps) {
            if (plan.split_origin && !s.done && !s.skipped && !s.folder.filesystem) {
                if (s.ready) r.report.push_back(tr("Staged for cleanup: ", "Przygotowano do usunięcia: ") + encode_path(s.temporary));
                continue;
            }
            if (s.folder.filesystem) {
                if (s.cleanup == Cleanup::Removed) ++r.recovery.count;
                continue;
            }
            if (s.review_target) {
                r.recovery_review = !log.project;
                r.report.push_back((log.project ? tr("Free the project name before resuming: ", "Przed wznowieniem zwolnij nazwę projektu: ") :
                    tr("Destination changed; review before continuing: ", "Cel zmieniony; sprawdź przed kontynuacją: ")) + item.target + plan.tree[s.index].suffix);
            }
            if (s.protected_target) {
                ++r.recovery.count;
                r.report.push_back(tr("Protected document: ", "Chroniony dokument: ") + encode_path(s.backup));
            }
            if (s.done && (!s.replace.filesystem || s.protected_target)) ++r.recovery.count;
            auto state = published.count(&s) ? PublicationState::NeedsSync : publication_state(s);
            r.report.push_back(Message(state == PublicationState::NeedsSync ? tr("Sync required: ", "Wymagana synchronizacja: ") :
                state == PublicationState::Ambiguous ? tr("Unconfirmed: ", "Niepotwierdzone: ") : s.done ? tr("Published: ", "Opublikowano: ") :
                s.skipped ? tr("Skipped: ", "Pominięto: ") : tr("Pending: ", "Oczekuje: ")) + branch_path(item, s));
            if (state == PublicationState::NeedsSync) continue;
            if (!s.done && s.ready) r.report.push_back(tr("Staged: ", "Przygotowano: ") + std::to_string(s.ready) + "/" + std::to_string(s.end - s.index));
            if (!s.done && !s.temporary.empty()) r.report.push_back(tr("Temporary path: ", "Ścieżka tymczasowa: ") + s.temporary);
            if (!s.scratch.empty()) r.report.push_back(tr("Temporary document: ", "Dokument tymczasowy: ") + s.scratch);
            if ((split || plan.split_tail) && !s.done && !s.skipped) {
                for (size_t i = s.index; i < s.end; ++i)
                    r.report.push_back(Message(i - s.index < s.ready ? tr("  staged ", "  przygotowano ") : "  + ") +
                        encode_path(plan.tree[i].suffix) + " · " + std::to_string(payload(plan.tree[i])) + " B");
            }
        }
        if (needs_removal(log, item)) {
            const auto remaining = item.removing ? item.remaining : plan.tree.size();
            r.report.push_back(tr("Verify published data before source removal: ", "Sprawdź publikację przed usunięciem źródła: ") + std::to_string(remaining) +
                               "/" + std::to_string(plan.tree.size()) + tr(" entries left.", " wpisów pozostało."));
        }
    }
    r.report.push_back(tr("Discard removes the recovery record only. Published files stay in place.", "Odrzucenie usuwa tylko zapis odzyskiwania. Opublikowane pliki pozostaną."));
    return r;
}

// Inspect a private projection. Reconciliation may predict a committed rename,
// but only an explicit selection may acknowledge it in the durable manifest.
Result review_publications(Progress &p, TransferLog &log, Result status) {
    std::vector<PendingTransfer> rows;
    std::set<const LogStep *> published;
    for (auto &item : log.items) {
        if (p.stop) return cancelled();
        if (!pending_item(log, item)) continue;
        const auto &plan = *item.plan;
        PendingTransfer row{item.source, item.target, {}};
        auto observe = [&](const std::string &path, const file_version_t &expected, Message label) {
            file_version_t actual{};
            auto known = Session::observe(path, actual);
            if (known) row.observed.push_back({path, actual});
            else row.blocked = true;
            status.report.push_back(label + encode_path(path) + (!known ? tr(" · inaccessible", " · niedostępny") :
                !actual.filesystem ? tr(" · absent", " · brak") : same(actual, expected) ? tr(" · verified", " · sprawdzono") :
                expected.filesystem ? tr(" · changed", " · zmieniono") : tr(" · present", " · istnieje")));
        };
        observe(item.source.path, item.source.version, tr("Source: ", "Źródło: "));
        if (plan.steps.empty()) observe(item.target, {}, tr("Destination: ", "Cel: "));
        for (const auto &s : plan.steps) {
            if (p.stop) return cancelled();
            if (s.skipped) continue;
            const auto &root = plan.tree[s.index];
            if (s.index) observe(item.source.path + root.suffix, root.source, tr("Source: ", "Źródło: "));
            observe(branch_path(item, s), s.folder.filesystem ? s.folder :
                s.published_name.empty() ? s.replace : root.staged, tr("Destination: ", "Cel: "));
            if (!s.temporary.empty()) observe(s.temporary, root.staged, tr("Stage: ", "Plik przejściowy: "));
            if (!s.scratch.empty()) observe(s.scratch, plan.tree[s.index + s.ready].staged, tr("Scratch: ", "Dokument roboczy: "));
            if (!s.backup.empty()) observe(s.backup, s.replace, tr("Backup: ", "Kopia zapasowa: "));
        }
        LogItem projected = item;
        projected.plan = std::make_shared<TransferPlan>(plan);
        auto checked = !status.ok ? fail(EAGAIN, status.detail) : !log.project ? review_pending(p, log, projected) :
                       reconcile(p, log, projected, false, true);
        if (p.stop) return cancelled();
        row.split_merge = can_split(log, item);
        row.redirectable = !log.manifest && !log.project && (row.split_merge ||
            (log.operation != Operation::Duplicate && unstarted(item) && !plan.split_tail));
        row.replacement = projected.replacement;
        row.changed_leaves = std::move(projected.changed_leaves);
        row.changed = row.replacement || !row.changed_leaves.empty();
        if (row.replacement) row.source.version = row.replacement->tree.front().source;
        for (const auto &leaf : row.changed_leaves) status.report.push_back(tr("Changed: ", "Zmieniono: ") + encode_path(leaf.path));
        row.blocked |= !checked.ok && !row.changed;
        if (!checked.ok) row.issue = checked.detail;
        if (checked.ok) for (size_t i = 0; i < plan.steps.size(); ++i) {
            const auto &s = projected.plan->steps[i];
            if (s.folder.filesystem || s.skipped || plan.steps[i].done) continue;
            row.sync |= s.done;
            if (s.done) published.insert(&plan.steps[i]);
            row.clean |= !s.done && s.ready;
            row.conflict |= !s.done && !log.project && !s.protected_target && !plan.subset &&
                            (s.review_target || s.replace.filesystem);
        }
        if (row.sync) row.issue = tr("Published · confirm durability without copying", "Opublikowano · potwierdź trwałość bez kopiowania");
        else if (row.clean) row.issue = tr("Staged · resume or clean up", "Przygotowano · wznów lub posprzątaj");
        else if (checked.ok && needs_removal(log, item)) row.issue = tr("Verify before source removal", "Zweryfikuj przed usunięciem źródła");
        else if (checked.ok && plan.deferred) row.issue = tr("Deferred", "Odłożono");
        if (row.conflict) row.issue += tr(" · review destination or keep both", " · sprawdź cel lub zachowaj obie wersje");
        row.selected = checked.ok && !row.blocked && !row.conflict && !plan.deferred;
        if (row.sync && log.operation != Operation::Move && !row.observed.empty() &&
            !same(row.observed.front().version, item.source.version)) {
            row.issue += tr(" · original changed; select to confirm the published version", " · zmieniony oryginał; zaznacz, aby potwierdzić opublikowaną wersję");
            row.selected = false;
        }
        rows.push_back(std::move(row));
    }
    auto report = recovery_report(log, std::move(status), published);
    report.pending_transfers = std::move(rows);
    return report;
}

Result transfer_journal(Progress &p, Request &request, UndoJournal &journal) {
    auto &log = journal.active;
    const auto op = request.operation;
    const bool inspect = op == Operation::History;
    const bool rollback = op == Operation::Rollback;
    const bool discard = op == Operation::Discard;
    const bool resume = op == Operation::Resume || !request.resume.empty();
    const bool recovering = log.id != 0;
    if (inspect || rollback || discard || resume) {
        if (!recovering || (!inspect && (request.history_entry.id != log.id || request.history_entry.revision != log.revision)))
            return fail(EAGAIN, tr("Transfer changed; reopen Undo history", "Transfer zmieniony; otwórz historię cofania ponownie"));
    } else if (recovering) return fail(EBUSY, tr("Interrupted transfer pending; open Undo history", "Przerwany transfer oczekuje; otwórz historię cofania"));

    // Discard is purely a journal transition, even for an offline volume or
    // a path now occupied by someone else's files. Never walk those paths.
    if (discard) {
        if (!p.commit()) return cancelled();
        auto saved = promote(log, true);
        if (saved.ok) saved.detail = tr("Recovery record discarded.", "Odrzucono zapis odzyskiwania.");
        return saved;
    }

    auto pending = [&] {
        return std::any_of(log.items.begin(), log.items.end(), [&](auto &item) { return pending_item(log, item); });
    };
    auto r = ok();
    if (recovering) {
        if ((log.project || log.manifest) && request.redirected) return fail(EINVAL, tr("cannot redirect a project", "nie można przekierować projektu"));
        r = guard_boot(log, false);
        if (r.ok && log.manifest && !rollback) r = manifest_roots(*log.manifest, false);
        if (r.ok) r = reconcile_links(log, inspect);
        if (inspect && pending()) return review_publications(p, log, std::move(r));
        if (log.error) return r;
        if (!r.ok) return recovery_report(log, std::move(r));
        std::map<std::string, const PendingTransfer *> selected;
        const auto action = request.recovery_action;
        const bool maintenance = action == RecoveryAction::Sync || action == RecoveryAction::Clean;
        const bool selective = op == Operation::Resume && ((log.batch && pending()) || !request.pending_transfers.empty());
        if (selective) {
            for (auto &row : request.pending_transfers) {
                if (!row.selected) continue;
                if (row.blocked || !selected.emplace(row.source.path, &row).second)
                    return fail(EAGAIN, tr("Recheck selected publications", "Sprawdź ponownie wybrane publikacje"));
                for (const auto &name : row.observed) {
                    file_version_t actual{};
                    if (p.stop) return cancelled();
                    if (!Session::observe(name.path, actual) || !same(actual, name.version))
                        return fail(EAGAIN, tr("Changed since review: ", "Zmieniono od przeglądu: ") + encode_path(name.path));
                }
            }
            if (selected.empty()) return recovery_report(log, fail(EINVAL, tr("Select pending documents first", "Najpierw wybierz oczekujące dokumenty")));
            for (const auto &item : log.items) {
                if (!pending_item(log, item)) continue;
                auto it = selected.find(item.source.path);
                if (it == selected.end()) continue;
                const auto &row = *it->second;
                if (row.target != item.target || (action != RecoveryAction::Resume &&
                    (request.redirected || row.changed || row.observed.empty() ||
                     (action == RecoveryAction::Sync && !row.sync) ||
                     (action == RecoveryAction::Clean && !row.clean) ||
                     (action == RecoveryAction::KeepBoth && !row.conflict))))
                    return fail(EAGAIN, tr("Recheck selected publications", "Sprawdź ponownie wybrane publikacje"));
            }
            if (maintenance && !p.commit()) return cancelled();
        }
        if (log.split && !inspect && !maintenance) {
            r = retire_split_stage(p, log);
            if (!r.ok) return r;
        }
        if (selective) {
            for (size_t i = 0; i < log.items.size(); ++i) {
                auto &item = log.items[i];
                auto it = selected.find(item.source.path);
                if (it == selected.end()) continue;
                if (item.plan->split_tail && selected.size() != 1)
                    return recovery_report(log, fail(EINVAL, tr("Resume the continuation separately", "Wznów kontynuację osobno")));
                if (!request.redirected || !can_split(log, item)) continue;
                if (selected.size() != 1) return recovery_report(log, fail(EINVAL, tr("Redirect one merge at a time", "Przekieruj jedno scalanie naraz")));
                r = split_merge(p, log, i, request, *it->second);
                if (log.error) return r;
                auto report = recovery_report(log, std::move(r));
                if (report.ok) for (auto &row : report.pending_transfers) row.selected = row.target == log.items.back().target;
                return report;
            }
        }
        if (log.manifest && resume && !maintenance) {
            for (const auto &item : log.items) {
                if (!unstarted(item) || (selective && !selected.count(item.source.path))) continue;
                Source parent;
                r = pin_parent(item.source.path, parent, item.plan->source_parent.version);
                if (r.ok) r = validate(p, item.plan->tree, item.source.path, false);
                if (!r.ok) return recovery_report(log, std::move(r));
            }
            r = manifest_folders(p, log, true);
            if (!r.ok) return recovery_report(log, std::move(r));
        }
        for (auto &item : log.items) {
            if (item.skipped) continue;
            if (item.plan->continuation && !item.plan->tree.front().staged.filesystem) continue;
            if (item.plan->subset && log.items.back().plan->tree.front().staged.filesystem) {
                // Subsequent merges may change shared directory counters,
                // but never the identity or contents of a published branch.
                for (const auto &s : item.plan->steps) {
                    if (!s.done && !s.folder.filesystem) continue;
                    for (size_t i = s.index; i < (s.folder.filesystem ? s.index + 1 : s.end); ++i) {
                        if (p.stop) return cancelled();
                        const auto &e = item.plan->tree[i];
                        auto path = item.target + e.destination_suffix();
                        file_version_t actual{};
                        if (szpont_lversion(path.c_str(), &actual) ||
                            !(e.shared_parent || s.folder.filesystem ? same_object(actual, e.staged) : same(actual, e.staged)))
                            return recovery_report(log, fail(EAGAIN, tr("Published branch changed: ", "Opublikowana gałąź zmieniona: ") + encode_path(path)));
                    }
                }
                continue;
            }
            if (rollback && (unstarted(item) || (item.plan->continuation && item.plan->steps.empty()))) continue;
            if (selective && pending_item(log, item)) {
                auto it = selected.find(item.source.path);
                if (it == selected.end()) continue;
                auto &choice = *it->second;
                if (choice.target != item.target) return fail(EAGAIN, tr("Recheck transfer destinations", "Sprawdź cele transferu"));
                if (!choice.changed_leaves.empty()) {
                    r = merge_changes(p, item, &choice.changed_leaves);
                    if (!r.ok) return recovery_report(log, std::move(r));
                    if (item.plan->split_tail) {
                        // Keep the source version used for the joint removal
                        // identical to the explicitly approved projection.
                        std::map<std::string, const Entry *> updates;
                        for (auto &e : item.plan->tree) updates.emplace(e.suffix, &e);
                        for (auto &e : log.items[log.split - 1].plan->tree) {
                            auto it = updates.find(e.suffix);
                            if (it == updates.end()) continue;
                            e.source = it->second->source;
                            e.st = it->second->st;
                        }
                    }
                }
                if (choice.replacement) {
                    if (!unstarted(item) || choice.replacement->tree.empty() ||
                        !same(choice.source.version, choice.replacement->tree.front().source))
                        return fail(EAGAIN, tr("Recheck changed source", "Sprawdź zmienione źródło"));
                    item.source = choice.source;
                    item.plan = std::make_shared<TransferPlan>(*choice.replacement);
                }
                auto &plan = *item.plan;
                if (request.redirected) {
                    if (!unstarted(item)) return fail(EAGAIN, tr("Recheck branch publication state", "Sprawdź stan publikacji gałęzi"));
                    auto dst = request.destination + (request.destination == "/" ? "" : "/") +
                               item.source.path.substr(item.source.path.find_last_of('/') + 1);
                    if (!fits(dst) || reserved_trash_path(dst) || std::any_of(log.items.begin(), log.items.end(),
                        [&](const auto &other) { return inside(request.destination, other.source.path); }))
                        return fail(EINVAL, tr("Invalid destination for selection", "Błędny cel dla zaznaczenia"));
                    r = pin_parent(dst, plan.destination_parent, request.directory);
                    if (!r.ok) return r;
                    item.target = dst;
                    plan.steps.clear();
                }
                if (plan.tree.empty()) {
                    Source parent;
                    r = pin_parent(item.source.path, parent, plan.source_parent.version);
                    if (r.ok) r = check(item.source.path, item.source.version);
                    if (r.ok) r = snapshot(p, plan.tree, item.source.path);
                    if (!r.ok) return recovery_report(log, std::move(r));
                    plan.source_parent = parent;
                }
                plan.deferred = 0;
            }
            auto checked = reconcile(p, log, item, rollback);
            if (!checked.ok) {
                checked.detail += ": " + item.source.path + " → " + item.target;
                return recovery_report(log, std::move(checked));
            }
            if (selective && selected.count(item.source.path) && !item.plan->split_origin) {
                auto &plan = *item.plan;
                if (action == RecoveryAction::Clean) {
                    checked = validate_source(p, plan, item.source.path, log.operation == Operation::Move);
                    if (!checked.ok) return checked;
                    for (auto &step : plan.steps) {
                        if (!step.ready || step.done || step.skipped) continue;
                        checked = abandon_stage(p, log, plan, step, item.source.path + plan.tree[step.index].suffix);
                        if (!checked.ok) return checked;
                    }
                } else if (action == RecoveryAction::KeepBoth) {
                    for (auto &step : plan.steps) {
                        if (step.done || step.skipped || step.folder.filesystem || step.protected_target ||
                            (!step.review_target && !step.replace.filesystem)) continue;
                        step.replace = {};
                        step.reclaim_sectors = step.target_links = 0;
                        step.review_target = false;
                        step.naming = Naming::Alternate;
                    }
                }
            }
            if (rollback && item.removing && item.remaining && (item.plan->split_origin || item.remaining < item.plan->tree.size()))
                return fail(EAGAIN, tr("Partial source removal; resume before undo", "Źródło częściowo usunięte; wznów przed cofnięciem"));
        }
        if (!rollback && activate_branches(log)) {
            r = checkpoint(log);
            return recovery_report(log, std::move(r));
        }
        // Acknowledgements must survive even if no copy worker runs (for
        // example, only one of several pending barriers was selected).
        if (selective && pending() && (maintenance || std::any_of(selected.begin(), selected.end(),
            [](const auto &entry) { return entry.second->sync; }))) {
            if (request.redirected) return fail(EAGAIN, tr("Confirm sync before redirecting", "Potwierdź trwałość przed zmianą celu"));
            r = checkpoint(log);
            if (!r.ok) return r;
            if (maintenance) return review_publications(p, log, ok());
        }
        // Reconciliation may have confirmed an ambiguous rename.
        log.copies.clear();
        for (auto &item : log.items)
            for (auto &s : item.plan->steps) index_copies(log, item, s);
        if (rollback || !pending()) {
            if (!p.commit()) return cancelled();
            if (rollback && log.manifest) {
                r = abandon_manifest_folder(log);
                if (!r.ok) return r;
            }
            if (rollback) for (auto &item : log.items) for (auto &s : item.plan->steps) {
                r = abandon_stage(p, log, *item.plan, s);
                if (!r.ok) return r;
            }
            auto id = log.id;
            r = promote(log, false, rollback);
            if (!r.ok) return r;
            r.detail = tr("Transfer recorded.", "Zapisano transfer.");
            // Publish the transition first. Even a crash in undo can never
            // make the original transfer runnable again.
            if (rollback && !journal.groups.empty() && journal.groups.back().id == id) {
                auto &group = journal.groups.back();
                r = undo_group(p, group.transfers);
                group.transfers = std::move(r.receipts);
                if (group.transfers.empty()) journal.groups.pop_back();
                else ++group.revision;
                auto saved = journal.save();
                if (!saved.ok) { log.error = saved.error; return saved; }
            }
            return r;
        }
        if (maintenance) return fail(EAGAIN, tr("Recheck selected publications", "Sprawdź ponownie wybrane publikacje"));
        p.log = &log;
        Request next{log.operation, {}, {}};
        next.manifest = log.manifest;
        std::vector<LogItem *> removals;
        for (auto &item : log.items) {
            next.protected_sources.push_back(item.source.path);
            if (item.plan->has_publications())
                next.protected_sources.push_back(branch_path(item, item.plan->steps.front()));
            if (!pending_item(log, item) || (selective && !selected.count(item.source.path))) continue;
            if (needs_removal(log, item)) {
                removals.push_back(&item);
                continue;
            }
            auto &plan = *item.plan;
            if (plan.split_tail) {
                // Publication is always staged, even if the new destination
                // is on the source volume. Removal spans both manifests.
                next.operation = Operation::Copy;
                next.preserve_conflicts = true;
            }
            if (request.redirected && !selective) {
                if (!unstarted(item))
                    return fail(EAGAIN, tr("cannot redirect a staged or partially published transfer", "nie można przekierować przygotowanego lub częściowo opublikowanego transferu"));
                item.target = request.destination;
                if (log.batch) item.target += (item.target == "/" ? "" : "/") +
                    item.source.path.substr(item.source.path.find_last_of('/') + 1);
                plan.steps.clear();
                r = pin_parent(item.target, plan.destination_parent, request.directory);
                if (!r.ok) return r;
                log.operation = next.operation = request.operation;
            }
            if (!log.manifest && !next.sources.empty() && next.destination != plan.destination_parent.path)
                return recovery_report(log, fail(EINVAL, tr("Select one destination folder at a time", "Wybierz jeden katalog docelowy naraz")));
            next.directory = log.manifest ? log.manifest->destination.version : plan.destination_parent.version;
            next.destination = log.manifest ? log.manifest->destination.path : log.batch ? plan.destination_parent.path : item.target;
            if (log.batch) next.sources.push_back(item.source);
            else { next.source = item.source.path; next.version = item.source.version; }
            next.resume.push_back(plan.steps.empty() && !plan.continuation ? nullptr : item.plan);
        }
        if (!next.sources.empty()) {
            auto checked = plan_collection(p, next, log, true);
            if (!checked.ok) return recovery_report(log, std::move(checked));
        }
        if (request.redirected || selective) {
            r = guard_boot(log, true);
            if (!r.ok) return r;
        }
        for (auto item : removals) {
            r = resume_removal(p, log, *item);
            if (!r.ok) return log.error ? r : recovery_report(log, std::move(r));
            r.published = true;
        }
        if (!next.resume.empty()) {
            p.count = next.sources.size();
            r = execute(p, next);
            if (next.preserve_conflicts && log.operation == Operation::Move) {
                r.published_paths.clear();
                r.source_retained = true;
                auto &tail = log.items.back();
                if (r.ok && needs_removal(log, tail)) {
                    auto removed = resume_removal(p, log, tail);
                    if (!removed.ok) return log.error ? removed : recovery_report(log, std::move(removed));
                    r.source_retained = false;
                }
            }
        }
    } else {
        r = begin_transfer(p, request, log);
        if (!r.ok && log.revision && !log.error) return recovery_report(log, std::move(r));
        if (!r.ok) return r;
        p.log = &log;
        r = execute(p, request);
    }
    p.log = nullptr;
    if (!log.error && !r.cleanup_failed && !r.sync_failed && r.ok && activate_branches(log)) {
        auto saved = checkpoint(log);
        if (!saved.ok) return saved;
    }
    r.receipts.clear();
    if (log.batch || can_split(log, log.items.front())) r.remaining.reset(); // Rebuild selection from durable states.
    if (r.remaining) {
        r.remaining->history_entry = {log.id, log.revision, 0, {}};
        // A retained move is still pending even if the per-attempt result
        // already counts its destination as published.
        for (const auto &item : log.items)
            if (needs_removal(log, item)) r.remaining->can_redirect = false;
    }
    // Failed writes (including late fsync errors) leave the last on-disk
    // envelope authoritative. Never follow them with a speculative save.
    if (log.error || r.sync_failed || r.cleanup_failed || (r.error && (r.published || r.error != EEXIST)) || pending()) {
        const bool subset = r.ok && (log.items.front().plan->subset || (!recovering &&
            std::any_of(request.held.begin(), request.held.end(), [](bool held) { return held; })));
        if (!recovering && !log.batch && !r.published && r.error == EEXIST && !r.cleanup_failed && !log.error &&
            !log.items.front().plan->local_merge(log.operation == Operation::Move) &&
            (!log.project || !log.items.front().plan->steps.front().ready)) {
            auto saved = promote(log, true);
            if (!saved.ok) return saved;
            return r;
        }
        if (log.error || r.sync_failed || r.cleanup_failed) r.remaining.reset();
        if (log.error) { r.error = log.error; r.detail = tr("Transfer checkpoint failed: ", "Błąd zapisu postępu transferu: ") + error_text(log.error); }
        if (recovering && r.ok && !log.error && !r.sync_failed && !r.cleanup_failed && pending())
            return review_publications(p, log, std::move(r));
        r.ok = false;
        if (!log.error && !r.remaining && !r.cleanup_failed) {
            auto report = recovery_report(log, std::move(r));
            if (subset) report.detail = tr("Subset complete · pending in Undo history: ", "Część ukończona · oczekuje w historii cofania: ") + std::to_string(report.pending_transfers.size());
            return report;
        }
        r.report.push_back(tr("Open Undo history to review the interrupted transfer.", "Otwórz historię cofania, aby sprawdzić przerwany transfer."));
        return r;
    }
    p.phase = Phase::Syncing;
    auto saved = promote(log, false);
    r.positions = std::move(saved.positions);
    if (!saved.ok) {
        r.ok = false;
        r.error = saved.error;
        r.detail = tr("Undo history not confirmed: ", "Historia cofania niepotwierdzona: ") + saved.detail;
        r.report.push_back(r.detail);
    } else if (recovering && r.detail.empty()) r.detail = tr("Transfer complete.", "Transfer zakończony.");
    return r;
}

// SZU4 replaces the active transfer slot with a Trash batch. A completed
// step and its history mutation are published in the same atomic snapshot.
bool TrashLog::archive(Archive &a) {
    size_t n = steps.size();
    if (!a.number(id) || !id || !a.number(revision) || !revision || !a.number(cookie) ||
        !a.number(restoring) || restoring > 1 || !a.number(n) || !n || n > 32768) return false;
    if (a.reading) steps.resize(n);
    const bool mapped = !a.bytes.compare(0, 4, "SZU8");
    if (mapped) {
        std::string checked;
        if (!restoring || !a.text(base.path) || !a.version(base.version) ||
            (base.path != "/" && !decode_path(encode_path(base.path), checked))) return false;
    }
    // SZU7 stores the representatives once per contiguous group, even for
    // large batches. A zero count denotes a normal (non-duplicate) move.
    const bool legacy = a.reading && !a.bytes.compare(0, 4, "SZU4");
    DuplicateKeepers previous;
    for (auto &s : steps) {
        auto &i = s.item;
        auto &t = i.target;
        if (!a.number(s.phase) || s.phase > (mapped ? TrashPhase::Skipped : TrashPhase::Done) || !a.path(s.root) ||
            !a.path(i.source.path) || !a.version(i.source.version) || !a.version(i.source_parent)) return false;
        if (legacy) {
            Source keeper;
            if (!a.path(keeper.path, true) || !a.version(keeper.version, keeper.path.empty())) return false;
            if (!keeper.path.empty()) i.keepers = std::make_shared<std::vector<Source>>(1, keeper);
        } else {
            if (i.keepers && i.keepers->empty()) return false;
            size_t count = !i.keepers ? 0 : previous == i.keepers ? SIZE_MAX : i.keepers->size();
            if (!a.number(count)) return false;
            if (count == SIZE_MAX) {
                if (!previous) return false;
                i.keepers = previous;
            } else if (count) {
                if (count > DuplicateSearch::result_limit) return false;
                if (a.reading) i.keepers = std::make_shared<std::vector<Source>>(count);
                for (auto &keeper : *i.keepers)
                    if (!a.path(keeper.path) || !a.version(keeper.version)) return false;
            }
            previous = i.keepers;
        }
        if ((restoring && i.keepers) || !a.version(i.files, true) || !a.version(i.info, true)) return false;
        const bool planned = s.phase == TrashPhase::Planned || s.phase == TrashPhase::Skipped;
        if (mapped && (!a.path(t.mapped) || !below_base(t.mapped, base.path) || reserved_trash_path(t.mapped) ||
            inside(t.mapped, s.root) || inside(s.root, t.mapped) || s.phase == TrashPhase::Reserving)) return false;
        const auto &target = mapped ? t.mapped : t.original;
        if (restoring && (!a.path(t.original, planned) || !a.version(t.metadata, planned) || !a.text(t.ancestor.path) ||
            !a.version(t.ancestor.version, planned) || (!t.ancestor.path.empty() && t.ancestor.path != "/" && !inside(target, t.ancestor.path)) ||
            parent_of(i.source.path) != s.root + "/files")) return false;
        if (mapped && (!t.metadata.filesystem || !t.ancestor.version.filesystem ||
            (t.ancestor.path != base.path && !below_base(t.ancestor.path, base.path)) || !below_base(target, t.ancestor.path))) return false;
        if (mapped && s.phase == TrashPhase::Planned) {
            if (!a.path(s.publishing, true)) return false;
            if (!s.publishing.empty() && (!a.path(s.staging.path) || !a.version(s.staging.version) ||
                parent_of(s.staging.path) != t.ancestor.path || parent_of(s.publishing) != t.ancestor.path ||
                !below_base(target, s.publishing) || s.staging.path == s.publishing ||
                s.staging.path.compare(s.staging.path.rfind('/') + 1, 8, ".sz-dir-"))) return false;
        }
        if (planned) continue;
        if (!a.path(s.destination) || !a.version(s.parent) || !i.files.filesystem || !i.info.filesystem ||
            !a.version(s.metadata, s.phase == TrashPhase::Reserving) ||
            parent_of(s.destination) != (restoring ? parent_of(target) : s.root + "/files")) return false;
        if (mapped && s.phase == TrashPhase::Ready) {
            if (a.reading) s.transfer = std::make_shared<TransferLog>();
            if (!s.transfer || !archive_transfer(a, *s.transfer) || s.transfer->operation != Operation::Move ||
                s.transfer->batch || s.transfer->items.size() != 1 || !same(s.metadata, t.metadata)) return false;
            const auto &move = s.transfer->items.front();
            if (move.source.path != i.source.path || !same(move.source.version, i.source.version) ||
                move.target != target || !same_object(move.plan->source_parent.version, i.files) ||
                !same_object(move.plan->destination_parent.version, s.parent) || move.plan->steps.size() > 1 ||
                (!move.plan->steps.empty() && move.plan->steps.front().folder.filesystem)) return false;
        }
    }
    return true;
}

Result save_trash(UndoJournal &journal) {
    auto &log = journal.trash;
    ++log.revision;
    auto r = journal.save();
    if (!r.ok) log.error = r.error;
    return r;
}

Result TrashBatch::prepare(const Trash &trash, const std::string &destination,
                           file_version_t parent, file_version_t metadata) {
    step->root = trash.root;
    step->item.files = trash.files.version;
    step->item.info = trash.info.version;
    step->destination = destination;
    step->parent = parent;
    step->metadata = metadata;
    step->phase = metadata.filesystem ? TrashPhase::Ready : TrashPhase::Reserving;
    return save_trash(journal);
}

Result TrashBatch::create_parent(Progress &p, const Source &parent, Source &child) {
    // A sibling may own the interrupted publication of this shared prefix.
    auto &steps = journal.trash.steps;
    auto it = std::find_if(steps.begin(), steps.end(), [&](const auto &s) { return s.publishing == child.path; });
    auto &owner = it == steps.end() ? *step : *it;
    ManifestTransfer roots;
    roots.base = {parent_of(step->item.source.path), step->item.files};
    roots.destination = journal.trash.base;
    auto r = publish_planned_folder(p, roots, child.path, parent, child.version, owner.staging, owner.publishing,
                                    [&] { return save_trash(journal); });
    if (!r.ok) return r;
    p.gate = Gate::Open;
    return remember(child);
}

Result TrashBatch::remember(const Source &folder) {
    // Persist the new ancestor for every sibling still waiting for it. Never
    // adopt a pre-existing directory merely because its name now matches.
    const auto previous = step->item.target.ancestor.version;
    for (auto &s : journal.trash.steps) {
        auto &t = s.item.target;
        if (s.phase == TrashPhase::Planned && t.ancestor.path == parent_of(folder.path) &&
            same_object(t.ancestor.version, previous) &&
            below_base(t.mapped.empty() ? t.original : t.mapped, folder.path)) t.ancestor = folder;
    }
    return save_trash(journal);
}

bool volatile_step(const TrashStep &s) {
    return !persistent_volume(s.item.source.version) ||
           (!s.item.target.mapped.empty() && !persistent_volume(s.item.target.ancestor.version)) ||
           (s.item.keepers && std::any_of(s.item.keepers->begin(), s.item.keepers->end(),
               [](const Source &k) { return !persistent_volume(k.version); }));
}

Result trash_session(TrashLog &log, bool creating) {
    TransferLog guard;
    for (auto &s : log.steps) {
        if (s.phase == TrashPhase::Done || s.phase == TrashPhase::Skipped || !volatile_step(s)) continue;
        guard.items.emplace_back();
        break;
    }
    guard.boot_cookie = log.cookie;
    auto r = guard_boot(guard, creating);
    log.cookie = guard.boot_cookie;
    return r;
}

void record_trash(UndoJournal &journal, TrashStep &s) {
    auto &groups = journal.groups;
    auto &i = s.item;
    s.phase = TrashPhase::Done;
    if (!journal.trash.restoring) {
        auto id = journal.trash.id;
        if (groups.empty() || groups.back().id != id) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({id, 0, {}, {}});
        }
        auto &g = groups.back();
        ++g.revision;
        g.trash.push_back({{s.destination, i.source.version},
            {i.source.path, s.metadata, {parent_of(i.source.path), i.source_parent}}, i.files, i.info});
        return;
    }
    for (auto &g : groups) {
        auto end = std::remove_if(g.trash.begin(), g.trash.end(), [&](const auto &old) {
            return old.source.path == i.source.path && same(old.source.version, i.source.version) &&
                   same_object(old.files, i.files) && same(old.target.metadata, s.metadata);
        });
        if (end != g.trash.end()) { g.trash.erase(end, g.trash.end()); ++g.revision; }
    }
    groups.erase(std::remove_if(groups.begin(), groups.end(), [](const auto &g) {
        return g.trash.empty() && g.transfers.empty();
    }), groups.end());
}

// Only ENOENT means absent. In particular a disconnected mount, inaccessible
// parent or different generation must never be interpreted as a rename.
Result trash_slot(const std::string &path, file_version_t expected, bool &present) {
    file_version_t actual{};
    present = !szpont_lversion(path.c_str(), &actual);
    if (!present) return errno == ENOENT ? ok() : fail(errno, tr("inspect Trash operation", "kontrola operacji kosza"));
    return same(actual, expected) ? ok() : fail(EAGAIN, tr("occupied or replaced", "zajęte lub podmienione"));
}

// No lookup of the original volume: only the authenticated sidecar supplies
// the spelling. Freeze the deepest existing destination for each row.
Result preview_restore(Progress &p, Request &req) {
    auto prefix = restore_prefix(req.items);
    auto &base = req.restore_base;
    if (prefix.empty() || !base.version.filesystem || reserved_trash_path(base.path) || inside(base.path, req.destination))
        return fail(EINVAL, tr("Invalid restore base", "Błędna baza przywracania"));
    Source now;
    auto r = directories(base.path, now);
    if (!r.ok) return r;
    Trash trash{req.destination};
    r = trash.open(false, req.directory.filesystem);
    if (!r.ok) return r;
    if (!same_object(base.version, now.version) || !same_object(trash.files.version, req.directory))
        return fail(EAGAIN, tr("Folder replaced", "Podmieniono katalog"));
    for (auto &item : req.items) {
        if (p.stop) return cancelled();
        auto &t = item.target;
        auto relative = t.original.substr(prefix == "/" ? 1 : prefix.size() + 1);
        t.mapped = (base.path == "/" ? "" : base.path) + "/" + relative;
        if (!fits(t.mapped) || reserved_trash_path(t.mapped) || inside(t.mapped, trash.root) || inside(trash.root, t.mapped) ||
            parent_of(item.source.path) != trash.files.path) return fail(EINVAL, encode_path(t.mapped));
        r = directories(parent_of(t.mapped), t.ancestor, {}, false, true);
        if (!r.ok) return r;
        if (t.ancestor.version.filesystem != base.version.filesystem) return fail(EXDEV, encode_path(t.mapped));
        item.files = trash.files.version;
        item.info = trash.info.version;
    }
    r.detail = tr("Restore under: ", "Przywróć w: ") + encode_path(base.path);
    r.report.push_back(r.detail);
    r.report.push_back(tr("Original base: ", "Pierwotna baza: ") + encode_path(prefix));
    for (const auto &item : req.items)
        r.report.push_back(encode_path(item.target.original) + " → " + encode_path(item.target.mapped.substr(base.path == "/" ? 1 : base.path.size() + 1)));
    req.preview_restore = false;
    r.review = std::make_shared<Request>(std::move(req));
    return r;
}

Result mapped_transfer(Progress &p, TrashBatch &batch, const Trash &trash, const Source &parent) {
    auto &s = *batch.step;
    auto &outer = batch.journal.trash;
    auto &i = s.item;
    Request move{Operation::Move, i.source.path, i.target.mapped, i.source.version, parent.version};
    move.restore_base = outer.base;
    const bool fresh = !s.transfer;
    if (fresh) {
        s.destination = move.destination;
        s.parent = parent.version;
        s.metadata = i.target.metadata;
        s.transfer = std::make_shared<TransferLog>();
        s.phase = TrashPhase::Ready;
    }
    auto &log = *s.transfer;
    log.owner = &batch.journal;
    log.restore_base = outer.base;
    log.sidecar = {trash.metadata(i.source.path), s.metadata};
    auto r = fresh ? begin_transfer(p, move, log) : guard_boot(log, false);
    if (!r.ok) {
        if (log.error) outer.error = log.error;
        else if (fresh) { s.transfer.reset(); s.phase = TrashPhase::Planned; }
        return r;
    }
    auto &item = log.items.front();
    if (!fresh && !item.skipped) {
        r = reconcile_links(log);
        if (r.ok) r = reconcile(p, log, item);
        if (!r.ok) return r;
    }
    if (pending_item(log, item)) {
        r = manifest_fence(log);
        if (!r.ok) return r;
        p.log = &log;
        if (needs_removal(log, item)) r = resume_removal(p, log, item);
        else r = execute(p, move);
        p.log = nullptr;
        if (log.error) outer.error = log.error;
        if (!r.ok || log.error || r.cleanup_failed || r.sync_failed) return r;
    }
    if (item.skipped) { r.skipped = true; return r; }
    if (pending_item(log, item) || item.plan->steps.empty() || !item.plan->steps.front().done || item.plan->steps.front().sync_failed)
        return fail(EAGAIN, tr("Restore incomplete", "Przywracanie nieukończone"));
    s.destination = branch_path(item, item.plan->steps.front());
    // Bind the entire verified publication and vacant payload slot to the
    // sidecar unlink. ENOENT is valid after a crash following that unlink.
    for (unsigned pass = 0;; ++pass) {
        auto epoch = szpont_tree_epoch();
        r = reconcile(p, log, item);
        Source current;
        if (r.ok) r = pin_parent(log.sidecar.path, current, i.info);
        if (r.ok) r = directories(outer.base.path, current);
        if (!r.ok) return r;
        if (!same_object(current.version, outer.base.version)) return fail(EAGAIN, tr("Restore base changed", "Baza przywracania zmieniona"));
        bool present{};
        r = trash_slot(log.sidecar.path, s.metadata, present);
        if (!r.ok) return r;
        if (!present || (epoch && !szpont_publish_tree(log.sidecar.path.c_str(), nullptr, &s.metadata, nullptr, epoch))) break;
        int error = epoch ? errno : EAGAIN;
        if (pass == 7 || error != EAGAIN || epoch == szpont_tree_epoch())
            return fail(error, tr("Remove Trash metadata", "Usuwanie metadanych Kosza"));
    }
    r = sync_folder(trash.info.path, i.info);
    r.published = true;
    return r;
}

Result trash_step(Progress &p, TrashBatch &batch, bool resume, bool stop) {
    auto &s = *batch.step;
    auto &i = s.item;
    const bool restoring = batch.journal.trash.restoring;
    const auto &src = i.source;
    if (!i.target.mapped.empty()) {
        if (!resume) return ok();
        Source base;
        auto r = directories(batch.journal.trash.base.path, base);
        if (!r.ok) return r;
        if (!same_object(base.version, batch.journal.trash.base.version)) return fail(EAGAIN, tr("Restore base changed", "Baza przywracania zmieniona"));
        if (s.transfer) {
            Trash trash{s.root};
            r = trash.open(false, src.version.filesystem);
            if (!r.ok) return r;
            if (!same_object(i.files, trash.files.version) || !same_object(i.info, trash.info.version))
                return fail(EAGAIN, tr("Trash replaced", "Podmieniono Kosz"));
            return mapped_transfer(p, batch, trash, {parent_of(s.destination), s.parent});
        }
    }
    if (restoring && (i.target.original.empty() || !i.target.metadata.filesystem || !i.target.ancestor.version.filesystem))
        return fail(EINVAL, tr("unverified restore target; select again after repair", "cel przywracania niezweryfikowany; wybierz ponownie po naprawie"));
    Source from;
    auto r = pin_parent(src.path, from, i.source_parent);
    if (!r.ok) return r;
    Request one{restoring ? Operation::Restore : Operation::Trash, src.path, s.root, src.version, from.version};
    one.keepers = i.keepers;
    bool source{};
    r = trash_slot(src.path, src.version, source);
    if (!r.ok) return r;
    // Also verify Ready steps on resume. A rename already published only
    // needs reconciliation; its original path is no longer available.
    if (source && resume && i.keepers) {
        // Compare every representative once per run, then compare each
        // remaining candidate to the first. relocate checks all pinned
        // versions again, so equality is transitive only for those versions.
        if (i.keepers->empty()) return fail(EINVAL, tr("Missing retained copy", "Brak zachowanej kopii"));
        for (const auto &keeper : *i.keepers) {
            if (DuplicateSearch::compare(p, keeper, src) != DuplicateSearch::Match::Equal)
                return p.stop ? cancelled() : fail(EAGAIN, tr("Cannot confirm retained copy", "Nie można potwierdzić zachowanej kopii"));
            if (batch.compared == i.keepers) break;
        }
        batch.compared = i.keepers;
    }
    if (s.phase != TrashPhase::Planned) {
        Trash trash{s.root};
        r = trash.open(false, src.version.filesystem);
        if (!r.ok) return r;
        if (!same_object(i.files, trash.files.version) || !same_object(i.info, trash.info.version))
            return fail(EAGAIN, tr("Trash directories replaced", "katalogi kosza podmienione"));
        Source to;
        r = pin_parent(s.destination, to, s.parent);
        if (!r.ok) return r;
        Source info{trash.metadata(restoring ? src.path : s.destination), s.metadata};
        bool destination{}, metadata{};
        r = trash_slot(s.destination, src.version, destination);
        if (!r.ok) return r;
        r = trash_slot(info.path, s.metadata, metadata);
        if (!r.ok) { r.detail += ": " + info.path; return r; }
        if (source == destination) return fail(EEXIST, tr("ambiguous Trash publication", "niejednoznaczna publikacja w koszu"));
        if (s.phase == TrashPhase::Reserving) {
            // An unversioned sidecar is never claimed or removed.
            if (!source || metadata) return fail(EAGAIN, tr("unconfirmed Trash reservation", "niepotwierdzona rezerwacja w koszu"));
            struct stat st{};
            auto temp = pending_info(info.path);
            if (!lstat(temp.c_str(), &st)) {
                auto conflict = fail(EEXIST, tr("unconfirmed metadata staging file", "niepotwierdzony plik tymczasowy metadanych"));
                conflict.detail += ": " + temp;
                return conflict;
            }
            if (errno != ENOENT) return fail(errno, tr("inspect staged metadata", "kontrola tymczasowych metadanych"));
            s.phase = TrashPhase::Planned;
        } else {
            const bool staged = !metadata && !restoring && source;
            if (staged) {
                info.path = pending_info(info.path);
                r = trash_slot(info.path, s.metadata, metadata);
                if (!r.ok) return r;
            }
            if (metadata) {
                std::string original;
                r = read_info(info, original, trash.volume, src.version.filesystem);
                if (!r.ok) return r;
                if (!same(info.version, s.metadata) || original != (restoring ? i.target.original : src.path))
                    return fail(EAGAIN, tr("Trash metadata changed", "metadane kosza zmienione"));
            } else if (!restoring || source) return fail(EAGAIN, tr("missing Trash metadata", "brak metadanych kosza"));
            if (source) {
                if (stop && !restoring) {
                    cleanup(info, r, s.destination);
                    return r.ok ? sync_folder(trash.info.path, i.info) : r;
                }
                if (!resume) return ok();
                if (staged) {
                    info.path = trash.metadata(s.destination);
                    r = publish_info(trash, info);
                    if (!r.ok) return r;
                }
                r = relocate(p, one, info, to, s.destination, trash);
                if (!r.published) return r;
            } else {
                r = sync_folder(to.path, to.version);
                if (r.ok) r = sync_folder(from.path, from.version);
                r.published = true;
            }
            if (r.ok && restoring) {
                if (metadata) cleanup(info, r, src.path);
                if (r.ok) r = sync_folder(trash.info.path, i.info);
                r.published = true;
            }
            return r;
        }
    }
    if (!source) return fail(ENOENT, tr("missing source", "brak źródła"));
    if (!resume) return ok();
    return trash_operation(p, one, &batch);
}

Result trash_journal(Progress &p, Request &req, UndoJournal &journal) {
    auto &log = journal.trash;
    const auto op = req.operation;
    const bool fresh = !log.id;
    const bool stop = op == Operation::StopTrash;
    const bool inspect = op == Operation::History || op == Operation::OpenTrash;
    if (fresh) {
        if (req.items.empty()) return fail(EAGAIN, tr("Trash operation no longer pending", "operacja kosza już nie oczekuje"));
        if (op == Operation::Trash && !req.source.empty()) {
            // Usage selections may span many parents. Reject stale approvals
            // before writing an intent or publishing the first name.
            for (const auto &item : req.items) {
                if (p.stop) return cancelled();
                Source parent;
                auto r = pin_parent(item.source.path, parent, item.source_parent);
                if (r.ok) r = check(item.source.path, item.source.version);
                if (!r.ok) {
                    r.detail = tr("Scan again: ", "Ponów analizę: ") + encode_path(item.source.path) + " · " + r.detail;
                    return r;
                }
            }
        }
        if (op == Operation::Trash && std::any_of(req.items.begin(), req.items.end(),
                [](const auto &item) { return bool(item.keepers); })) {
            std::set<DuplicateSearch::Identity> moving;
            for (const auto &item : req.items) {
                if (!item.keepers || item.keepers->empty() || !item.source_parent.filesystem ||
                    !moving.insert(DuplicateSearch::identity(item.source.version)).second)
                    return fail(EINVAL, tr("Invalid duplicate selection", "Nieprawidłowy wybór duplikatów"));
            }
            DuplicateKeepers previous;
            for (const auto &item : req.items) {
                if (previous == item.keepers) continue;
                previous = item.keepers;
                for (const auto &keeper : *previous)
                    if (moving.count(DuplicateSearch::identity(keeper.version)))
                        return fail(EINVAL, tr("Retained copy is marked for Trash", "Zachowana kopia jest na liście do Kosza"));
            }
        }
        if (getentropy(&log.id, sizeof(log.id)) || !log.id || std::any_of(journal.groups.begin(), journal.groups.end(),
            [&](const auto &g) { return g.id == log.id; })) return fail(EIO, tr("Trash identifier", "identyfikator kosza"));
        log.restoring = op != Operation::Trash;
        if (op == Operation::Restore) log.base = req.restore_base;
        for (auto &item : req.items) {
            const auto &mapped = item.target.mapped;
            if (mapped.empty() != log.base.path.empty() || (!mapped.empty() &&
                (inside(journal.dir, mapped) || inside(mapped, journal.dir))))
                return fail(EACCES, tr("Invalid restore destination", "Błędny cel przywracania"));
            if (inside(journal.dir, item.source.path) || parent_of(item.source.path) == journal.dir ||
                (log.restoring && mapped.empty() && !item.target.original.empty() &&
                 (inside(journal.dir, item.target.original) || parent_of(item.target.original) == journal.dir)))
                return fail(EACCES, tr("cannot relocate active state directory", "nie można przenieść aktywnego katalogu stanu"));
            auto &s = log.steps.emplace_back();
            s.item = item;
            s.root = op == Operation::Undo ? parent_of(parent_of(item.source.path)) : req.destination;
            if (op == Operation::Undo) s.item.source_parent = item.files;
            else if (op != Operation::Trash || !item.source_parent.filesystem) s.item.source_parent = req.directory;
        }
    } else if (!inspect && ((op != Operation::ResumeTrash && !stop) || req.history_entry.id != log.id ||
                            req.history_entry.revision != log.revision)) {
        return fail(EBUSY, tr("Open Undo history to review the pending Trash operation", "Otwórz historię cofania, aby sprawdzić oczekującą operację kosza"));
    }
    auto summary = trash_session(log, fresh);
    if (fresh && summary.ok) summary = save_trash(journal);
    if (!summary.ok && fresh) {
        for (auto &s : log.steps) summary.report.push_back(tr("Pending: ", "Oczekuje: ") + encode_path(s.item.source.path) + " — " + summary.detail);
        return summary;
    }
    TrashBatch batch{journal, {}, {}};
    p.count = log.steps.size();
    size_t done = 0, skipped = 0;
    const auto session = summary;
    DuplicateKeepers blocked;
    for (auto &s : log.steps) {
        ++p.item;
        batch.step = &s;
        auto label = encode_path(s.item.source.path);
        auto r = ok();
        if (s.phase != TrashPhase::Done && s.phase != TrashPhase::Skipped) {
            p.phase = Phase::Verifying;
            p.gate = Gate::Open;
            if (p.stop) r = cancelled();
            else if (log.error) r = fail(log.error, tr("Trash journal stopped", "dziennik kosza zatrzymany"));
            else if (!session.ok && volatile_step(s)) r = session;
            else if (blocked && blocked == s.item.keepers) r = fail(EAGAIN, tr("Duplicate group paused", "Wstrzymano grupę duplikatów"));
            else r = trash_step(p, batch, !inspect && !stop, stop);
            if (r.capacity.state == SpaceState::Shortage) summary.capacity = r.capacity;
            if (!r.ok && s.transfer && !s.transfer->items.empty() && s.transfer->items.front().plan->has_publications()) r.published = true;
            summary.published |= r.published;
            if (r.ok && r.skipped && !log.base.path.empty()) {
                s.phase = TrashPhase::Skipped;
                s.transfer.reset();
                r = save_trash(journal);
            } else if (r.ok && r.published && !log.error && !r.sync_failed && !r.cleanup_failed) {
                record_trash(journal, s);
                s.transfer.reset();
                r = save_trash(journal);
            }
        }
        if (!s.destination.empty()) label += " → " + encode_path(s.destination);
        else if (!s.item.target.mapped.empty()) label += " → " + encode_path(s.item.target.mapped);
        if (s.phase == TrashPhase::Skipped) {
            ++skipped;
            summary.report.push_back(tr("Skipped: ", "Pominięto: ") + label);
            if (!r.ok) summary.error = r.error;
            continue;
        }
        const bool complete = s.phase == TrashPhase::Done;
        if (complete && s.item.keepers) summary.completed_duplicates.push_back(s.item.source);
        if (complete && log.restoring) batch.created.emplace(s.destination, s.item.source.version);
        done += complete;
        if (!r.ok) {
            if (!inspect && !stop) blocked = s.item.keepers;
            if (!summary.error) summary.error = r.error;
            label += " — " + r.detail;
        }
        summary.report.push_back((complete ? tr("Completed: ", "Ukończono: ") : r.published ? tr("Published; pending sync: ", "Opublikowano, oczekuje na synchronizację: ") : tr("Pending: ", "Oczekuje: ")) + label);
    }
    auto pending = log.steps.size() - done - skipped;
    summary.detail = Message(log.restoring ? tr("Restored: ", "Przywrócono: ") : tr("Trashed: ", "W koszu: ")) + std::to_string(done) +
                     tr(", pending: ", ", oczekuje: ") + std::to_string(pending);
    if (skipped) summary.detail += tr(", skipped: ", ", pominięto: ") + std::to_string(skipped);
    summary.partial = done && pending;
    // Return untouched duplicate choices to the preview for editing. A
    // reservation or uncertain publication still belongs to recovery.
    const bool editable = fresh && pending && std::all_of(log.steps.begin(), log.steps.end(), [](const auto &s) {
        return s.item.keepers && (s.phase == TrashPhase::Done || s.phase == TrashPhase::Planned);
    });
    if ((!pending || editable || (stop && !p.stop)) && !log.error) {
        auto id = log.id;
        log.id = 0;
        auto saved = save_trash(journal);
        if (!saved.ok) { log.id = id; summary.error = saved.error; summary.report.push_back(saved.detail); }
        else if (stop) { summary.error = 0; summary.detail += tr(" — stopped", " — zatrzymano"); }
    }
    summary.ok = !summary.error;
    if (log.id) {
        summary.trash_recovery = true;
        // A failed atomic save may have published either revision. Require a
        // fresh locked read before offering any further mutations.
        summary.recovery = {log.id, log.error ? 0UL : log.revision, pending, summary.detail};
    }
    if (op == Operation::History && !log.id) summary.report.clear();
    if (op == Operation::OpenTrash && !log.id && summary.ok) return execute(p, req);
    return summary;
}

// Both directions replace a pinned symlink, never its referent. Undo may
// deliberately restore a dangling or cyclic spelling, including redundant '/'.
Result verify_link(const Receipt &receipt, bool forward) {
    const auto &path = receipt.published;
    const auto &link = receipt.repair;
    auto result = check(path, link.version);
    if (!result.ok) return result;
    char bytes[path_limit + 1];
    auto n = retry([&] { return readlink(path.c_str(), bytes, sizeof(bytes)); });
    if (n < 0) return fail(errno, tr("read symbolic link", "odczyt dowiązania"));
    if (std::string(bytes, n) != (forward ? link.before : link.after))
        return fail(EAGAIN, tr("symbolic link changed", "dowiązanie zmienione"));
    if (forward) {
        struct stat st{};
        if (!stat(path.c_str(), &st)) return fail(EAGAIN, tr("link already resolves", "dowiązanie już działa"));
        if (errno != ENOENT && errno != ENOTDIR && errno != ELOOP)
            return fail(errno, tr("inspect old target", "kontrola starego celu"));
    }
    return ok();
}

Result verify_repair_target(const Request &req, const std::string &stage) {
    if (req.operation == Operation::RepairLinks) {
        std::string old;
        auto status = missing_link_path(req.source, req.previous_link, old);
        if (!status.ok) return status;
    }
    const auto &path = req.destination;
    if (path == req.source || reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root)))
        return fail(EINVAL, tr("invalid link target", "błędny cel dowiązania"));
    std::string decoded;
    if ((path != "/" && (!fits(path) || !decode_path(encode_path(path), decoded))) ||
        (req.link_text != path && req.link_text != relative_link(req.source, path)) ||
        req.link_text.size() > path_limit) return fail(EINVAL, tr("invalid target path", "błędna ścieżka celu"));

    // Reject aliases at every component. This makes the relative spelling
    // independent of intermediate links and rules out indirect cycles.
    Source folder;
    auto r = directories(parent_of(path), folder);
    if (!r.ok) return r;
    if (!same_object(req.target_parent, folder.version)) return fail(EAGAIN, tr("target folder replaced", "katalog docelowy podmieniony"));
    struct stat direct{};
    if (lstat(path.c_str(), &direct)) return fail(errno, tr("inspect selected target", "kontrola wybranego celu"));
    if (!S_ISDIR(direct.st_mode) && !S_ISREG(direct.st_mode)) return fail(EINVAL, tr("select a document or folder", "wybierz dokument lub katalog"));
    auto expected = req.target_version;
    if (!stage.empty() && same_object(expected, req.directory)) ++expected.changes;
    r = check(path, expected);
    if (!r.ok) return r;
    if (access(path.c_str(), S_ISDIR(direct.st_mode) ? R_OK | X_OK : R_OK))
        return fail(errno, tr("access selected target", "dostęp do celu"));
    if (!stage.empty()) {
        struct stat via{};
        if (stat(stage.c_str(), &via)) return fail(errno, tr("resolve staged link", "rozwiązanie tymczasowego dowiązania"));
        if (via.st_dev != direct.st_dev || via.st_ino != direct.st_ino)
            return fail(EAGAIN, tr("staged link resolves elsewhere", "tymczasowe dowiązanie prowadzi gdzie indziej"));
    }
    return ok();
}

Result replace_link(Progress &p, UndoJournal &journal, const Receipt &receipt, const Request *req, unsigned long id) {
    const auto &path = receipt.published;
    const auto &link = receipt.repair;
    const auto &text = req ? link.after : link.before;
    if (!fits(path) || reserved_trash_path(path) || !receipt.parent.filesystem || text.empty() ||
        text.size() > path_limit || text.find('\0') != std::string::npos) return fail(EINVAL, tr("invalid symbolic link", "błędne dowiązanie symboliczne"));
    p.phase = Phase::Verifying;
    Source parent;
    auto r = pin_parent(path, parent, receipt.parent);
    if (!r.ok) return r;
    if (req && !same(parent.version, receipt.parent)) return fail(EAGAIN, tr("link folder changed", "katalog dowiązania zmieniony"));
    r = verify_link(receipt, req != nullptr);
    if (r.ok && req) r = verify_repair_target(*req, {});
    if (!r.ok) return r;
    if (p.stop) return cancelled();

    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("link staging name", "tymczasowa nazwa dowiązania"));
    Source stage{path.substr(0, path.rfind('/') + 1)};
    auto temporary = "." + std::to_string(nonce) + ".link";
    stage.path += temporary.substr(0, path_limit - stage.path.size());
    if (!fits(stage.path)) return fail(ENAMETOOLONG, tr("link staging name", "tymczasowa nazwa dowiązania"));
    if (szpont_stage(stage.path.c_str(), text.c_str(), &stage.version)) return fail(errno, tr("stage link", "przygotowanie dowiązania"));
    ++parent.version.changes; // Only our exclusive sibling creation is expected.

    // Persist the exact staged identity before the atomic rename. Even a stop
    // after publication leaves an undo record that cannot match a bystander.
    std::vector<UndoGroup> previous;
    if (req) {
        previous = journal.groups;
        auto saved = std::make_shared<Receipt>(receipt);
        saved->repair.version = stage.version;
        if (!journal.groups.empty() && journal.groups.back().id == id) {
            journal.groups.back().transfers.push_back(saved);
            ++journal.groups.back().revision;
        } else {
            if (journal.groups.size() == group_limit) journal.groups.erase(journal.groups.begin());
            journal.groups.push_back({id, 1, {}, {saved}});
        }
        r = journal.save();
    }
    for (int pass = 0; r.ok && pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        Source current;
        r = directories(parent.path, current);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, tr("link folder changed", "katalog dowiązania zmieniony"));
        if (r.ok) r = verify_link(receipt, req != nullptr);
        if (r.ok && req) r = verify_repair_target(*req, stage.path);
        if (!r.ok) break;
        if (p.stop || !p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        int rc = szpont_publish_link(stage.path.c_str(), path.c_str(), &stage.version, &link.version, &parent.version, epoch);
        int error = errno;
        // A late filesystem error can be reported after the name was moved.
        // Keep the receipt if the staged identity has already reached its destination.
        if (!rc || (error != EAGAIN && check(path, stage.version).ok)) {
            p.phase = Phase::Syncing;
            r = sync_folder(parent.path, parent.version);
            if (rc && r.ok) r = fail(error, tr("publish symbolic link", "publikacja dowiązania"));
            r.published = true;
            r.created = stage.version;
            r.sync_failed = !r.ok;
            r.detail = Message(req ? tr("Link repaired.", "Naprawiono dowiązanie.") : tr("Original link restored.", "Przywrócono pierwotne dowiązanie.")) +
                       (r.ok ? "" : tr(" Durability uncertain: ", " Trwałość niepewna: ") + r.detail);
            return r;
        }
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) r = fail(error, tr("replace symbolic link", "zastąpienie dowiązania"));
        else p.gate = Gate::Open;
    }
    cleanup(stage, r);
    if (req) {
        journal.groups = std::move(previous);
        auto restored = journal.save();
        if (!restored.ok) {
            r.cleanup_failed = true;
            r.detail += tr("; check undo history: ", "; sprawdź historię cofania: ") + restored.detail;
        }
    }
    return r;
}

// The inspected name is always known, even when it lies outside the search root.
struct HardLinkScan {
    Progress &p;
    const Request &req;
    Result result{ok()};
    struct stat document{};
    size_t skipped{};
    std::set<std::pair<dev_t, ino_t>> visited{};

    void walk(int fd, const std::string &path) {
        struct stat folder{};
        file_version_t parent{};
        if (fstat(fd, &folder) || !visited.emplace(folder.st_dev, folder.st_ino).second) {
            ++skipped;
            close(fd);
            return;
        }
        // A mount point may lead back to the volume containing the document.
        if (fversion(fd, &parent)) parent = {};
        DIR *dir = fdopendir(fd);
        if (!dir) { close(fd); ++skipped; return; }
        while (!p.cancelled() && result.selection.size() < document.st_nlink) {
            errno = 0;
            auto *entry = readdir(dir);
            if (!entry) {
                if (errno == EINTR) continue;
                if (errno) ++skipped;
                break;
            }
            const char *name = entry->d_name;
            if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
            ++p.total_entries;
            auto child = (path == "/" ? path : path + "/") + name;
            if (child == req.source) continue;
            if (!fits(child) || reserved_trash_path(child) || (!req.trash_root.empty() && inside(child, req.trash_root))) {
                ++skipped;
                continue;
            }
            struct stat st{};
            if (fstatat(fd, name, &st, AT_SYMLINK_NOFOLLOW)) { ++skipped; continue; }
            if (S_ISDIR(st.st_mode)) {
                int sub = openat(fd, name, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
                if (sub < 0) ++skipped;
                else walk(sub, child);
            } else if (S_ISREG(st.st_mode) && st.st_dev == document.st_dev && st.st_ino == document.st_ino) {
                if (!parent.filesystem || !check(path, parent).ok || !check(child, req.version).ok) {
                    ++skipped;
                    continue;
                }
                result.selection.push_back({child, req.version});
                result.selection_parents.push_back(parent);
            }
        }
        if (closedir(dir)) ++skipped;
    }

    Result run() {
        Source parent, root;
        auto r = pin_parent(req.source, parent, req.compared_parent);
        if (r.ok) r = check(req.source, req.version);
        if (!r.ok) return r;
        if (lstat(req.source.c_str(), &document)) return fail(errno, tr("Document", "Dokument"));
        if (!S_ISREG(document.st_mode) || document.st_nlink < 2) return fail(EAGAIN, tr("No other names", "Brak innych nazw"));
        result.selection.push_back({req.source, req.version});
        result.selection_parents.push_back(parent.version);
        r = directories(req.destination, root);
        if (r.ok && !same_object(root.version, req.directory)) return fail(EAGAIN, tr("Search folder replaced", "Podmieniono katalog wyszukiwania"));
        int fd = r.ok ? open(root.path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC) : -1;
        if (fd >= 0 && check(root.path, root.version, fd).ok) walk(fd, root.path);
        else { if (fd >= 0) close(fd); ++skipped; }
        if (p.cancelled()) return cancelled();
        for (size_t i = result.selection.size(); i-- > 0;) {
            const auto &path = result.selection[i].path;
            if (p.cancelled()) return cancelled();
            if (!pin_parent(path, parent, result.selection_parents[i]).ok || !check(path, req.version).ok)
                return fail(EAGAIN, tr("Links changed during search", "Zmieniono dowiązania podczas wyszukiwania"));
        }
        const size_t missing = document.st_nlink - result.selection.size();
        result.partial = missing || skipped;
        result.detail = tr("Names: ", "Nazwy: ") + std::to_string(result.selection.size()) + tr(" · undetected: ", " · niewykryte: ") + std::to_string(missing) +
                        tr(" · skipped: ", " · pominięto: ") + std::to_string(skipped);
        return std::move(result);
    }
};

// Forward replaces one name with a private copy. Reverse stages an extra
// name of the surviving inode, so neither direction needs an unlink window.
Result change_hard_link(Progress &p, UndoJournal &journal, Receipt &item, unsigned long id) {
    const bool split = id != 0;
    const auto &path = item.published;
    const auto &other = item.original;
    const auto destination = split ? item.shared : item.independent;
    if (path == other || !item.parent.filesystem || !item.original_parent.filesystem)
        return fail(EINVAL, tr("Invalid links", "Nieprawidłowe dowiązania"));
    for (const auto *name : {&path, &other}) {
        std::string decoded;
        if (!fits(*name) || !decode_path(encode_path(*name), decoded) || reserved_trash_path(*name) || inside(*name, journal.dir))
            return fail(EINVAL, tr("Protected or invalid name", "Chroniona lub nieprawidłowa nazwa"));
    }
    Source parent, keeper;
    auto r = pin_parent(path, parent, item.parent);
    if (r.ok) r = pin_parent(other, keeper, item.original_parent);
    if (r.ok) r = check(path, destination);
    if (r.ok) r = check(other, item.shared);
    if (!r.ok) return r;
    Entry file{};
    file.source = destination;
    struct stat survivor{};
    if (lstat(path.c_str(), &file.st) || lstat(other.c_str(), &survivor)) return fail(errno, tr("Checking names", "Sprawdzenie nazw"));
    if (!S_ISREG(file.st.st_mode) || !S_ISREG(survivor.st_mode) || file.st.st_size < 0 ||
        (split ? file.st.st_nlink < 2 : file.st.st_nlink != 1)) return fail(EAGAIN, tr("Links changed", "Zmieniono dowiązania"));
    if (p.stop) return cancelled();
    unsigned long nonce;
    if (getentropy(&nonce, sizeof(nonce))) return fail(errno, tr("Temporary name", "Nazwa tymczasowa"));
    Source stage{path.substr(0, path.rfind('/') + 1)};
    stage.path += ("." + std::to_string(nonce) + ".split").substr(0, path_limit - stage.path.size());
    if (!fits(stage.path)) return fail(ENAMETOOLONG, tr("Temporary name", "Nazwa tymczasowa"));
    std::vector<UndoGroup> previous;
    bool recorded = false;
    auto shared = item.shared;
    if (split) {
        p.phase = Phase::Copying;
        p.total_entries = 1;
        p.total_bytes = payload(file);
        int dir = open(parent.path.c_str(), O_DIRECTORY | O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
        if (dir < 0) return fail(errno, tr("Copy folder", "Katalog kopii"));
        r = check(parent.path, parent.version, dir);
        if (r.ok) {
            prepare_sparse_stage(p, dir);
            r = copy_file(p, file, path, stage.path, dir);
        }
        finish(dir, r);
        stage.version = file.staged;
        if (r.ok) {
            p.entries = 1;
            p.verified_entries = p.verified_bytes = 0;
            p.verify_entries = 1;
            p.verify_bytes = payload(file);
            p.phase = Phase::ComparingStage;
            r = compare_file(p, file, path, stage.path);
            if (r.ok) p.verified_entries = 1;
        }
        if (r.ok && p.stop) r = cancelled();
        if (r.ok) {
            previous = journal.groups;
            auto saved = std::make_shared<Receipt>(item);
            saved->independent = stage.version;
            ++saved->shared.changes; // Atomic replacement drops exactly one name.
            if (journal.groups.size() == group_limit) journal.groups.erase(journal.groups.begin());
            journal.groups.push_back({id, 1, {}, {saved}});
            recorded = true;
            r = journal.save();
        }
    } else {
        if (link(other.c_str(), stage.path.c_str())) return fail(errno, tr("Preparing link", "Przygotowanie dowiązania"));
        ++shared.changes;
        stage.version = shared;
    }
    ++parent.version.changes;
    for (int pass = 0; r.ok && pass < 8; ++pass) {
        auto epoch = szpont_tree_epoch();
        Source current;
        r = pin_parent(path, current, parent.version);
        if (r.ok && !same(current.version, parent.version)) r = fail(EAGAIN, tr("Copy folder changed", "Zmieniono katalog kopii"));
        if (r.ok) r = pin_parent(other, current, keeper.version);
        if (r.ok) r = check(other, shared);
        if (!r.ok) break;
        if (p.stop || !p.commit()) { r = cancelled(); break; }
        p.phase = Phase::Publishing;
        int rc = szpont_publish_link(stage.path.c_str(), path.c_str(), &stage.version, &destination, &parent.version, epoch);
        int error = errno;
        if (!rc || (error != EAGAIN && check(path, stage.version).ok)) {
            p.phase = Phase::Syncing;
            r = sync_folder(parent.path, parent.version);
            if (rc && r.ok) r = fail(error, tr("Publication", "Publikacja"));
            r.published = true;
            r.created = stage.version;
            r.sync_failed = !r.ok;
            r.detail = Message(split ? tr("Independent copy created.", "Utworzono niezależną kopię.") : tr("Link restored.", "Przywrócono dowiązanie.")) +
                       (r.ok ? "" : tr(" Save unconfirmed: ", " Nie potwierdzono zapisu: ") + r.detail);
            return r;
        }
        if (error != EAGAIN || pass == 7 || epoch == szpont_tree_epoch()) r = fail(error, tr("Link publication", "Publikacja dowiązania"));
        else p.gate = Gate::Open;
    }
    if (stage.version.filesystem) cleanup(stage, r);
    if (!split && !r.cleanup_failed) {
        // Undo can be retried after the two known link-count changes only.
        ++shared.changes;
        if (check(other, shared).ok) item.shared = shared;
    }
    if (recorded) {
        journal.groups = std::move(previous);
        auto restored = journal.save();
        if (!restored.ok) {
            r.cleanup_failed = true;
            r.detail += tr("; check history: ", "; sprawdź historię: ") + restored.detail;
        }
    }
    return r;
}

Result dispatch_journal(Progress &, Request &);
Result review_comparison(UndoJournal &);

Result journaled(Progress &p, Request &request) {
    const auto op = request.operation;
    if (op == Operation::Restore && request.preview_restore) return preview_restore(p, request);
    if (op == Operation::FindLinks) return HardLinkScan{p, request}.run();
    if (op == Operation::PreviewLinks) return LinkScan{p, request}.run();
    const bool transfer = op == Operation::Copy || op == Operation::Move || op == Operation::Duplicate;
    const bool recovery = op == Operation::Resume || op == Operation::Discard || op == Operation::Rollback;
    if (op != Operation::History && op != Operation::Forget && op != Operation::Undo &&
        op != Operation::ResumeTrash && op != Operation::StopTrash && op != Operation::OpenTrash &&
        !transfer && !recovery && op != Operation::Rename && op != Operation::SplitLink && op != Operation::ClipboardDocument && op != Operation::ExtractArchive &&
        op != Operation::RepairLink && op != Operation::RepairLinks && op != Operation::CreateLink && op != Operation::Trash && op != Operation::Restore && op != Operation::Empty && op != Operation::Purge)
        return execute(p, request);

    UndoJournal journal;
    auto result = journal.load(true);
    if (!result.ok) {
        result.detail = tr("Undo history: ", "Historia cofania: ") + result.detail;
        return result;
    }
    auto &groups = journal.groups;
    auto describe = [&] {
        result.history_loaded = true;
        result.history.clear();
        for (auto &g : groups) result.history.push_back(g.describe());
    };
    if (journal.comparison) {
        if (op == Operation::OpenTrash) return execute(p, request);
        if (op != Operation::History) return fail(EBUSY, tr("Check sync in history first", "Najpierw sprawdź synchronizację w historii"));
        result = review_comparison(journal);
        describe();
        return result;
    }
    if (journal.trash.id || op == Operation::ResumeTrash || op == Operation::StopTrash) {
        result = trash_journal(p, request, journal);
        if (!journal.trash.error) describe();
        return result;
    }
    if (op == Operation::OpenTrash) return execute(p, request);
    if (op == Operation::History) {
        struct stat st{};
        if (!fstatat(journal.fd, "rename", &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT) {
            // Rename recovery owns its own lock and revalidates the manifest.
            close(journal.fd);
            journal.fd = -1;
            return dispatch_journal(p, request);
        }
    }
    if (journal.active.id || transfer || recovery) {
        const bool starting = !journal.active.id && op == Operation::Move && request.resume.empty();
        const bool resuming = journal.active.id && journal.active.id == request.history_entry.id &&
            (op == Operation::Resume || !request.resume.empty()) && journal.active.operation == Operation::Move;
        result = transfer_journal(p, request, journal);
        if ((starting || resuming) && journal.active.revision) result.pending_move = journal.active.id;
        if ((starting || resuming) && !journal.active.error) {
            for (const auto &item : journal.active.items)
                if (item.plan->continuation && item.plan->steps.empty() && item.plan->tree.front().staged.filesystem)
                    result.retained_folders.push_back(item.source);
                else if (!item.removing && item.plan->local_merge(true) && item.plan->has_publications())
                    result.retained_folders.push_back(item.source);
        }
        // Reconciliation and resumed source removal can finish without
        // executing a transfer item, including after a late sync failure.
        if (resuming) for (const auto &item : journal.active.items)
            if (!item.plan->subset && item.removing && !item.remaining) result.published_paths.push_back(item.source.path);
        p.log = nullptr;
        if (!journal.active.error) describe();
        return result;
    }
    if (op == Operation::History) {
        describe();
        return result;
    }
    auto key = request.history_entry;
    auto selected = std::find_if(groups.begin(), groups.end(), [&](const auto &g) {
        return key.id == g.id && key.revision == g.revision;
    });
    bool undo = op == Operation::Undo, forget = op == Operation::Forget;
    if ((undo || forget) && selected == groups.end()) {
        result = fail(EAGAIN, tr("Undo history changed; reopen history", "Historia cofania zmieniona; otwórz ponownie"));
        describe();
        return result;
    }
    if (op == Operation::Trash || op == Operation::Restore || (undo && !selected->trash.empty())) {
        if (undo) request.items = selected->trash;
        result = trash_journal(p, request, journal);
        if (!journal.trash.error) describe();
        return result;
    }
    if (forget) {
        if (!p.commit()) return cancelled();
        groups.erase(selected);
        result.detail = tr("Undo entry removed.", "Usunięto wpis historii cofania.");
    } else if (undo && selected->transfers.front()->independent.filesystem) {
        auto &receipt = *selected->transfers.front();
        auto before = receipt.shared;
        result = change_hard_link(p, journal, receipt, 0);
        if (result.published) groups.erase(selected);
        else if (same(before, receipt.shared)) { describe(); return result; }
        else ++selected->revision;
    } else if (undo && selected->transfers.front()->repair.version.filesystem) {
        result = repair_group(p, journal, request, 0, &selected->transfers);
        if (!result.published) { describe(); return result; }
        if (selected->transfers.empty()) groups.erase(selected);
        else ++selected->revision;
    } else if (undo) {
        result = undo_group(p, selected->transfers);
        if (!selected->hits.empty() && (result.published || result.receipts.size() != selected->transfers.size())) {
            // Partial undo preserves receipt order but can remove any subset.
            std::map<const Receipt *, size_t> remaining;
            for (size_t i = 0; i < result.receipts.size(); ++i) {
                // A restored original awaiting cleanup is no longer a
                // completed project. Keep its undo data without export metadata.
                if (result.receipts[i]->retained) { selected->hits.clear(); break; }
                remaining.emplace(result.receipts[i].get(), i);
            }
            std::vector<PositionHit> hits;
            for (auto hit : selected->hits) {
                auto it = remaining.find(selected->transfers[hit.document].get());
                if (it == remaining.end()) continue;
                hit.document = it->second;
                // Removing a hard link advances the surviving receipt version.
                hit.expected = result.receipts[hit.document]->tree.front().source;
                hits.push_back(hit);
            }
            selected->hits.swap(hits);
        }
        selected->transfers = std::move(result.receipts);
        if (selected->transfers.empty()) groups.erase(selected);
        else ++selected->revision;
    } else {
        if (getentropy(&key.id, sizeof(key.id)) || !key.id ||
            std::any_of(groups.begin(), groups.end(), [&](const auto &g) { return g.id == key.id; }))
            return fail(EIO, tr("undo identifier", "identyfikator cofania"));
        if (op == Operation::SplitLink) {
            Receipt receipt;
            receipt.published = request.source;
            receipt.parent = request.directory;
            receipt.original = request.keeper.path;
            receipt.original_parent = request.target_parent;
            receipt.shared = request.version;
            if (!same(request.version, request.keeper.version)) return fail(EAGAIN, tr("File versions differ", "Niezgodne wersje pliku"));
            result = change_hard_link(p, journal, receipt, key.id);
            describe();
            return result;
        }
        if (op == Operation::RepairLinks) {
            result = repair_group(p, journal, request, key.id, nullptr);
            describe();
            return result;
        }
        if (op == Operation::RepairLink) {
            Receipt receipt;
            receipt.published = request.source;
            receipt.parent = request.directory;
            receipt.repair = {request.version, request.previous_link, request.link_text};
            result = replace_link(p, journal, receipt, &request, key.id);
            describe();
            return result;
        }
        result = execute(p, request);
        bool changed = false;
        if (result.irreversible) { groups.clear(); changed = true; }
        if (op == Operation::Empty || op == Operation::Purge) {
            for (auto &g : groups) {
                auto &items = g.trash;
                auto end = std::remove_if(items.begin(), items.end(), [&](const auto &item) {
                    if (!same_object(item.files, request.directory)) return false;
                    return result.emptied.filesystem || ((result.partial || result.published) && expired(item));
                });
                if (end == items.end()) continue;
                items.erase(end, items.end());
                ++g.revision;
                changed = true;
            }
            groups.erase(std::remove_if(groups.begin(), groups.end(), [](const auto &g) {
                return g.trash.empty() && g.transfers.empty();
            }), groups.end());
        }
        if (!result.receipts.empty()) {
            if (groups.size() == group_limit) groups.erase(groups.begin());
            groups.push_back({key.id, key.revision + 1, {}, std::move(result.receipts)});
            changed = true;
        }
        if (!changed) { describe(); return result; }
    }
    p.phase = Phase::Syncing;
    auto saved = journal.save();
    if (!saved.ok) {
        result.ok = false;
        result.error = saved.error;
        result.detail = tr("Undo history not confirmed: ", "Historia cofania niepotwierdzona: ") + saved.detail + ". " + result.detail;
        result.report.push_back(result.detail);
    } else describe();
    return result;
}

// SZR1 is immutable. The directory itself checkpoints a prefix of the two
// passes: source -> temporary in order, then temporary -> target in order.
// Rollback traverses exactly the same prefixes backwards. No progress write
// (or free space for one) is required after a successful namespace change.
struct RenameJournal {
    UndoJournal &state; // Shared nonblocking account lock, held through cleanup.
    Request plan{};
    std::vector<std::string> temporary;
    std::vector<size_t> moves;
    unsigned long id{}, cookie{};
    file_version_t manifest{}, parent{};
    size_t cursor{};

    explicit RenameJournal(UndoJournal &owner) : state(owner) {}
    std::string path() const { return state.dir + "/rename"; }

    bool archive(Archive &a) {
        size_t n = plan.sources.size();
        if (!a.number(id) || !id || !a.number(cookie) || !a.text(plan.destination) ||
            !a.version(plan.directory) || !a.number(n) || !n || n > 32768 ||
            plan.destination == state.dir) return false;
        std::set<std::string> originals, targets, staging;
        if (a.reading) {
            plan.sources.resize(n);
            plan.rename_targets.resize(n);
            temporary.resize(n);
        }
        for (size_t i = 0; i < n; ++i) {
            auto &src = plan.sources[i];
            auto &dst = plan.rename_targets[i];
            auto &tmp = temporary[i];
            if (!a.path(src.path) || !a.version(src.version) || !a.path(tmp, true) || !a.path(dst) ||
                src.version.filesystem != plan.directory.filesystem || parent_of(src.path) != plan.destination ||
                parent_of(dst) != plan.destination || !originals.insert(src.path).second || !targets.insert(dst).second ||
                reserved_trash_path(src.path) || reserved_trash_path(dst) || inside(state.dir, src.path) ||
                inside(state.dir, dst) || tmp.empty() != (src.path == dst)) return false;
            if (tmp.empty()) continue;
            if (parent_of(tmp) != plan.destination || tmp.compare(tmp.rfind('/') + 1, 5, ".szr-") ||
                !staging.insert(tmp).second || inside(state.dir, tmp)) return false;
            moves.push_back(i);
        }
        for (auto &tmp : staging) if (originals.count(tmp) || targets.count(tmp)) return false;
        return !moves.empty();
    }

    Result boot(bool creating) {
        // All entries are siblings on the same volume. Reuse the transfer
        // session guard for filesystems whose identifiers repeat after boot.
        TransferLog guard;
        auto &item = guard.items.emplace_back();
        item.source.version = item.plan->source_parent.version = item.plan->destination_parent.version = plan.directory;
        guard.boot_cookie = cookie;
        auto r = guard_boot(guard, creating);
        cookie = guard.boot_cookie;
        return r;
    }

    Result load() {
        int fd = openat(state.fd, "rename", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return errno == ENOENT ? ok() : fail(errno, tr("Reading rename journal", "Odczyt dziennika zmiany nazw"));
        struct stat st{};
        auto r = ok();
        if (fstat(fd, &st) || fversion(fd, &manifest)) r = fail(errno, tr("Checking journal", "Kontrola dziennika"));
        else if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_nlink != 1 || (st.st_mode & 0077) ||
                 st.st_size < 12 || size_t(st.st_size) > journal_limit) r = fail(EINVAL, tr("Unsafe rename journal", "Niebezpieczny dziennik zmiany nazw"));
        std::string bytes;
        if (r.ok) bytes.resize(st.st_size);
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return read(fd, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("Reading journal", "Odczyt dziennika")); break; }
            pos += n;
        }
        if (r.ok) r = check(path(), manifest, fd);
        finish(fd, r);
        if (!r.ok) return r;
        unsigned long sum;
        memcpy(&sum, bytes.data() + bytes.size() - sizeof(sum), sizeof(sum));
        bytes.resize(bytes.size() - sizeof(sum));
        Archive in{bytes, true};
        if (bytes.compare(0, 4, "SZR1") || checksum(bytes) != sum || !archive(in) || in.pos != bytes.size())
            return fail(EINVAL, tr("Corrupt rename journal — file preserved", "Uszkodzony dziennik zmiany nazw — zachowano plik"));
        return check(path(), manifest);
    }

    Result publish(Progress &p) {
        if (getentropy(&id, sizeof(id)) || !id) return fail(EIO, tr("Rename identifier", "Identyfikator zmiany nazw"));
        auto r = boot(true);
        if (!r.ok) return r;
        std::string bytes = "SZR1";
        Archive out{bytes, false};
        if (!archive(out)) return fail(EINVAL, tr("Cannot save rename plan", "Nie można zapisać planu zmiany nazw"));
        auto sum = checksum(bytes);
        if (!out.number(sum)) return fail(EFBIG, tr("Rename plan too large", "Za duży plan zmiany nazw"));
        // Reject ambiguous hard-link permutations and stale previews before
        // installing a record that would itself be impossible to recover.
        r = reconcile(p, true);
        if (!r.ok) return r;
        auto name = ".rename-" + std::to_string(id);
        auto tmp = state.dir + "/" + name;
        int fd = openat(state.fd, name.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600);
        if (fd < 0) return fail(errno, tr("Creating journal", "Tworzenie dziennika"));
        for (size_t pos = 0; pos < bytes.size();) {
            auto n = retry([&] { return write(fd, bytes.data() + pos, bytes.size() - pos); });
            if (n <= 0) { r = fail(n ? errno : EIO, tr("Writing journal", "Zapis dziennika")); break; }
            pos += n;
        }
        flush(fd, r);
        file_version_t staged{};
        if (fversion(fd, &staged) && r.ok) r = fail(errno, tr("Checking journal write", "Kontrola zapisu dziennika"));
        finish(fd, r);
        for (int pass = 0; r.ok && pass < 8; ++pass) {
            auto epoch = szpont_tree_epoch();
            Source dir;
            r = directories(state.dir, dir, state.dir);
            if (r.ok && !same_object(state.directory, dir.version)) r = fail(EAGAIN, tr("Journal folder replaced", "Podmieniono katalog dziennika"));
            if (!r.ok || !szpont_publish_sibling(tmp.c_str(), path().c_str(), &staged, nullptr, &dir.version, epoch)) break;
            int error = errno;
            if (pass == 7 || error != EAGAIN || epoch == szpont_tree_epoch()) r = fail(error, tr("Publishing journal", "Publikacja dziennika"));
        }
        if (!r.ok) {
            // Publication can return a late I/O error after installing the
            // complete file. Leave that record available for a fresh check.
            if (staged.filesystem && check(path(), staged).ok) manifest = staged;
            if (staged.filesystem) szpont_publish_file(tmp.c_str(), nullptr, 0, &staged, nullptr);
            return r;
        }
        manifest = staged;
        return r;
    }

    // Check vacancies as well as occupied slots, including names shared by
    // opposite ends of a cycle. Never infer identity from the basename.
    Result reconcile(Progress &p, bool fresh) {
        Source dir;
        auto r = directories(plan.destination, dir);
        if (!r.ok) return r;
        if (!(fresh ? same(plan.directory, dir.version) : same_object(plan.directory, dir.version)))
            return fail(EAGAIN, tr("Folder changed or replaced", "Zmieniono lub podmieniono katalog"));
        parent = dir.version;
        std::map<std::string, file_version_t> slots;
        for (size_t i = 0; i < plan.sources.size(); ++i) {
            slots[plan.sources[i].path];
            slots[plan.rename_targets[i]];
            if (!temporary[i].empty()) slots[temporary[i]];
        }
        for (auto &[name, v] : slots) {
            if (p.stop) return cancelled();
            if (szpont_lversion(name.c_str(), &v)) {
                if (errno != ENOENT) return fail(errno, name.c_str());
                v = {};
            }
        }
        size_t staged = 0;
        for (auto i : moves) if (slots[temporary[i]].filesystem) ++staged;
        // A prefix of temporaries means pass one; a suffix means pass two.
        // With no temporaries, compare both complete endpoint layouts.
        auto matches = [&](size_t step) -> Result {
            std::set<std::string> used;
            size_t rank = 0;
            for (size_t i = 0; i < plan.sources.size(); ++i) {
                auto &src = plan.sources[i];
                const auto &name = temporary[i].empty() || step <= rank ? src.path :
                    step <= moves.size() + rank ? temporary[i] : plan.rename_targets[i];
                if (!temporary[i].empty()) ++rank;
                if (!same(slots[name], src.version)) return fail(EAGAIN, name.c_str());
                used.insert(name);
            }
            for (auto &[name, v] : slots) if (v.filesystem && !used.count(name)) return fail(EEXIST, name.c_str());
            return ok();
        };
        cursor = staged;
        if (staged && !slots[temporary[moves.front()]].filesystem) cursor = 2 * moves.size() - staged;
        r = matches(cursor);
        if (!staged) {
            auto end = matches(2 * moves.size());
            if (end.ok && r.ok) return fail(EINVAL, tr("Indistinguishable hard link cycle", "Nierozróżnialny cykl dowiązań twardych"));
            if (end.ok && !fresh) { cursor = 2 * moves.size(); r = ok(); }
            else if (!r.ok) r.detail += " / " + end.detail;
        }
        return r.ok ? check(plan.destination, parent) : r;
    }

    Result batch_rename(Progress &p, bool back, bool fresh) {
        auto r = ok();
        flush(state.fd, r); // Also retry an interrupted initial publication.
        if (r.ok) r = check(path(), manifest);
        if (!r.ok) return r;
        bool cancelling = false;
        const size_t n = moves.size();
        for (;;) {
            p.phase = back ? Phase::Cleanup : Phase::Publishing;
            if (p.stop && !cancelling) {
                if (!fresh) return cancelled();
                cancelling = back = true;
            }
            if (cursor == (back ? 0 : 2 * n)) break;
            size_t step = back ? cursor - 1 : cursor;
            auto i = moves[step % n];
            p.item = i + 1;
            const auto &src = plan.sources[i];
            const auto &a = step < n ? src.path : temporary[i];
            const auto &b = step < n ? temporary[i] : plan.rename_targets[i];
            r = check(path(), manifest);
            if (r.ok) r = rename_step(plan, parent, {back ? b : a, src.version}, back ? a : b, false);
            if (!r.ok) {
                r.detail += ": " + (back ? b : a) + " → " + (back ? a : b);
                return r; // Even a late error requires a new inspection.
            }
            if (back) --cursor; else ++cursor;
        }
        p.phase = Phase::Syncing;
        r = sync_folder(plan.destination, parent);
        if (!r.ok) { r.sync_failed = true; return r; }
        p.phase = Phase::Verifying;
        auto expected = parent;
        Progress cleanup;
        r = reconcile(fresh ? cleanup : p, false);
        if (!r.ok) return r;
        if (!same(parent, expected) || cursor != (back ? 0 : 2 * n)) return fail(EAGAIN, tr("Unconfirmed name layout", "Niepotwierdzony układ nazw"));
        if (!cancelling && !p.commit()) {
            // Cancellation won during the final sync or verification. The
            // original request still owns the lock; reverse the verified plan.
            if (fresh && !back) return batch_rename(p, true, true);
            return cancelled();
        }
        if (szpont_publish_file(path().c_str(), nullptr, 0, &manifest, nullptr)) return fail(errno, tr("Removing journal", "Usuwanie dziennika"));
        manifest = {};
        flush(state.fd, r);
        if (!r.ok) {
            r.sync_failed = true;
            r.published = true;
            r.report.push_back(tr("Names confirmed. Journal removal unconfirmed: ", "Nazwy potwierdzone. Nie potwierdzono usunięcia dziennika: ") + path());
            return r;
        }
        if (cancelling) r = cancelled();
        r.detail = (cancelling ? tr("Cancelled and undone: ", "Anulowano i cofnięto: ") : back ? tr("Names restored: ", "Przywrócono nazwy: ") : tr("Renamed: ", "Zmieniono nazw: ")) + std::to_string(n);
        r.selection = plan.sources;
        if (!back) for (auto i : moves) r.selection[i].path = plan.rename_targets[i];
        r.published = !cancelling;
        return r;
    }

    Result report(Result r) const {
        r.rename_recovery = true;
        r.recovery = {id, cursor + 1, moves.size(), plan.destination};
        r.recovery.rename_directory = plan.destination;
        if (r.ok) r.detail = tr("Unfinished rename: ", "Niedokończona zmiana nazw: ") + plan.destination;
        else r.report.push_back(r.detail);
        r.report.push_back(tr("Journal: ", "Dziennik: ") + path());
        if (r.ok) r.report.push_back(tr("Confirmed steps: ", "Potwierdzone kroki: ") + std::to_string(cursor) + "/" + std::to_string(2 * moves.size()));
        for (size_t rank = 0; rank < moves.size(); ++rank) {
            auto i = moves[rank];
            Message status;
            if (r.ok) status = cursor <= rank ? "Źródło: " : cursor <= moves.size() + rank ? tr("Temporary: ", "Tymczasowa: ") : tr("Target: ", "Cel: ");
            r.report.push_back(status + plan.sources[i].path + " → " + temporary[i] + " → " + plan.rename_targets[i]);
        }
        return r;
    }
};

Result dispatch_journal(Progress &p, Request &req) {
    const bool fresh = req.operation == Operation::BatchRename;
    const bool history = req.operation == Operation::History;
    const bool back = req.operation == Operation::RollbackRename;
    if (!fresh && !history && !back && req.operation != Operation::ResumeRename) return journaled(p, req);
    UndoJournal state;
    auto r = state.load();
    if (!r.ok) return r;
    RenameJournal log(state);
    r = log.load();
    if (!r.ok) return r;
    if (history && !log.id) {
        if (state.active.id) {
            r = transfer_journal(p, req, state);
            p.log = nullptr;
        }
        if (!state.active.error) {
            r.history_loaded = true;
            for (auto &g : state.groups) r.history.push_back(g.describe());
        }
        return r;
    }
    p.phase = Phase::Verifying;
    if (fresh) {
        if (log.id) return log.report(fail(EBUSY, tr("Recover rename first", "Najpierw odzyskaj zmianę nazw")));
        if (state.active.id) return fail(EBUSY, tr("Recover transfer first", "Najpierw odzyskaj transfer"));
        r = prepare_rename(p, req, log.temporary);
        if (!r.ok) return r;
        if (std::all_of(log.temporary.begin(), log.temporary.end(), [](auto &s) { return s.empty(); })) {
            r.detail = tr("No changes", "Bez zmian");
            r.selection = req.sources;
            return r;
        }
        log.plan = req;
        r = log.publish(p);
    } else {
        if (!log.id) return fail(ENOENT, tr("Missing rename journal", "Brak dziennika zmiany nazw"));
        r = log.boot(false);
    }
    p.count = log.plan.sources.size();
    if (r.ok && !fresh) r = log.reconcile(p, false);
    if (r.ok && history) return log.report(std::move(r));
    if (r.ok && !fresh && (req.history_entry.id != log.id || req.history_entry.revision != log.cursor + 1))
        r = fail(EAGAIN, tr("Operation state changed — check again", "Zmieniono stan operacji — sprawdź ponownie"));
    if (r.ok) r = log.batch_rename(p, back, fresh);
    if (!r.ok && log.manifest.filesystem) {
        r.partial = true;
        return log.report(std::move(r));
    }
    return r;
}

// Worker-only. A missing side is inferred only after successfully enumerating
// both parents (or proving that one of their ancestors is absent).

Result comparison_names(Progress &p, int fd, const file_version_t &version,
                        std::set<std::string> &names, size_t room) {
    int copy = dup(fd);
    if (copy < 0) return fail(errno, tr("directory handle", "uchwyt katalogu"));
    DIR *stream = fdopendir(copy);
    if (!stream) {
        auto r = fail(errno, tr("open directory", "otwarcie katalogu"));
        finish(copy, r);
        return r;
    }
    auto r = ok();
    while (!p.stop) {
        errno = 0;
        auto entry = readdir(stream);
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) r = fail(errno, tr("read directory", "odczyt katalogu"));
            break;
        }
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (name.empty() || name.find('/') != name.npos) { r = fail(EIO, tr("invalid entry", "błędny wpis")); break; }
        names.insert(std::move(name));
        if (names.size() > room) { r = fail(E2BIG, tr("comparison limit: 8192 entries", "limit porównania: 8192 wpisy")); break; }
    }
    if (closedir(stream) && r.ok) r = fail(errno, tr("close directory", "zamknięcie katalogu"));
    if (p.stop) return cancelled();
    return r.ok ? check({}, version, fd) : r;
}

Result comparison_side(const Request &req, int fd, const std::string &path,
                       const std::string &name, Comparison::Side &side) {
    if (!fits(path) || !tree_component(name)) return fail(EINVAL, tr("unsupported path", "nieobsługiwana ścieżka"));
    if (reserved_trash_path(path) || (!req.trash_root.empty() && inside(path, req.trash_root)))
        return fail(EACCES, tr("Trash", "Kosz"));
    if (fd < 0) return ok();
    struct stat st{};
    if (retry([&] { return fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW); })) {
        if (errno == ENOENT) return ok();
        return fail(errno, tr("inspect entry", "kontrola wpisu"));
    }
    side.mode = st.st_mode;
    if (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)) return ok();
    int flags = S_ISDIR(st.st_mode) ? tree_flags : O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW;
    int child = retry([&] { return openat(fd, name.c_str(), flags); });
    if (child < 0) return fail(errno, S_ISDIR(st.st_mode) ? tr("open directory", "otwarcie katalogu") : tr("open document", "otwarcie dokumentu"));
    auto r = ok();
    if (fversion(child, &side.version) || fstat(child, &st)) r = fail(errno, tr("identify entry", "identyfikacja wpisu"));
    else if (!side.version.filesystem || (side.mode & S_IFMT) != (st.st_mode & S_IFMT) || st.st_size < 0)
        r = fail(EAGAIN, tr("entry changed", "wpis zmieniony"));
    else {
        side.size = st.st_size;
        r = check({}, side.version, child);
    }
    finish(child, r);
    return r;
}

bool unchanged_comparison_path(const Comparison &old, const Comparison &now, const std::string &path) {
    for (size_t end = path.find('/');; end = path.find('/', end + 1)) {
        auto name = path.substr(0, end);
        auto before = old.rows.find(name);
        if (before == old.rows.end()) return false;
        auto &after = now.rows.at(name);
        for (unsigned side = 0; side < 2; ++side) {
            auto a = before->second.sides[side].version, b = after.sides[side].version;
            if (!a.filesystem && !b.filesystem) continue;
            if (end == path.npos ? !same(a, b) : !same_object(a, b)) return false;
        }
        if (end == path.npos) return true;
    }
}

Result compare_directories(Progress &p, const Request &req) {
    if (req.source == "/" || req.destination == "/" || inside(req.source, req.destination) ||
        inside(req.destination, req.source) || same_object(req.version, req.directory))
        return fail(EINVAL, tr("Choose two disjoint folders", "Wybierz dwa rozłączne katalogi"));
    auto data = std::make_shared<Comparison>();
    data->roots[0] = {req.source, req.version};
    data->roots[1] = {req.destination, req.directory};
    std::vector<std::string> pending{std::string{}};
    size_t identical = 0, changes = 0;
    for (size_t index = 0; index < pending.size(); ++index) {
        if (p.stop) return cancelled();
        const auto folder = pending[index];
        auto prefix = folder.empty() ? "" : folder + "/";
        int fd[2]{-1, -1};
        file_version_t versions[2]{};
        std::set<std::string> names;
        auto r = ok();
        unsigned side = 0;
        for (; side < 2 && r.ok; ++side) {
            auto &root = data->roots[side];
            auto expected = folder.empty() ? root.version : data->rows.at(folder).sides[side].version;
            if (!expected.filesystem) continue;
            Request sub{Operation::Compare, {}, root.path + (folder.empty() ? "" : "/" + folder), {}, expected};
            r = tree_parent(sub, {}, 0, fd[side], versions[side]);
            if (r.ok && !folder.empty() && !same(expected, versions[side])) r = fail(EAGAIN, tr("directory changed", "katalog zmieniony"));
            if (r.ok) r = comparison_names(p, fd[side], versions[side], names, comparison_limit - data->rows.size());
        }
        if (r.ok) for (auto &name : names) {
            if (p.stop) { r = cancelled(); break; }
            const auto relative = prefix + name;
            auto &row = data->rows[relative];
            ++p.total_entries;
            for (unsigned i = 0; i < 2; ++i) {
                auto &entry = row.sides[i];
                auto &root = data->roots[i];
                auto result = comparison_side(req, fd[i], root.path + "/" + relative, name, entry);
                if (result.ok && entry.version.filesystem && entry.version.filesystem != root.version.filesystem)
                    result = fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
                if (!result.ok) { row.status = (i ? "B: " : "A: ") + result.detail; break; }
            }
            if (!row.status.empty()) continue;
            const auto &a = row.sides[0], &b = row.sides[1];
            bool missing = !a.mode || !b.mode;
            auto mode = a.mode ? a.mode : b.mode;
            Message only = !a.mode ? tr("B only", "Tylko B") : !b.mode ? tr("A only", "Tylko A") : "";
            if (S_ISLNK(a.mode) || S_ISLNK(b.mode)) {
                row.status = (missing ? only + ": " : "") + (S_ISLNK(a.mode) && S_ISLNK(b.mode) ? tr("Links", "Dowiązania") :
                    S_ISLNK(a.mode) ? tr("Link A", "Dowiązanie A") : tr("Link B", "Dowiązanie B"));
            } else if (!mode) row.status = tr("Entry disappeared", "Wpis zniknął");
            else if (!missing && (a.mode & S_IFMT) != (b.mode & S_IFMT)) row.status = tr("Type conflict", "Konflikt typów");
            else if (S_ISDIR(mode)) {
                if (missing) row.status = only + tr(" (folder)", " (katalog)");
                pending.push_back(relative);
            } else if (!S_ISREG(mode)) row.status = tr("Special file", "Plik specjalny");
            else if (missing) { row.status = only; row.selectable = true; }
            else {
                bool different = a.size != b.size;
                if (!different) {
                    Entry e{};
                    e.st.st_mode = a.mode;
                    e.st.st_size = a.size;
                    e.source = a.version;
                    e.staged = b.version;
                    auto result = compare_file(p, e, name, name, &different, fd[0], fd[1]);
                    if (!result.ok) { row.status = result.detail; continue; }
                }
                row.selectable = different;
                row.status = different ? tr("Different content", "Różna treść") : tr("Identical", "Identyczne");
                if (!different) ++identical;
            }
            if (row.selectable) {
                row.from = !a.mode;
                if (req.comparison && !req.comparison->checkpoint.filesystem &&
                    unchanged_comparison_path(*req.comparison, *data, relative)) {
                    const auto &previous = req.comparison->rows.at(relative);
                    row.selected = previous.selected;
                    row.skip = previous.skip;
                    row.from = previous.from;
                    row.marked = previous.marked;
                }
                ++changes;
            }
        }
        bool enumerated = r.ok;
        for (unsigned i = 0; i < 2; ++i) if (fd[i] >= 0) {
            if (r.ok) r = check({}, versions[i], fd[i]);
            finish(fd[i], r);
        }
        if (p.stop) return cancelled();
        if (!r.ok) {
            if (enumerated || folder.empty() || r.error == E2BIG) {
                r.detail += ": " + (enumerated ? (folder.empty() ? req.source + " / " + req.destination : folder)
                                              : data->roots[side - 1].path + "/" + folder);
                return r;
            }
            data->rows.at(folder).status = (side == 1 ? "A: " : "B: ") + r.detail;
        }
    }
    auto result = ok();
    result.comparison = std::move(data);
    result.detail = tr("To copy: ", "Do kopiowania: ") + std::to_string(changes) + tr(" · Identical: ", " · Identyczne: ") + std::to_string(identical);
    return result;
}

// Keep Both must leave even currently vacant names for later queue entries.
bool comparison_reserved(TransferLog &log, const std::string &destination) {
    if (!log.owner->comparison) return false;
    auto &data = *log.owner->comparison;
    for (auto &root : data.roots) {
        if (inside(destination, root.path) && destination.size() > root.path.size())
            return data.rows.count(destination.substr(root.path.size() + 1));
    }
    return true;
}

// Inside the publication epoch, also verify the complete ancestry: a pinned
// leaf directory could otherwise have been moved under a replacement root.
Result check_comparison_fence(TransferLog &log, const std::string &destination) {
    auto &journal = *log.owner;
    if (!journal.comparison) return ok();
    auto &data = *journal.comparison;
    const auto &source = log.current->source.path;
    unsigned from = inside(source, data.roots[1].path);
    auto path = source.substr(data.roots[from].path.size() + 1);
    if (data.rows.at(path).from != from || (destination != log.current->target && comparison_reserved(log, destination)))
        return fail(EEXIST, tr("Name reserved in sync plan", "Nazwa zarezerwowana w planie synchronizacji"));
    for (unsigned side = 0; side < 2; ++side) {
        auto &root = data.roots[side];
        std::vector<DirectoryLevel> levels;
        for (size_t start = 0, pos = path.find('/'); pos != path.npos; pos = path.find('/', start)) {
            auto &row = data.rows.at(path.substr(0, pos));
            levels.push_back({path.substr(start, pos - start), row.sides[side].version});
            start = pos + 1;
        }
        Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
        int fd;
        file_version_t version{};
        auto r = tree_parent(base, levels, levels.size(), fd, version);
        if (fd >= 0) finish(fd, r);
        if (!r.ok) return r;
    }
    return check(journal.path, journal.base);
}

// Reopen each component against its listing identity. Only create missing
// ancestors of selected files, and pin those identities for later siblings.
Result comparison_parent(Progress &p, UndoJournal &journal, unsigned side, const std::string &relative,
                         bool create, file_version_t &parent, std::vector<Message> &report) {
    auto &data = *journal.comparison;
    auto &root = data.roots[side];
    Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
    std::vector<DirectoryLevel> levels;
    for (size_t start = 0;;) {
        if (p.stop) return cancelled();
        int fd;
        auto r = tree_parent(base, levels, levels.size(), fd, parent);
        auto end = relative.find('/', start);
        if (r.ok && end != relative.npos) {
            auto path = relative.substr(0, end);
            auto &row = data.rows.at(path);
            auto &identity = row.sides[side].version;
            DirectoryLevel level{relative.substr(start, end - start), identity};
            level.needs_sync = create && side != row.from && row.state == SyncState::NeedsSync;
            if (!identity.filesystem && !create) r = fail(EAGAIN, tr("missing source parent", "brak katalogu źródła"));
            if (r.ok && !identity.filesystem) {
                // An interrupted mkdir without a captured identity is never
                // adopted by name. mkdirat must still prove vacancy on retry.
                row.state = SyncState::Creating;
                r = journal.save();
            }
            if (r.ok) r = tree_level(p, fd, parent, level, false);
            if (level.created) {
                report.push_back(tr("Created folder: ", "Utworzono katalog: ") + root.path + "/" + path);
                p.gate = Gate::Open;
            }
            if (level.needs_sync && level.identity.filesystem && (level.created || r.ok)) {
                identity = level.identity;
                row.state = r.ok ? SyncState::Created : SyncState::NeedsSync;
                auto saved = journal.save();
                if (!saved.ok) r = saved;
            }
            levels.push_back(std::move(level));
        }
        if (fd >= 0) finish(fd, r);
        if (!r.ok || end == relative.npos) return r;
        start = end + 1;
    }
}

Result review_comparison(UndoJournal &journal) {
    auto &data = *journal.comparison;
    data.checkpoint = journal.base;
    for (auto &[path, row] : data.rows) {
        row.selected = row.selectable = false;
        switch (row.state) {
        case SyncState::Pending: row.status = tr("Pending", "Oczekuje"); row.selected = row.selectable = true; break;
        case SyncState::Skipped: row.status = tr("Skipped", "Pominięto"); break;
        case SyncState::Done: row.status = tr("Confirmed → ", "Potwierdzono → ") + encode_path(row.publication.path); break;
        case SyncState::Existing: row.status.clear(); break;
        case SyncState::Missing: row.status = tr("Folder to create", "Katalog do utworzenia"); break;
        case SyncState::Creating: row.status = tr("Folder creation unconfirmed", "Niepotwierdzone utworzenie katalogu"); break;
        case SyncState::NeedsSync: row.status = tr("Folder created · durability uncertain", "Utworzono katalog · trwałość niepewna"); break;
        case SyncState::Created: row.status = tr("Folder created", "Utworzono katalog"); break;
        case SyncState::Active: {
            auto &item = journal.active.items.front();
            auto &steps = item.plan->steps;
            row.selected = true;
            row.selectable = !item.skipped && (steps.empty() || !steps.front().done);
            row.status = tr("Interrupted transfer · resume first", "Przerwany transfer · najpierw wznów");
            if (item.skipped) row.status = tr("Confirm skip", "Potwierdź pominięcie");
            else if (!steps.empty()) {
                auto &step = steps.front();
                if (step.done) row.status = tr("Copy confirmed · finish saving", "Kopia potwierdzona · zakończ zapis");
                else if (step.sync_failed) row.status = tr("Published · durability uncertain", "Opublikowano · trwałość niepewna");
                else if (!step.published_name.empty()) row.status = tr("Publication uncertain", "Niepewna publikacja");
                if (!step.published_name.empty()) row.status += " → " + encode_path(step.published_name);
            }
            break;
        }
        }
    }
    auto r = ok();
    r.detail = tr("Sync · resume saved plan", "Synchronizacja · wznów zapisany plan");
    r.comparison = journal.comparison;
    return r;
}

// Only a new, explicit selection in the refreshed preview can authorize a
// different document version. Directory identities and active intents stay fixed.
Result recompare(Progress &p, Request &req, UndoJournal &journal) {
    auto &data = *journal.comparison;
    auto view = review_comparison(journal);
    auto scan = compare_directories(p, req);
    if (!scan.ok) return scan;
    for (auto &[path, row] : data.rows) {
        if (row.state != SyncState::Pending && row.state != SyncState::Active) continue;
        auto found = scan.comparison->rows.find(path);
        if (row.state == SyncState::Active) {
            row.status += " · " + (found == scan.comparison->rows.end() ? tr("Missing entry", "Brak wpisu") : found->second.status);
            continue;
        }
        row.selected = row.selectable = false;
        if (found == scan.comparison->rows.end()) { row.status = tr("Missing entry", "Brak wpisu"); continue; }
        auto &now = found->second;
        row.status = tr("Compare again: ", "Ponowne porównanie: ") + now.status;
        if (!now.selectable) continue;
        bool valid = true;
        for (size_t pos = path.find('/'); pos != path.npos; pos = path.find('/', pos + 1)) {
            auto prefix = path.substr(0, pos);
            auto &old = data.rows.at(prefix);
            auto &current = scan.comparison->rows.at(prefix);
            for (unsigned side = 0; side < 2; ++side) {
                auto v = old.sides[side].version;
                auto w = current.sides[side].version;
                if ((v.filesystem || w.filesystem) && !same_object(v, w)) valid = false;
            }
        }
        if (!valid) { row.status = tr("Parent folder changed", "Zmieniono katalog nadrzędny"); continue; }
        row.selectable = row.reconsidered = true;
        if (unchanged_comparison_path(*req.comparison, *scan.comparison, path)) {
            auto &previous = req.comparison->rows.at(path);
            row.selected = previous.selected;
            row.skip = previous.skip;
            row.from = previous.from;
            row.marked = previous.marked;
        }
        if (!S_ISREG(now.sides[row.from].mode)) row.from = now.from;
        for (unsigned side = 0; side < 2; ++side) row.sides[side] = now.sides[side];
    }
    return view;
}

Result sync_document(Progress &p, UndoJournal &journal, const std::string &path, Comparison::Row &row,
                     std::vector<Message> &report) {
    auto &data = *journal.comparison;
    auto &log = journal.active;
    unsigned from = row.from, to = 1 - from;
    Request copy{Operation::Copy, data.roots[from].path + "/" + path,
                 data.roots[to].path + "/" + path, row.sides[from].version};
    copy.target_version = row.sides[to].version;
    auto r = comparison_parent(p, journal, from, path, false, copy.compared_parent, report);
    if (r.ok && !log.id) r = check(copy.source, copy.version);
    if (r.ok) r = comparison_parent(p, journal, to, path, true, copy.directory, report);
    if (!r.ok) return r;
    if (log.id) {
        r = guard_boot(log, false);
        if (r.ok && !log.items.front().skipped) r = reconcile(p, log, log.items.front());
        if (!r.ok) return r;
    }
    if (!log.id || pending_item(log, log.items.front())) {
        r = check(copy.source, copy.version);
        if (r.ok && copy.target_version.filesystem) r = check(copy.destination, copy.target_version);
        else if (r.ok) {
            struct stat st{};
            if (!lstat(copy.destination.c_str(), &st)) r = fail(EAGAIN, tr("destination appeared", "pojawił się cel"));
            else if (errno != ENOENT) r = fail(errno, tr("inspect destination", "sprawdzanie celu"));
        }
        if (!r.ok || p.stop) return r.ok ? cancelled() : r;
        if (!log.id) {
            row.state = SyncState::Active;
            r = begin_transfer(p, copy, log);
            if (!r.ok) return r;
        }
        p.irreversible = false;
        p.log = &log;
        r = execute(p, copy);
        p.log = nullptr;
        if (!r.ok || log.error || r.sync_failed || r.cleanup_failed) return r;
    }
    auto &item = log.items.front();
    if (item.skipped) {
        row.state = SyncState::Skipped;
        report.push_back(tr("Skipped: ", "Pominięto: ") + path);
    } else {
        auto &plan = *item.plan;
        if (plan.steps.empty() || !plan.steps.front().done || plan.steps.front().sync_failed)
            return fail(EAGAIN, tr("Unconfirmed copy", "Niepotwierdzona kopia"));
        row.state = SyncState::Done;
        row.publication = {plan.steps.front().published_name, plan.tree.front().staged};
        report.push_back(copy.source + " → " + branch_path(item, plan.steps.front()));
    }
    // One CAS records both the final name/version and the undo receipt.
    r = promote(log, false);
    r.published = !item.skipped;
    log = {};
    log.owner = &journal;
    return r;
}

// Paths are unique relative to disjoint roots. Reject aliased ancestors and
// hard-linked targets too: replacing one may invalidate another row's source.
Result comparison_dependencies(const Comparison &data) {
    using Key = std::pair<unsigned long, unsigned long>;
    auto key = [](file_version_t v) -> Key { return {v.filesystem, v.inode}; };
    std::set<Key> parents, sources, targets;
    for (auto &root : data.roots)
        if (!parents.insert(key(root.version)).second) return fail(EINVAL, tr("Repeated folder", "Powtórzony katalog"));
    for (auto &[path, row] : data.rows) {
        if (row.state >= SyncState::Existing) {
            for (auto &side : row.sides)
                if (side.version.filesystem && !parents.insert(key(side.version)).second)
                    return fail(EINVAL, tr("Repeated folder in plan", "Powtórzony katalog w planie"));
        } else if (row.state == SyncState::Pending || row.state == SyncState::Active) {
            auto source = row.sides[row.from].version, target = row.sides[1 - row.from].version;
            sources.insert(key(source));
            if (target.filesystem && !targets.insert(key(target)).second)
                return fail(EINVAL, tr("Shared destination file", "Wspólny plik docelowy"));
        }
    }
    for (auto &id : targets) if (sources.count(id)) return fail(EINVAL, tr("Destination is another copy source", "Cel jest źródłem innej kopii"));
    return ok();
}

// Nested mounts are excluded by compare_directories and archive_comparison.
// Each document is staged independently on the destination root's filesystem.
Result comparison_capacity(Progress &p, UndoJournal &journal, const std::vector<std::string> &queue) {
    auto &data = *journal.comparison;
    auto valid = comparison_dependencies(data);
    if (!valid.ok) return valid;
    TransferPlan plans[2];
    const bool shared = data.roots[0].version.filesystem == data.roots[1].version.filesystem;
    std::set<std::string> missing[2];
    auto append = [](TransferPlan &plan, Entry entry) -> TransferPlan::Step & {
        auto &step = plan.steps.emplace_back();
        step.index = plan.tree.size();
        plan.tree.push_back(std::move(entry));
        step.end = plan.tree.size();
        return step;
    };
    for (const auto &path : queue) {
        if (p.stop) return cancelled();
        const auto &row = data.rows.at(path);
        const unsigned from = row.from, to = 1 - from;
        auto &plan = plans[shared ? 0 : to];
        plan.destination_parent = data.roots[to];
        const TransferPlan::Step *active = nullptr;
        if (row.state == SyncState::Active) {
            const auto &item = journal.active.items.front();
            if (!pending_item(journal.active, item)) continue;
            if (!item.plan->steps.empty()) active = &item.plan->steps.front();
            // Reconciliation owns a staged or possibly published document.
            if (active && (active->ready || !active->published_name.empty())) continue;
        }
        Entry file{};
        file.source = row.sides[from].version;
        // The shared pool may see sources from either root during sparse scans.
        file.suffix = data.roots[from].path + "/" + path;
        auto inspect = [&](unsigned side) {
            const auto &root = data.roots[side];
            Request base{Operation::DirectoryTree, {}, root.path, {}, root.version};
            std::vector<DirectoryLevel> levels;
            size_t start = 0;
            std::string absent;
            for (size_t end = path.find('/'); end != path.npos; end = path.find('/', start)) {
                auto prefix = path.substr(0, end);
                auto identity = data.rows.at(prefix).sides[side].version;
                if (identity.filesystem) levels.push_back({path.substr(start, end - start), identity});
                else {
                    if (side == from) return fail(EAGAIN, tr("missing source parent", "brak katalogu źródła"));
                    if (absent.empty()) absent = path.substr(start, end - start);
                    if (missing[side].insert(prefix).second) {
                        Entry folder{};
                        folder.st.st_mode = S_IFDIR;
                        append(plan, std::move(folder));
                    }
                }
                start = end + 1;
            }
            int fd;
            file_version_t parent{};
            auto r = tree_parent(base, levels, levels.size(), fd, parent);
            auto expected = row.sides[side].version;
            if (r.ok && parent.filesystem != root.version.filesystem) r = fail(EXDEV, tr("nested mount", "zagnieżdżone montowanie"));
            if (r.ok && !expected.filesystem) {
                struct stat st{};
                if (absent.empty()) absent = path.substr(start);
                if (!retry([&] { return fstatat(fd, absent.c_str(), &st, AT_SYMLINK_NOFOLLOW); }))
                    r = fail(EAGAIN, tr("destination appeared", "pojawił się cel"));
                else if (errno != ENOENT) r = fail(errno, tr("inspect destination", "sprawdzanie celu"));
            } else if (r.ok) {
                const auto full = root.path + "/" + path;
                if (side == from && retry([&] { return lstat(full.c_str(), &file.st); })) r = fail(errno, tr("inspect source", "kontrola źródła"));
                if (r.ok) r = check(full, expected);
            }
            if (fd >= 0) finish(fd, r);
            return r;
        };
        auto r = inspect(from);
        if (r.ok) r = inspect(to);
        if (!r.ok) {
            r.detail = encode_path(path) + ": " + r.detail;
            return r;
        }
        auto &step = append(plan, std::move(file));
        // Until a conflict decision is durable, Keep Both is possible. Never
        // finance a later stage with an unconfirmed replacement.
        if (active && active->replace.filesystem) {
            step.replace = active->replace;
            step.target_links = active->target_links;
            step.reclaim_sectors = active->reclaim_sectors;
        }
    }
    auto result = ok();
    for (auto &plan : plans) {
        if (plan.steps.empty()) continue;
        auto r = plan_capacity(p, plan, {}, false, true, true);
        if (!r.ok && r.error != ENOSPC) return r;
        if (result.capacity.state == SpaceState::None) result.capacity = p.capacity;
        else result.second_capacity = p.capacity;
        if (!r.ok) {
            result.ok = false;
            result.error = r.error;
            result.detail = r.detail;
        }
    }
    if (result.capacity.state == SpaceState::None) result.capacity.state = SpaceState::Estimate;
    return result;
}

Result synchronize(Progress &p, Request &req) {
    if (!req.comparison) return fail(EINVAL, tr("comparison", "porównanie"));
    UndoJournal journal;
    auto &preview = *req.comparison;
    const bool fresh = !preview.checkpoint.filesystem;
    const bool estimate = req.operation == Operation::EstimateSync;
    auto r = fresh && estimate ? ok() : journal.load(true);
    if (!r.ok) return r;
    // A preview only needs the checkpoint snapshot. Do not lock history
    // across sparse reads; execution loads and validates it again.
    if (estimate && journal.fd >= 0) {
        close(journal.fd);
        journal.fd = -1;
    }
    if (fresh) {
        if ((!estimate && req.operation != Operation::Synchronize) || journal.comparison || journal.active.id || journal.trash.id)
            return fail(EBUSY, tr("Check unfinished operation in history", "Sprawdź niedokończoną operację w historii"));
        struct stat st{};
        if (!estimate && (!fstatat(journal.fd, "rename", &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT))
            return fail(EBUSY, tr("Check rename journal", "Sprawdź dziennik zmiany nazw"));
        journal.comparison = std::make_shared<Comparison>();
        auto &plan = *journal.comparison;
        for (unsigned i = 0; i < 2; ++i) plan.roots[i] = preview.roots[i];
        for (auto &[path, row] : preview.rows) {
            if (!row.selected && !row.skip) continue;
            if (!row.selectable || row.from > 1 || !S_ISREG(row.sides[row.from].mode))
                return fail(EINVAL, tr("Invalid source", "Nieprawidłowe źródło"));
            auto &file = plan.rows.emplace(path, row).first->second;
            file.state = row.skip ? SyncState::Skipped : SyncState::Pending;
            for (size_t pos = path.find('/'); pos != path.npos; pos = path.find('/', pos + 1)) {
                auto prefix = path.substr(0, pos);
                auto &parent = plan.rows.try_emplace(prefix, preview.rows.at(prefix)).first->second;
                if (!S_ISDIR(parent.sides[row.from].mode)) return fail(EINVAL, tr("Missing source folder", "Brak katalogu źródłowego"));
                parent.from = row.from;
                parent.state = parent.sides[1 - row.from].mode ? SyncState::Existing : SyncState::Missing;
            }
        }
    } else if (!journal.comparison || !same(preview.checkpoint, journal.base))
        return fail(EAGAIN, tr("Plan changed — reopen history", "Zmieniono plan — otwórz historię ponownie"));
    if (req.operation == Operation::DiscardComparison) {
        if (!p.commit()) return cancelled();
        journal.comparison.reset();
        r = journal.active.id ? promote(journal.active, false) : journal.save();
        if (r.ok) r.detail = tr("Plan discarded. Files and folders retained.", "Porzucono plan. Zachowano pliki i katalogi.");
        return r;
    }
    auto &data = *journal.comparison;
    // Creating the volatile-volume cookie is itself a write.
    if (!fresh) r = comparison_boot(data, false);
    if (!r.ok) return r;
    if (req.operation == Operation::Recompare) return recompare(p, req, journal);
    std::vector<std::string> queue;
    std::string skipped;
    size_t omitted = 0;
    for (auto &[path, row] : data.rows) {
        auto it = preview.rows.find(path);
        bool selected = it != preview.rows.end() && it->second.selectable && it->second.selected;
        if (row.state == SyncState::Active) {
            if (req.skip_active && !selected) {
                skipped = path;
                row.state = SyncState::Skipped;
            } else if (it != preview.rows.end() && it->second.selected) queue.insert(queue.begin(), path);
            else return fail(EBUSY, tr("Select interrupted transfer first", "Najpierw zaznacz przerwany transfer"));
        } else if (row.state == SyncState::Pending && it != preview.rows.end() && it->second.skip) {
            row.state = SyncState::Skipped;
            ++omitted;
        } else if (row.state == SyncState::Pending && selected) {
            row.from = it->second.from;
            if (it->second.reconsidered) for (unsigned side = 0; side < 2; ++side) row.sides[side] = it->second.sides[side];
            if (row.from > 1 || !S_ISREG(row.sides[row.from].mode)) return fail(EINVAL, tr("Invalid source", "Nieprawidłowe źródło"));
            queue.push_back(path);
        }
    }
    if (queue.empty() && skipped.empty() && !omitted) return fail(EINVAL, tr("No documents selected", "Brak zaznaczonych dokumentów"));
    p.count = queue.size();
    r = comparison_capacity(p, journal, queue);
    if (estimate || !r.ok) {
        if (!estimate && r.error != ECANCELED) r.comparison = req.comparison;
        return r;
    }
    if (p.stop) return cancelled();
    if (fresh) {
        r = comparison_boot(data, true);
        if (!r.ok) return r;
    }
    if (!skipped.empty()) {
        if (!p.commit()) return cancelled();
        r = promote(journal.active, false);
        journal.active = {};
        journal.active.owner = &journal;
    } else r = journal.save();
    if (!r.ok) return r;
    auto summary = ok();
    if (!skipped.empty()) summary.report.push_back(tr("Skipped interrupted transfer: ", "Pominięto przerwany transfer: ") + skipped);
    size_t done = 0;
    for (auto &path : queue) {
        p.gate = Gate::Open;
        if (p.stop) { r = cancelled(); break; }
        ++p.item;
        show_capacity(p, {});
        auto &row = data.rows.at(path);
        r = sync_document(p, journal, path, row, summary.report);
        if (!r.ok && r.capacity.state == SpaceState::None) r.capacity = p.capacity;
        summary.published |= r.published;
        if (!r.ok) {
            summary.report.push_back(path + ": " + r.detail);
            summary.report.insert(summary.report.end(), r.report.begin(), r.report.end());
            break; // Never checkpoint again after an indeterminate save.
        }
        if (row.state == SyncState::Done) ++done;
    }
    size_t waiting = 0;
    for (auto &[path, row] : data.rows) if (row.state == SyncState::Pending || row.state == SyncState::Active) ++waiting;
    if (r.ok && !waiting) {
        journal.comparison.reset();
        r = journal.save();
    }
    summary.ok = r.ok;
    summary.error = r.error;
    summary.capacity = r.capacity;
    summary.sync_failed = r.sync_failed;
    summary.cleanup_failed = r.cleanup_failed;
    summary.detail = tr("Copied: ", "Skopiowano: ") + std::to_string(done) + "/" + std::to_string(queue.size());
    if (!r.ok) summary.report.push_back(r.detail);
    if (waiting || !r.ok) summary.report.push_back(tr("Open history to review and resume sync.", "Otwórz historię, aby sprawdzić i wznowić synchronizację."));
    if (r.ok) {
        summary.history_loaded = true;
        for (auto &group : journal.groups) summary.history.push_back(group.describe());
    }
    return summary;
}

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
    if (op == Operation::History && !job.progress_.stop) {
        Session::Publication cursor;
        Session::SessionJournal journal(cursor, Session::name());
        using State = Session::SessionJournal::State;
        auto state = journal.inspect();
        if (state != State::Clear) job.result_.session_pending = state == State::Prepared ?
            tr("Window session: staged, awaiting publication", "Sesja okien: przygotowana, oczekuje na publikację") :
            state == State::Published ? tr("Window session: awaiting sync", "Sesja okien: oczekuje na synchronizację") :
            tr("Window session: check the profile and pending file", "Sesja okien: sprawdź profil i plik pending");
    }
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
    request_.clipboard_bytes.reset();
    request_.archive.reset();
    if (!progress_.count && result_.ok && !result_.published && progress_.cancelled()) return cancelled();
    return std::move(result_);
}

} // namespace Szponter::FileOperations
