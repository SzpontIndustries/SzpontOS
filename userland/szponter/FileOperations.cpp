#include "FileOperations.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <algorithm>

namespace Szponter::FileOperations {
namespace {

Result fail(int error, const char *where) {
    const char *reason = error == EAGAIN ? "file or folder changed" :
                         error == ELOOP ? "unexpected symbolic link" : strerror(error);
    return {false, error, std::string(where) + ": " + reason,
            error == EAGAIN || error == EEXIST || error == ENOTEMPTY || error == ELOOP ||
            error == ENOENT || error == ENOTDIR};
}

Result ok() { return {true, 0, {}}; }
Result cancelled() { return {false, ECANCELED, "Operation cancelled."}; }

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
    if (close(fd) && r.ok) r = fail(errno, "close");
}

void flush(int fd, Result &r) {
    if (r.ok && retry([&] { return fsync(fd); })) r = fail(errno, "sync destination");
}

bool same(const file_version_t &a, const file_version_t &b) {
    return a.filesystem && a.filesystem == b.filesystem && a.inode == b.inode &&
           a.generation == b.generation && a.changes == b.changes;
}

Result check(const std::string &path, const file_version_t &expected, int fd = -1) {
    file_version_t actual{};
    if (retry([&] { return fd < 0 ? szpont_lversion(path.c_str(), &actual) : fversion(fd, &actual); }))
        return fail(errno == ENOENT ? EAGAIN : errno, "verify object");
    return same(actual, expected) ? ok() : fail(EAGAIN, "object changed");
}

bool fits(const std::string &path) {
    if (path.empty() || path.size() >= 256 || std::count(path.begin(), path.end(), '/') > 64) return false;
    auto leaf = path.substr(path.find_last_of('/') + 1);
    return !leaf.empty() && leaf.size() < 128 && leaf != "." && leaf != "..";
}

// Preorder: parent indices survive vector growth. Reverse order is safe for
// both directory finalization and removal, without enumerating a live tree.
struct Entry {
    std::string suffix, link;
    size_t parent;
    struct stat st{};
    file_version_t source{}, staged{};
};
using Tree = std::vector<Entry>;

size_t payload(const Entry &e) {
    return S_ISREG(e.st.st_mode) ? e.st.st_size : e.link.size();
}

Result snapshot(Progress &progress, Tree &tree, const std::string &root, const std::string &suffix = {}, size_t parent = 0) {
    if (progress.cancelled()) return cancelled();
    std::string path = root + suffix;
    if (!fits(path)) return fail(ENAMETOOLONG, "source path");
    size_t index = tree.size();
    Entry e{suffix, {}, parent};
    auto epoch = szpont_tree_epoch();
    if (retry([&] { return szpont_lversion(path.c_str(), &e.source); }) ||
        retry([&] { return lstat(path.c_str(), &e.st); }))
        return fail(errno == ENOENT ? EAGAIN : errno, "inspect source");
    if (e.st.st_ino != e.source.inode) return fail(EAGAIN, "source replaced");
    if (index && tree.front().source.filesystem != e.source.filesystem) return fail(EXDEV, "nested mount");
    std::vector<std::string> names;
    Result r = ok();
    if (S_ISDIR(e.st.st_mode)) {
        int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); });
        if (fd < 0) return fail(errno, "open directory");
        DIR *dir = fdopendir(fd);
        if (!dir) { r = fail(errno ? errno : ENOMEM, "open directory stream"); finish(fd, r); return r; }
        r = check(path, e.source, fd);
        while (r.ok) {
            if (progress.cancelled()) { r = cancelled(); break; }
            errno = 0;
            auto *d = readdir(dir);
            if (!d) {
                if (errno == EINTR) continue;
                if (errno) r = fail(errno, "read directory");
                break;
            }
            if (!strcmp(d->d_name, ".") || !strcmp(d->d_name, "..")) continue;
            if (!d->d_name[0] || strchr(d->d_name, '/')) { r = fail(EIO, "invalid directory entry"); break; }
            names.emplace_back(d->d_name);
        }
        if (closedir(dir) && r.ok) r = fail(errno, "close directory");
        if (!r.ok) return r;
    } else if (S_ISLNK(e.st.st_mode)) {
        char target[256];
        auto n = retry([&] { return readlink(path.c_str(), target, sizeof(target)); });
        if (n < 0) return fail(errno, "read link");
        if (n >= (ssize_t)sizeof(target)) return fail(ENAMETOOLONG, "link target");
        // Unlike file/directory reads, readlink is path-based. Reject even a
        // temporary substitution followed by restoration of the original link.
        if (!n || n != e.st.st_size || epoch != szpont_tree_epoch()) return fail(EAGAIN, "link changed");
        e.link.assign(target, n);
    } else if (!S_ISREG(e.st.st_mode)) return fail(EOPNOTSUPP, "special file");
    r = check(path, e.source);
    if (!r.ok) return r;
    tree.push_back(e);
    ++progress.total_entries;
    progress.total_bytes += payload(e);
    for (const auto &name : names) {
        r = snapshot(progress, tree, root, suffix + "/" + name, index);
        if (!r.ok) return r;
    }
    return ok();
}

Result copy_file(Progress &progress, Entry &e, const std::string &src, const std::string &dst) {
    int in = retry([&] { return open(src.c_str(), O_RDONLY | O_NOFOLLOW); });
    if (in < 0) return fail(errno, "open source");
    Result r = check(src, e.source, in);
    int out = -1;
    if (r.ok) {
        out = retry([&] { return open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600); });
        if (out < 0) r = fail(errno, "create file");
    }
    if (r.ok && retry([&] { return fversion(out, &e.staged); })) r = fail(errno, "identify file");
    struct stat initial{};
    if (r.ok && retry([&] { return fstat(out, &initial); })) r = fail(errno, "inspect staged file");
    if (r.ok && (e.staged.changes || initial.st_size || initial.st_nlink != 1)) {
        e.staged = {};
        r = fail(EAGAIN, "staging file changed");
    }
    char buffer[32768];
    off_t remaining = e.st.st_size;
    while (r.ok) {
        if (progress.cancelled()) { r = cancelled(); break; }
        auto n = retry([&] { return read(in, buffer, sizeof(buffer)); });
        if (n < 0) { r = fail(errno, "read file"); break; }
        if (n > remaining || (!n && remaining)) { r = fail(EAGAIN, "source size changed"); break; }
        if (!n) break;
        remaining -= n;
        for (ssize_t done = 0; done < n;) {
            if (progress.cancelled()) { r = cancelled(); break; }
            auto wrote = retry([&] { return write(out, buffer + done, n - done); });
            if (wrote <= 0) { r = fail(wrote ? errno : EIO, "write file"); break; }
            done += wrote;
            progress.bytes += wrote;
            ++e.staged.changes; // one filesystem write per bounded request
        }
    }
    if (r.ok) r = check(src, e.source, in);
    finish(in, r);
    if (out >= 0) {
        mode_t mode = e.st.st_mode & 0777;
        if (r.ok && mode != (initial.st_mode & 0777)) {
            if (retry([&] { return fchmod(out, mode); })) r = fail(errno, "set file permissions");
            else ++e.staged.changes;
        }
        flush(out, r);
        if (r.ok) r = check(dst, e.staged, out);
        finish(out, r);
    }
    return r;
}

Result validate(Progress &progress, const Tree &tree, const std::string &root, bool staged) {
    for (const auto &e : tree) {
        if (progress.cancelled()) return cancelled();
        auto r = check(root + e.suffix, staged ? e.staged : e.source);
        if (!r.ok) return r;
    }
    return ok();
}

Result check_removal(Progress &progress, const Tree &tree, size_t index, const std::string &root,
                     const std::string &folder, const file_version_t &directory) {
    int fd = retry([&] { return open(folder.c_str(), O_RDONLY | O_DIRECTORY); });
    if (fd < 0) return fail(errno, "open parent");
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

Result erase(Progress &progress, Tree &tree, const std::string &root, bool staged, const std::string &published = {},
             const file_version_t *directory = nullptr) {
    if (staged) progress.phase = Phase::Cleanup;
    Result result = ok();
    const auto folder = root.substr(0, root.find_last_of('/') + 1);
    for (size_t i = tree.size(); i-- > 0;) {
        auto &e = tree[i];
        auto &v = staged ? e.staged : e.source;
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
                if (!removed.ok) break;
            } else if (!published.empty()) {
                epoch = szpont_tree_epoch();
                removed = check(published + e.suffix, e.staged);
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
            removed = fail(errno, "conditional removal");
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
        if (!staged) {
            ++progress.entries;
            progress.bytes += payload(e);
        }
        if (i) {
            ++parent.changes;
            // Both backends bump the inode version when a hard link goes away.
            if (!staged && S_ISREG(e.st.st_mode) && e.st.st_nlink > 1)
                for (size_t j = 0; j < i; ++j)
                    if (same(tree[j].source, v)) ++tree[j].source.changes;
        }
    }
    return result;
}

Result stage(Progress &progress, Tree &tree, const std::string &src, const std::string &tmp) {
    progress.phase = Phase::Copying;
    for (size_t i = 0; i < tree.size(); ++i) {
        if (progress.cancelled()) return cancelled();
        auto &e = tree[i];
        std::string path = tmp + e.suffix;
        if (!fits(path)) return fail(ENAMETOOLONG, "temporary path");
        if (i) {
            auto &parent = tree[e.parent];
            auto r = check(tmp + parent.suffix, parent.staged);
            if (!r.ok) return r;
        }
        Result r = ok();
        if (S_ISREG(e.st.st_mode)) r = copy_file(progress, e, src + e.suffix, path);
        else if (retry([&] { return szpont_stage(path.c_str(), e.link.empty() ? nullptr : e.link.c_str(), &e.staged); }))
            r = fail(errno, "create directory or link");
        if (i && e.staged.filesystem) ++tree[e.parent].staged.changes;
        if (!r.ok) return r;
        ++progress.entries;
        progress.bytes += e.link.size();
    }
    for (auto it = tree.rbegin(); it != tree.rend(); ++it) {
        if (progress.cancelled()) return cancelled();
        if (!S_ISDIR(it->st.st_mode)) continue;
        std::string path = tmp + it->suffix;
        int fd = retry([&] { return open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW); });
        if (fd < 0) return fail(errno, "open staged directory");
        auto r = check(path, it->staged, fd);
        mode_t mode = it->st.st_mode & 0777;
        if (r.ok && mode != 0700) {
            if (retry([&] { return fchmod(fd, mode); })) r = fail(errno, "set directory permissions");
            else ++it->staged.changes;
        }
        flush(fd, r);
        finish(fd, r);
        if (!r.ok) return r;
    }
    return ok();
}

Result publish_copy(Progress &progress, const std::string &src, const std::string &dst, const Transfer &expected) {
    Tree tree;
    auto r = snapshot(progress, tree, src);
    if (!r.ok) return r;
    if (!same(tree.front().source, expected.source)) return fail(EAGAIN, "source replaced");
    for (const auto &entry : tree) {
        if (progress.cancelled()) return cancelled();
        if (!fits(dst + entry.suffix)) return fail(ENAMETOOLONG, "destination path");
    }
    auto prefix = dst.substr(0, dst.find_last_of('/') + 1);
    std::string parent = prefix.empty() ? "." : prefix;
    int fd = retry([&] { return open(parent.c_str(), O_RDONLY | O_DIRECTORY); });
    if (fd < 0) return fail(errno, "open destination directory");
    r = check(parent, expected.directory, fd);
    if (!r.ok) { finish(fd, r); return r; }
    std::string tmp;
    for (unsigned attempt = 0; attempt < 100; ++attempt) {
        tmp = prefix + ".szp-" + std::to_string(getpid()) + "-" + std::to_string(attempt);
        if (tmp == dst) continue;
        r = stage(progress, tree, src, tmp);
        if (r.ok || tree.front().staged.filesystem || (r.error != EEXIST && r.error != ELOOP)) break;
    }
    flush(fd, r);
    bool published = false;
    if (r.ok) {
        progress.phase = Phase::Verifying;
        // The backend checks this fence while holding the rename lock. A
        // concurrent unrelated write may require another validation pass.
        for (int pass = 0; pass < 8; ++pass) {
            auto epoch = szpont_tree_epoch();
            file_version_t directory{};
            if (retry([&] { return fversion(fd, &directory); })) { r = fail(errno, "identify destination"); break; }
            r = validate(progress, tree, src, false);
            if (r.ok) r = validate(progress, tree, tmp, true);
            if (!r.ok) break;
            if (!progress.commit()) { r = cancelled(); break; }
            progress.phase = Phase::Publishing;
            if (!retry([&] { return szpont_publish_tree(tmp.c_str(), dst.c_str(), &tree.front().staged, &directory, epoch); })) {
                published = true;
                break;
            }
            r = fail(errno, "publish destination");
            if (r.error != EAGAIN) {
                // A failed final flush may follow a successful rename. Never
                // remove the source on this ambiguous durability path.
                file_version_t actual{};
                published = !r.conflict && !szpont_lversion(dst.c_str(), &actual) &&
                            same(actual, tree.front().staged) &&
                            szpont_lversion(tmp.c_str(), &actual) && errno == ENOENT;
                break;
            }
            progress.gate = Gate::Open;
            progress.phase = Phase::Verifying;
        }
    }
    if (published) flush(fd, r);
    finish(fd, r);
    if (!published) {
        auto cleanup = erase(progress, tree, tmp, true);
        if (!cleanup.ok) {
            r.cleanup_failed = true;
            r.detail += "; temporary data retained: " + tmp;
        }
        return r;
    }
    if (expected.moving) {
        progress.phase = Phase::Verifying;
        if (r.ok) r = validate(progress, tree, dst, true);
        if (r.ok) r = validate(progress, tree, src, false);
        if (r.ok) {
            progress.entries = 0;
            progress.bytes = 0;
            r = erase(progress, tree, src, false, dst);
        }
        r.source_retained = !r.ok && !r.partial && !r.published;
    }
    r.published = true;
    return r;
}

Result transfer(Progress &progress, const std::string &src, const std::string &dst, const Transfer &expected) {
    if (!fits(src) || !fits(dst)) return fail(ENAMETOOLONG, "invalid path");
    struct stat st{};
    if (retry([&] { return lstat(src.c_str(), &st); })) return fail(errno, "inspect source");
    if (S_ISDIR(st.st_mode) && descendant(src, dst)) return fail(EINVAL, "destination is inside source");
    if (expected.moving && expected.source.filesystem == expected.directory.filesystem) {
        for (int pass = 0; pass < 8; ++pass) {
            if (!progress.commit()) return cancelled();
            progress.phase = Phase::Publishing;
            auto epoch = szpont_tree_epoch();
            if (!szpont_publish_tree(src.c_str(), dst.c_str(), &expected.source, &expected.directory, epoch))
                return {true, 0, {}, false, true};
            int error = errno;
            if (error == EINTR || (error == EAGAIN && epoch != szpont_tree_epoch())) continue;
            auto r = fail(error, "move source");
            // A final inode flush can fail after the directory entry moved.
            file_version_t actual{};
            r.published = !r.conflict && !szpont_lversion(dst.c_str(), &actual) && same(actual, expected.source)
                          && szpont_lversion(src.c_str(), &actual) && errno == ENOENT;
            return r;
        }
        return fail(EAGAIN, "move interrupted by filesystem changes");
    }
    return publish_copy(progress, src, dst, expected);
}

} // namespace

struct Removal {
    std::string path;
    file_version_t directory;
    Tree tree;
    size_t bytes{};
};

static Result prepare_remove(Progress &progress, const std::string &path, const file_version_t &source,
                      const file_version_t &directory, RemovePlan &plan) {
    plan.reset();
    auto pending = std::make_shared<Removal>();
    pending->path = path;
    pending->directory = directory;
    auto r = check(path, source);
    if (r.ok) r = snapshot(progress, pending->tree, path);
    if (!r.ok) return r;
    if (!same(pending->tree.front().source, source)) return fail(EAGAIN, "source replaced");
    pending->bytes = progress.total_bytes;
    progress.phase = Phase::Verifying;
    r = check_removal(progress, pending->tree, pending->tree.size() - 1, path,
                      path.substr(0, path.find_last_of('/') + 1), directory);
    if (r.ok) plan = std::move(pending);
    return r;
}

static Result commit_remove(Progress &progress, RemovePlan plan) {
    if (!plan || plan->tree.empty()) return fail(EINVAL, "invalid removal plan");
    Tree tree;
    tree.swap(plan->tree);
    progress.total_entries = tree.size();
    progress.total_bytes = plan->bytes;
    progress.phase = Phase::Verifying;
    return erase(progress, tree, plan->path, false, {}, &plan->directory);
}

Executor::~Executor() {
    if (active_) {
        cancel();
        pthread_join(worker_, nullptr);
    }
}

int Executor::start(Request request) {
    if (active_) return EBUSY;
    request_ = std::move(request);
    progress_.phase = Phase::Scanning;
    progress_.gate = Gate::Open;
    progress_.entries = 0;
    progress_.bytes = 0;
    progress_.total_entries = 0;
    progress_.total_bytes = 0;
    // The default 64 KiB stack is too small for a 64-level snapshot.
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
    Gate expected = Gate::Open;
    progress_.gate.compare_exchange_strong(expected, Gate::Cancelled);
}

void *Executor::run(void *self) {
    auto &job = *static_cast<Executor *>(self);
    auto &request = job.request_;
    auto &progress = job.progress_;
    if (request.operation == Operation::PrepareDelete)
        job.result_ = prepare_remove(progress, request.source, request.version, request.directory, request.plan);
    else if (request.operation == Operation::Delete)
        job.result_ = commit_remove(progress, std::move(request.plan));
    else
        job.result_ = transfer(progress, request.source, request.destination,
                               {request.version, request.directory, request.operation != Operation::Copy});
    progress.phase = Phase::Finished;
    return nullptr;
}

Result Executor::join(RemovePlan &plan) {
    if (!active_) return fail(EINVAL, "no active operation");
    pthread_join(worker_, nullptr);
    active_ = false;
    plan = std::move(request_.plan);
    if (plan && progress_.cancelled()) return cancelled();
    return std::move(result_);
}

} // namespace Szponter::FileOperations
