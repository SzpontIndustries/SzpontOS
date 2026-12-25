// Run in a private temporary directory (make check-szpontedit-host).
#define SZPONTEDIT_DOCUMENT_ONLY
#include "../../userland/szpontapps/szpontedit.cpp"
#include <cassert>
#include <fstream>

static int directories, files;
static bool fail_directory, fail_file;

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
    return __real_fsync(fd);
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
    assert(doc.sync_pending == pending && doc.dirty(text) == pending);
}

static void exercise(bool save_as) {
    put("original", "old");
    Destination opened("original");
    Document doc{opened.path, opened.before, opened.expected};
    std::string path = save_as ? "copy" : "original";
    std::string error;
    auto save = [&](const std::string &name, const std::string &text, StoreResult result) {
        error.clear();
        assert(doc.save(Destination(name), text, error) == result);
        assert(error.empty() == (result == StoreResult::Saved));
    };

    fail_file = true;
    save(path, "first", StoreResult::Rejected);
    check(doc, "original", "old", false);
    assert(doc.dirty("first"));
    if (save_as) assert(Destination(path).state == FileResult::Missing);

    fail_directory = true;
    save(path, "first", StoreResult::SyncPending);
    check(doc, path, "first", true);
    assert(!same_file(opened.expected, doc.identity));
    assert(error.find("sync failed") != std::string::npos);
    auto first = doc.identity;
    int dirs_before = directories, files_before = files;
    save(doc.path, "first", StoreResult::Saved);
    check(doc, path, "first", false);
    assert(same_file(first, doc.identity));
    assert(directories == dirs_before + 1 && files == files_before);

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
    dirs_before = directories;
    files_before = files;
    put(path, "external");
    save(doc.path, "fourth", StoreResult::Rejected);
    assert(Destination(path).before == "external");
    put(path, "fourth");
    assert(chmod(path.c_str(), (fourth.st_mode & 0777) ^ 0040) == 0);
    save(doc.path, "fourth", StoreResult::Rejected);
    assert(doc.identity.st_mode == fourth.st_mode);
    put("replacement", "fourth");
    assert(chmod("replacement", fourth.st_mode & 0777) == 0);
    assert(rename("replacement", path.c_str()) == 0);
    save(doc.path, "fourth", StoreResult::Rejected);
    assert(doc.dirty("fourth") && same_file(doc.identity, fourth));
    assert(directories == dirs_before && files == files_before);
    if (save_as) assert(Destination("original").before == "old");
}

static void recover_deleted() {
    put("deleted", "base\n");
    Destination opened("deleted");
    Document doc{opened.path, opened.before, opened.expected};
    const std::string edits = "base\nedit\n";
    std::string error;
    assert(unlink("deleted") == 0);
    for (const auto &target : {Destination("deleted"), opened}) {
        // Also cover deletion between taking the snapshot and committing the save.
        error.clear();
        assert(doc.save(target, edits, error) == StoreResult::Rejected);
        assert(error.find("deleted") != std::string::npos && error.find("Save as") != std::string::npos);
        assert(doc.dirty(edits) && doc.saved == opened.before && doc.path == opened.path);
        assert(Destination("deleted").state == FileResult::Missing);
    }
    assert(mkdir("deleted", 0700) == 0);
    error.clear();
    assert(doc.save(Destination("deleted"), edits, error) == StoreResult::Rejected);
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
    Document doc{opened.path, opened.before, opened.expected};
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
        assert(doc.save(snapshot, edits, error) == StoreResult::Rejected);
        assert(error.find("Save as") != std::string::npos);
        assert(doc.dirty(edits) && doc.saved == opened.before && doc.path == opened.path);
        intact();
    }
    error.clear();
    assert(doc.save(Destination("salvaged"), edits, error) == StoreResult::Saved);
    check(doc, "salvaged", edits, false);
    intact();
}

int main() {
    exercise(false);
    exercise(true);
    recover_deleted();
    recover_symlink();
    std::puts("PASS: SzpontEdit Save and Save As directory sync recovery");
}
