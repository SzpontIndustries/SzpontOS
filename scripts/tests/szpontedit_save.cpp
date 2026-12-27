// Run in a private temporary directory (make check-szpontedit-host).
#include <sys/stat.h>
#include <SzpontUI/Core/TextLimits.hpp>
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <utility>
#include <unistd.h>

// Linux host adapter for the versioned sibling operations used by the model.
struct file_version_t { unsigned long filesystem, inode, generation, changes; };
static bool fail_lookup;
static file_version_t version_of(const struct stat &s) {
    return {s.st_dev, s.st_ino, static_cast<unsigned long>(s.st_mtim.tv_sec),
            static_cast<unsigned long>(s.st_mtim.tv_nsec) ^ (s.st_nlink << 32) ^ s.st_mode};
}
static int fversion(int fd, file_version_t *v) {
    struct stat s{};
    if (fstat(fd, &s)) return -1;
    *v = version_of(s);
    return 0;
}
static int szpont_lversion(const char *path, file_version_t *v) {
    if (std::exchange(fail_lookup, false)) { errno = EIO; return -1; }
    struct stat s{};
    if (lstat(path, &s)) return -1;
    *v = version_of(s);
    return 0;
}
static unsigned long szpont_tree_epoch() { return std::filesystem::hash_value(std::filesystem::current_path()); }
static int szpont_publish_sibling(const char *from, const char *to, const file_version_t *source,
                                  const file_version_t *dest, const file_version_t *dir, unsigned long epoch) {
    auto matches = [](const char *path, const file_version_t *expected) {
        file_version_t v{};
        if (szpont_lversion(path, &v)) return !expected && errno == ENOENT;
        return expected && v.filesystem == expected->filesystem && v.inode == expected->inode &&
               v.generation == expected->generation && v.changes == expected->changes;
    };
    if (epoch != szpont_tree_epoch() || !matches(std::filesystem::path(from).parent_path().c_str(), dir) ||
        !matches(from, source) || (to && !matches(to, dest))) {
        errno = EAGAIN;
        return -1;
    }
    return to ? rename(from, to) : unlink(from);
}

#include "szpontedit_document.cpp"
using SzpontEdit::Destination;
using SzpontEdit::FileResult;
using SzpontEdit::StoreResult;
using SzpontEdit::same_file;
using SzpontEdit::same_ownership;

struct Document : SzpontEdit::Document {
    explicit Document(const Destination &opened) {
        path = opened.path;
        identity = opened.expected;
        saved = opened.before;
        version = opened.version;
        parent = opened.parent;
        assert(baseline.decode(saved));
    }
    static SzpontEdit::Buffer decode(const std::string &text) {
        SzpontEdit::Buffer buffer;
        assert(buffer.decode(text));
        return buffer;
    }
    bool dirty(const std::string &text) const { return SzpontEdit::Document::dirty(decode(text)); }
    StoreResult save(const Destination &target, const std::string &text, std::string &error) {
        return SzpontEdit::Document::save(target, decode(text), error);
    }
};

static int directories, files, renames;
static bool fail_directory, fail_file;
static int fchmod_error;
static mode_t fchmod_mode_xor;
static std::function<void()> after_file_sync;
static int temporary_fd = -1;
static int create_error, write_error, close_error;

extern "C" int __real_openat(int, const char *, int, ...);
extern "C" int __wrap_openat(int dir, const char *name, int flags, mode_t mode) {
    if (!(flags & O_CREAT)) return __real_openat(dir, name, flags);
    assert(temporary_fd == -1);
    if (create_error) {
        errno = std::exchange(create_error, 0);
        return -1;
    }
    temporary_fd = __real_openat(dir, name, flags, mode);
    return temporary_fd;
}

extern "C" ssize_t __real_write(int fd, const void *data, size_t count);
extern "C" ssize_t __wrap_write(int fd, const void *data, size_t count) {
    if (fd != temporary_fd || !write_error) return __real_write(fd, data, count);
    // Commit a real prefix before failing the next write.
    if (lseek(fd, 0, SEEK_CUR) == 0) {
        assert(count > 3);
        return __real_write(fd, data, 3);
    }
    assert(lseek(fd, 0, SEEK_CUR) == 3);
    errno = std::exchange(write_error, 0);
    return -1;
}

extern "C" int __real_close(int fd);
extern "C" int __wrap_close(int fd) {
    int result = __real_close(fd);
    if (fd == temporary_fd) {
        temporary_fd = -1;
        if (close_error) {
            assert(result == 0);
            errno = std::exchange(close_error, 0);
            return -1;
        }
    }
    return result;
}

extern "C" int __real_fchmod(int fd, mode_t mode);
extern "C" int __wrap_fchmod(int fd, mode_t mode) {
    if (fchmod_error) {
        assert((fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR);
        errno = std::exchange(fchmod_error, 0);
        return -1;
    }
    // Simulate success with different permissions on the actual temporary inode.
    return __real_fchmod(fd, mode ^ std::exchange(fchmod_mode_xor, 0));
}

extern "C" int __real_rename(const char *from, const char *to);
enum class Failure { None, Before, After, Unreadable, External };
static Failure failure;
extern "C" int __wrap_rename(const char *from, const char *to) {
    ++renames;
    auto fault = std::exchange(failure, Failure::None);
    if (fault == Failure::None) return __real_rename(from, to);
    if (fault != Failure::Before) assert(__real_rename(from, to) == 0);
    if (fault == Failure::Unreadable) fail_lookup = true;
    if (fault == Failure::External) std::ofstream(to) << "external";
    errno = EIO;
    return -1;
}

enum class Change { None, Uid, Gid };
static Change temporary_change;

static void change_owner(struct stat &st, Change change) {
    if (change == Change::Uid) st.st_uid ^= 1;
    if (change == Change::Gid) st.st_gid ^= 1;
}

extern "C" int __real_fstat(int fd, struct stat *st);
extern "C" int __wrap_fstat(int fd, struct stat *st) {
    int result = __real_fstat(fd, st);
    // Only staging opens a read/write descriptor during a save.
    if (result == 0 && temporary_change != Change::None && (fcntl(fd, F_GETFL) & O_ACCMODE) == O_RDWR)
        change_owner(*st, temporary_change);
    return result;
}

extern "C" int __real_fsync(int fd);
extern "C" int __wrap_fsync(int fd) {
    struct stat st {};
    assert(fstat(fd, &st) == 0);
    bool directory = S_ISDIR(st.st_mode);
    ++(directory ? directories : files);
    bool &fail = directory ? fail_directory : fail_file;
    if (fail) {
        fail = false;
        errno = EIO;
        return -1;
    }
    int result = __real_fsync(fd);
    if (result == 0 && !directory && after_file_sync)
        std::exchange(after_file_sync, nullptr)();
    return result;
}

static void put(const std::string &path, const std::string &text) {
    std::ofstream out(path);
    out << text;
    out.close();
    assert(out.good());
}

static void check(const Document &doc, const std::string &path, const std::string &text, bool pending) {
    Destination disk(path);
    assert(disk.state == FileResult::Ok && disk.before == text && doc.saved == text);
    assert(doc.path == path && same_file(doc.identity, disk.expected));
    assert(doc.identity.st_mode == disk.expected.st_mode);
    assert(doc.identity.st_uid == disk.expected.st_uid && doc.identity.st_gid == disk.expected.st_gid);
    assert(doc.sync_pending == pending && doc.dirty(text) == pending);
}

static void exercise(bool save_as) {
    put("original", "old");
    Destination opened("original");
    Document doc(opened);
    std::string path = save_as ? "copy" : "original";
    std::string error;
    auto save = [&](const std::string &name, const std::string &text, StoreResult result) {
        error.clear();
        assert(doc.save(Destination(name), text, error) == result);
        assert(error.empty() == (result == StoreResult::Saved));
    };

    fail_file = true;
    save(path, "first", StoreResult::Rejected);
    assert(error.find("File sync failed: I/O error") != std::string::npos);
    check(doc, "original", "old", false);
    assert(doc.dirty("first"));
    if (save_as) assert(Destination(path).state == FileResult::Missing);

    fail_directory = true;
    save(path, "first", StoreResult::SyncPending);
    check(doc, path, "first", true);
    assert(!same_file(opened.expected, doc.identity));
    assert(error.find("File replaced; folder sync failed") != std::string::npos);
    auto first = doc.identity;
    int dirs_before = directories, files_before = files;
    const int renamed = renames;
    fail_directory = true;
    save(doc.path, "first", StoreResult::SyncPending);
    check(doc, path, "first", true);
    assert(same_file(first, doc.identity) && renames == renamed);
    assert(directories == dirs_before + 1 && files == files_before);
    for (const auto &entry : std::filesystem::directory_iterator("."))
        assert(entry.path().filename().string().find(".szpontedit-") != 0);
    save(doc.path, "first", StoreResult::Saved);
    check(doc, path, "first", false);
    assert(same_file(first, doc.identity) && renames == renamed);
    assert(directories == dirs_before + 2 && files == files_before);
    for (const auto &entry : std::filesystem::directory_iterator("."))
        assert(entry.path().filename().string().find(".szpontedit-") != 0);

    fail_directory = true;
    save(doc.path, "second", StoreResult::SyncPending);
    check(doc, path, "second", true);
    fail_file = true;
    save(doc.path, "third", StoreResult::Rejected);
    check(doc, path, "second", true);
    save(doc.path, "third", StoreResult::Saved);
    check(doc, path, "third", false);

    fail_directory = true;
    save(doc.path, "fourth", StoreResult::SyncPending);
    auto fourth = doc.identity;
    Destination snapshot(path);
    dirs_before = directories;
    files_before = files;
    auto conflict = [&](const char *reason) {
        // A fresh snapshot checks the sync-only retry. A stale one with new
        // edits must reach the second check after writing the temporary file.
        save(path, "fourth", StoreResult::Conflict);
        assert(error.find(reason) != std::string::npos && doc.sync_pending);
        error.clear();
        assert(doc.save(snapshot, "fifth", error) == StoreResult::Conflict);
        assert(error.find(reason) != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.sync_pending && doc.saved == "fourth" && same_file(doc.identity, fourth));
    };
    put(path, "external");
    conflict("contents changed");
    assert(Destination(path).before == "external");
    put(path, "fourth");
    assert(chmod(path.c_str(), (fourth.st_mode & 0777) ^ 0040) == 0);
    conflict("permissions changed");
    assert(doc.identity.st_mode == fourth.st_mode);
    put("replacement", "fourth");
    assert(chmod("replacement", fourth.st_mode & 0777) == 0);
    assert(rename("replacement", path.c_str()) == 0);
    conflict("replaced");
    assert(doc.dirty("fourth") && same_file(doc.identity, fourth));

    Destination free_name("new-copy");
    assert(free_name.state == FileResult::Missing);
    put(free_name.path, "other writer");
    Destination created(free_name.path);
    error.clear();
    assert(doc.save(free_name, "fifth", error) == StoreResult::Conflict);
    assert(error.find("created") != std::string::npos && error.find("Save as") != std::string::npos);
    assert(doc.path == path && doc.saved == "fourth" && doc.sync_pending && same_file(doc.identity, fourth));
    Destination intact(free_name.path);
    assert(intact.before == "other writer" && same_file(intact.expected, created.expected));
    assert(unlink(free_name.path.c_str()) == 0);
    assert(directories == dirs_before && files == files_before + 4);
    if (save_as) assert(Destination("original").before == "old");
}

static void recover_deleted() {
    put("deleted", "base\n");
    Destination opened("deleted");
    Document doc(opened);
    const std::string edits = "base\nedit\n";
    std::string error;
    assert(unlink("deleted") == 0);
    for (const auto &target : {Destination("deleted"), opened}) {
        // Also cover deletion between taking the snapshot and committing the save.
        error.clear();
        assert(doc.save(target, edits, error) == StoreResult::Conflict);
        assert(error.find("deleted") != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.dirty(edits) && doc.saved == opened.before && doc.path == opened.path);
        assert(Destination("deleted").state == FileResult::Missing);
    }
    assert(mkdir("deleted", 0700) == 0);
    error.clear();
    assert(doc.save(Destination("deleted"), edits, error) == StoreResult::Conflict);
    assert(!error.empty() && error.find("deleted") == std::string::npos);
    assert(rmdir("deleted") == 0);
    error.clear();
    assert(doc.save(Destination("recovered"), edits, error) == StoreResult::Saved);
    check(doc, "recovered", edits, false);
    assert((doc.identity.st_mode & 07777) == 0600);
    assert(Destination("deleted").state == FileResult::Missing);
}

static void recover_symlink() {
    put("linked", "local\n");
    put("target", "control\n");
    Destination opened("linked");
    Document doc(opened);
    const std::string edits = "local\npending\n";
    std::string error;
    assert(unlink("linked") == 0 && symlink("target", "linked") == 0);
    auto intact = [] {
        char dest[32];
        assert(readlink("linked", dest, sizeof(dest)) == 6);
        assert(std::string(dest, 6) == "target");
        assert(Destination("target").before == "control\n");
    };
    Destination replaced("linked");
    assert(replaced.state == FileResult::Unavailable && replaced.before.empty());
    for (const auto &snapshot : {replaced, opened}) {
        error.clear();
        assert(doc.save(snapshot, edits, error) == StoreResult::Conflict);
        assert(error.find("unavailable") != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.dirty(edits) && doc.saved == opened.before && doc.path == opened.path);
        intact();
    }
    error.clear();
    assert(doc.save(Destination("salvaged"), edits, error) == StoreResult::Saved);
    check(doc, "salvaged", edits, false);
    intact();
}

static void hard_link_conflicts() {
    put("shared", "base");
    assert(chmod("shared", 0640) == 0);
    Destination single("shared");
    Document opened(single);
    assert(link("shared", "alias") == 0);
    Destination linked("shared");
    assert(linked.state == FileResult::Ok && linked.before == "base");
    Document reopened(linked);
    std::string edits = "unsaved edits";
    std::string error;
    auto intact = [](const Destination &original) {
        for (const auto &name : {original.path, std::string("alias")}) {
            Destination disk(name);
            assert(disk.state == FileResult::Ok && disk.before == original.before);
            assert(same_file(disk.expected, original.expected) && disk.expected.st_nlink == 2);
            assert(same_ownership(disk.expected, original.expected));
            assert(disk.expected.st_mode == original.expected.st_mode);
        }
    };
    auto reject = [&](Document &doc, const Destination &target, const Destination &original) {
        auto prior = doc;
        error.clear();
        assert(doc.save(target, edits, error) == StoreResult::Conflict);
        assert(error.find("multiple hard links") != std::string::npos && error.find("Save as") != std::string::npos);
        check(doc, prior.path, prior.saved, prior.sync_pending);
        assert(doc.dirty(edits) && same_file(doc.identity, prior.identity));
        assert(doc.identity.st_nlink == prior.identity.st_nlink);
        intact(original);
        for (const auto &entry : std::filesystem::directory_iterator("."))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);
    };
    reject(reopened, linked, single);
    reject(opened, linked, single);
    reject(opened, single, single); // Link created after the destination snapshot.
    error.clear();
    assert(opened.save(Destination("independent"), edits, error) == StoreResult::Saved);
    check(opened, "independent", edits, false);
    assert(!same_file(opened.identity, single.expected) && opened.identity.st_nlink == 1);
    intact(single);

    // Save as over a different document, with both fresh and stale snapshots.
    edits += " again";
    reject(opened, linked, single);
    reject(opened, single, single);

    assert(unlink("alias") == 0);
    error.clear();
    reopened = Document(Destination("shared"));
    assert(reopened.save(Destination("shared"), "solo", error) == StoreResult::Saved);
    check(reopened, "shared", "solo", false);
    assert(!same_file(reopened.identity, single.expected));
    fail_directory = true;
    error.clear();
    assert(reopened.save(Destination("shared"), "updated", error) == StoreResult::SyncPending);
    Destination updated("shared");
    assert(link("shared", "alias") == 0);
    int dirs_before = directories, files_before = files;
    reject(reopened, Destination("shared"), updated);
    error.clear();
    assert(reopened.save(Destination("shared"), "updated", error) == StoreResult::Conflict);
    assert(directories == dirs_before && files == files_before);
    check(reopened, "shared", "updated", true);
    intact(updated);
}

static void special_bit_conflicts(mode_t bit) {
    put("special", "original");
    put("ordinary", "source");
    assert(chmod("special", 0640) == 0);
    Destination plain("special"), source("ordinary");
    Document opened(plain);
    Document other(source);
    assert(chmod("special", 0640 | bit) == 0);
    Destination special("special");
    assert((special.expected.st_mode & 07777) == (0640 | bit));
    Document reopened(special);
    const std::string edits = "unsaved edits";
    std::string error;
    auto reject = [&](Document &doc, const Destination &target, const char *reason) {
        auto prior = doc;
        error.clear();
        assert(doc.save(target, edits, error) == StoreResult::Conflict);
        assert(error.find(reason) != std::string::npos && error.find("Save as with a new name") != std::string::npos);
        assert(doc.dirty(edits) && doc.path == prior.path && doc.saved == prior.saved);
        assert(same_file(doc.identity, prior.identity) && same_ownership(doc.identity, prior.identity));
        assert(doc.identity.st_mode == prior.identity.st_mode && doc.sync_pending == prior.sync_pending);
        check(reopened, special.path, special.before, false);
        check(other, source.path, source.before, false);
        for (const auto &entry : std::filesystem::directory_iterator("."))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);
    };
    reject(reopened, special, "special permission bits");
    reject(other, special, "special permission bits");
    reject(opened, special, "permissions changed");
    reject(opened, plain, "permissions changed");
    reject(other, plain, "permissions changed");

    int dirs_before = directories, files_before = files;
    opened.sync_pending = true;
    error.clear();
    assert(opened.save(special, opened.saved, error) == StoreResult::Conflict);
    assert(opened.sync_pending && directories == dirs_before && files == files_before);
    reopened.sync_pending = true;
    error.clear();
    assert(reopened.save(special, reopened.saved, error) == StoreResult::Saved);
    assert(directories == dirs_before + 1 && files == files_before);
    check(reopened, special.path, special.before, false);

    for (auto doc : {reopened, other}) {
        error.clear();
        assert(doc.save(Destination("private-copy"), edits, error) == StoreResult::Saved);
        check(doc, "private-copy", edits, false);
        assert((doc.identity.st_mode & 07777) == 0600 && !same_file(doc.identity, special.expected));
        check(reopened, special.path, special.before, false);
        assert(unlink("private-copy") == 0);
    }
    assert(unlink("special") == 0);
}

static void ownership_conflicts(Change change) {
    put("source", "old");
    put("existing", "other");
    Destination opened("source"), existing("existing");
    Document doc(opened);
    const std::string edits = "unsaved";
    std::string error;
    auto reject = [&](const Destination &target, const std::string &text) {
        auto prior = doc;
        int syncs = directories;
        error.clear();
        assert(doc.save(target, text, error) == (target.path == doc.path && !same_ownership(doc.identity, target.expected)
                                                ? StoreResult::Conflict : StoreResult::Rejected));
        assert(error.find("ownership") != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.dirty(text) && doc.sync_pending == prior.sync_pending && directories == syncs);
        assert(doc.path == prior.path && doc.saved == prior.saved && same_file(doc.identity, prior.identity));
        assert(same_ownership(doc.identity, prior.identity) && doc.identity.st_mode == prior.identity.st_mode);
        for (const auto &before : {opened, existing})
            check(Document(before), before.path, before.before, false);
        for (const auto &entry : std::filesystem::directory_iterator("."))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);
    };

    change_owner(doc.identity, change);
    reject(opened, edits);
    doc.identity = opened.expected;
    auto confirmed = existing;
    change_owner(confirmed.expected, change);
    reject(confirmed, edits);
    temporary_change = change;
    reject(opened, edits);
    reject(existing, edits);
    temporary_change = Change::None;

    fail_directory = true;
    assert(doc.save(opened, edits, error) == StoreResult::SyncPending);
    opened = Destination("source");
    change_owner(doc.identity, change);
    reject(opened, edits);
    const std::string further = "further edits";
    reject(confirmed, further);
    error.clear();
    assert(doc.save(Destination("rescued"), further, error) == StoreResult::Saved);
    check(doc, "rescued", further, false);
    assert(Destination("source").before == edits && Destination("existing").before == existing.before);
    assert(unlink("rescued") == 0);
}

static void recover_io_errors() {
    put("io-source", "original");
    Destination opened("io-source");
    Document doc(opened);
    std::string error;
    auto retry = [&](const char *reason, bool reaches_sync) {
        Destination before(doc.path);
        const std::string edits = before.before + " pending";
        const int prior = renames, dirs_before = directories, files_before = files;
        assert(doc.save(before, edits, error) == StoreResult::Rejected);
        assert(temporary_fd == -1 && !create_error && !write_error && !close_error && !fail_file);
        assert(error.find(reason) != std::string::npos && error.find("Save as") != std::string::npos);
        assert(files == files_before + reaches_sync && directories == dirs_before && renames == prior);
        check(doc, before.path, before.before, false);
        assert(doc.dirty(edits) && same_file(doc.identity, before.expected));
        for (const auto &entry : std::filesystem::directory_iterator("."))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);
        assert(doc.save(before, edits, error) == StoreResult::Saved && error.empty());
        check(doc, before.path, edits, false);
        assert(renames == prior + 1 && directories == dirs_before + 1);
    };
    create_error = EROFS;
    retry("read-only filesystem", false);
    create_error = ENOSPC;
    retry("no space left. Free up space", false);
    write_error = ENOSPC;
    close_error = EIO;
    retry("Write failed: no space left. Free up space", false);
    write_error = EIO;
    retry("Write failed: I/O error", false);
    fail_file = true;
    close_error = ENOSPC;
    retry("File sync failed: I/O error", true);
    close_error = EIO;
    retry("File close failed: I/O error", true);
}

static void recover_fchmod(bool save_as, mode_t mode, int failure, mode_t mode_xor = 0) {
    put("mode-source", "original\n");
    assert(chmod("mode-source", save_as ? mode ^ 0040 : mode) == 0);
    Destination opened("mode-source");
    Document doc(opened);
    if (save_as) {
        put("mode-copy", "previous copy\n");
        assert(chmod("mode-copy", mode) == 0);
    }
    Destination target(save_as ? "mode-copy" : opened.path);
    assert(target.state == FileResult::Ok && (target.expected.st_mode & 07777) == mode);
    const std::string edits = opened.before + "pending edits\n";
    std::string error;
    auto intact = [](const Destination &before) {
        Destination disk(before.path);
        assert(disk.state == FileResult::Ok && disk.before == before.before);
        assert(same_file(disk.expected, before.expected) && same_ownership(disk.expected, before.expected));
        assert(disk.expected.st_mode == before.expected.st_mode);
    };

    const int prior = renames, dirs_before = directories, files_before = files;
    fchmod_error = failure;
    fchmod_mode_xor = mode_xor;
    assert(doc.save(target, edits, error) == StoreResult::Rejected);
    assert(!fchmod_error && !fchmod_mode_xor && error.find("original was kept") != std::string::npos);
    if (mode_xor) {
        assert(error.find("Temporary file permissions") != std::string::npos);
        assert(error.find("Save again") != std::string::npos);
    } else {
        assert(error.find(failure == EPERM ? "permission denied" : "I/O error") != std::string::npos);
        assert(error.find("Save as") != std::string::npos);
    }
    const int expected_syncs = files_before + (mode_xor ? 1 : 0);
    assert(files == expected_syncs && directories == dirs_before && renames == prior);
    check(doc, opened.path, opened.before, false);
    assert(doc.dirty(edits) && same_file(doc.identity, opened.expected));
    intact(opened);
    if (save_as) intact(target);
    for (const auto &entry : std::filesystem::directory_iterator("."))
        assert(entry.path().filename().string().find(".szpontedit-") != 0);

    error.clear();
    assert(doc.save(target, edits, error) == StoreResult::Saved && error.empty());
    check(doc, target.path, edits, false);
    assert(files == expected_syncs + 1 && directories == dirs_before + 1);
    assert(renames == prior + 1 && !same_file(doc.identity, target.expected));
    assert((doc.identity.st_mode & 07777) == mode);
    if (save_as) intact(opened);
}

static void sync_conflicts() {
    auto exercise_change = [](const char *reason, void (*change)(const char *), bool save_as = false) {
        put("sync-source", "original");
        assert(chmod("sync-source", 0600) == 0);
        Destination opened("sync-source");
        Document doc(opened);
        Destination target(save_as ? "sync-copy" : opened.path);
        assert(target.state == (save_as ? FileResult::Missing : FileResult::Ok));
        Destination external = target;
        after_file_sync = [&] {
            change(target.path.c_str());
            external = Destination(target.path);
        };

        const int prior = renames, dirs_before = directories, files_before = files;
        const std::string edits = "unsaved edits\n";
        std::string error;
        assert(doc.save(target, edits, error) == StoreResult::Conflict);
        assert(!after_file_sync && files == files_before + 1 && directories == dirs_before && renames == prior);
        assert(error.find(reason) != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.path == opened.path && doc.saved == opened.before && !doc.sync_pending && doc.dirty(edits));
        assert(same_file(doc.identity, opened.expected) && same_ownership(doc.identity, opened.expected));
        assert(doc.identity.st_mode == opened.expected.st_mode);
        if (save_as) check(doc, opened.path, opened.before, false);
        for (const auto &entry : std::filesystem::directory_iterator("."))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);

        Destination disk(target.path);
        assert(disk.state == external.state && disk.before == external.before);
        if (disk.state != FileResult::Missing) {
            assert(disk.state == FileResult::Ok && same_file(disk.expected, external.expected));
            assert(disk.expected.st_mode == external.expected.st_mode);
        }
        error.clear();
        assert(doc.save(Destination("sync-recovery"), edits, error) == StoreResult::Saved && error.empty());
        check(doc, "sync-recovery", edits, false);
        assert(unlink("sync-recovery") == 0);
    };
    exercise_change("contents changed", [](const char *path) { put(path, "external"); });
    exercise_change("replaced", [](const char *path) {
        put("sync-replacement", "original");
        assert(chmod("sync-replacement", 0600) == 0);
        // Only count renames performed by the editor.
        assert(__real_rename("sync-replacement", path) == 0);
    });
    exercise_change("deleted", [](const char *path) { assert(unlink(path) == 0); });
    exercise_change("permissions changed", [](const char *path) { assert(chmod(path, 0640) == 0); });
    exercise_change("created", [](const char *path) { put(path, "other writer"); }, true);
}

static void publication_errors() {
    put("publication", "old");
    Document doc(Destination("publication"));
    std::string error;
    auto save = [&] { return doc.save(Destination(doc.path), "new", error); };
    failure = Failure::Before;
    assert(save() == StoreResult::NotPublished);
    check(doc, "publication", "old", false);
    failure = Failure::After;
    assert(save() == StoreResult::SyncPending);
    check(doc, "publication", "new", true);
    int published = renames, synced = directories;
    assert(save() == StoreResult::Saved && renames == published && directories == synced + 1);

    failure = Failure::Unreadable;
    assert(doc.save(Destination("publication-copy"), "copy", error) == StoreResult::InspectPending);
    assert(doc.unresolved && doc.dirty("new") && doc.path == "publication");
    assert(doc.save(Destination("publication-copy"), "later", error) == StoreResult::SyncedEarlier);
    assert(doc.dirty("later"));
    assert(!doc.unresolved && renames == published + 1);
    check(doc, "publication-copy", "copy", false);

    failure = Failure::External;
    assert(save() == StoreResult::InspectPending && doc.saved == "copy");
    assert(save() == StoreResult::InspectPending && renames == published + 2);
    assert(Destination(doc.path).before == "external" && doc.dirty("new"));
}

static void recover_denied() {
    // Root bypasses directory mode checks. Drop privileges in a private workspace.
    assert(mkdir("permission-test", 0700) == 0 && chdir("permission-test") == 0);
    if (geteuid() == 0) {
        assert(chown(".", 65534, 65534) == 0);
        assert(setgid(65534) == 0 && setuid(65534) == 0);
    }
    assert(mkdir("locked", 0700) == 0);
    put("locked/source", "original\n");
    Destination opened("locked/source");
    Document doc(opened);
    const std::string buffer = opened.before + "unsaved\nlast line\n";
    assert(chmod("locked", 0555) == 0);
    assert(access(opened.path.c_str(), W_OK) == 0);
    std::string error;
    assert(doc.save(Destination(opened.path), buffer, error) == StoreResult::Rejected);
    assert(error.find("write permission in this folder") != std::string::npos);
    assert(error.find("Save as") != std::string::npos);
    check(doc, opened.path, "original\n", false);
    assert(doc.dirty(buffer));
    error.clear();
    assert(doc.save(Destination("copy"), buffer, error) == StoreResult::Saved && error.empty());
    check(doc, "copy", "original\nunsaved\nlast line\n", false);
    Destination original(opened.path);
    assert(original.before == opened.before && same_file(original.expected, opened.expected));
    for (const auto &dir : {"locked", "."})
        for (const auto &entry : std::filesystem::directory_iterator(dir))
            assert(entry.path().filename().string().find(".szpontedit-") != 0);
    assert(chmod("locked", 0700) == 0);
}

int main() {
    std::string text(SzpontUI::max_text_bytes, 'x');
    put("limit", text);
    Destination full("limit");
    assert(full.state == FileResult::Ok && full.before == text);
    put("limit", text + "x");
    assert(Destination("limit").state == FileResult::TooLarge);

    exercise(false);
    exercise(true);
    recover_io_errors();
    recover_deleted();
    recover_symlink();
    hard_link_conflicts();
    for (mode_t bit : {S_ISUID, S_ISGID, S_ISVTX}) special_bit_conflicts(bit);
    ownership_conflicts(Change::Uid);
    ownership_conflicts(Change::Gid);
    for (mode_t mode : {0600, 0640}) {
        for (bool save_as : {false, true}) {
            for (int failure : {EPERM, EIO}) recover_fchmod(save_as, mode, failure);
            // Toggle group read in both directions, then add only a special bit.
            recover_fchmod(save_as, mode, 0, 0040);
            recover_fchmod(save_as, mode, 0, S_ISVTX);
        }
    }
    sync_conflicts();
    publication_errors();
    recover_denied();
    std::puts("PASS: SzpontEdit Save and Save As directory sync recovery");
}
