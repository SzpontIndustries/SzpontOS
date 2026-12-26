#include "FileOperations.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/stat.h>
#include <unistd.h>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 0x00000001U
#endif
extern "C" int renameat2(const char *, const char *, unsigned);

namespace Szponter::FileOperations {
namespace {

Result fail(int error, const char *where) {
    return {false, error, std::string(where) + ": " + strerror(error)};
}

Result ok() { return {true, 0, {}}; }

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
    return target == root || (target.size() > root.size() && target.compare(0, root.size(), root) == 0 && target[root.size()] == '/');
}

Result copy_node(const std::string &source, const std::string &destination);

Result copy_file(const std::string &source, const std::string &destination, const struct stat &st) {
    int in = open(source.c_str(), O_RDONLY);
    if (in < 0) return fail(errno, "open source");
    int out = open(destination.c_str(), O_WRONLY | O_CREAT | O_EXCL, st.st_mode & 0777);
    if (out < 0) {
        int error = errno;
        close(in);
        return fail(error, "create destination");
    }
    char buffer[32768];
    Result result = ok();
    for (;;) {
        ssize_t got = read(in, buffer, sizeof(buffer));
        if (got == 0) break;
        if (got < 0) { result = fail(errno, "read source"); break; }
        ssize_t written = 0;
        while (written < got) {
            ssize_t n = write(out, buffer + written, static_cast<size_t>(got - written));
            if (n <= 0) { result = fail(n < 0 ? errno : EIO, "write destination"); break; }
            written += n;
        }
        if (!result.ok) break;
    }
    if (result.ok && fsync(out) != 0) result = fail(errno, "sync destination");
    int close_error = close(out) == 0 ? 0 : errno;
    close(in);
    if (result.ok && close_error) result = fail(close_error, "close destination");
    if (!result.ok) unlink(destination.c_str());
    return result;
}

Result copy_node(const std::string &source, const std::string &destination) {
    struct stat st{};
    if (lstat(source.c_str(), &st) != 0) return fail(errno, "inspect source");
    if (S_ISLNK(st.st_mode)) {
        char target[4096];
        ssize_t length = readlink(source.c_str(), target, sizeof(target) - 1);
        if (length < 0) return fail(errno, "read symbolic link");
        target[length] = '\0';
        if (symlink(target, destination.c_str()) != 0) return fail(errno, "create symbolic link");
        return ok();
    }
    if (S_ISREG(st.st_mode)) return copy_file(source, destination, st);
    if (!S_ISDIR(st.st_mode)) return fail(EOPNOTSUPP, "copy special file");

    if (mkdir(destination.c_str(), st.st_mode & 0777) != 0) return fail(errno, "create directory");
    DIR *dir = opendir(source.c_str());
    if (!dir) { int error = errno; rmdir(destination.c_str()); return fail(error, "open source directory"); }
    Result result = ok();
    while (auto *entry = readdir(dir)) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        std::string child_source = source + "/" + entry->d_name;
        std::string child_destination = destination + "/" + entry->d_name;
        result = copy_node(child_source, child_destination);
        if (!result.ok) break;
    }
    closedir(dir);
    if (result.ok && chmod(destination.c_str(), st.st_mode & 07777) != 0) result = fail(errno, "preserve directory mode");
    return result;
}

Result temporary_path(const std::string &destination, std::string &out) {
    auto slash = destination.find_last_of('/');
    std::string parent = slash == std::string::npos ? "." : (slash == 0 ? "/" : destination.substr(0, slash));
    std::string leaf = slash == std::string::npos ? destination : destination.substr(slash + 1);
    for (unsigned attempt = 0; attempt != 100; ++attempt) {
        out = parent + "/." + leaf + ".szponter-tmp-" + std::to_string(getpid()) + "-" + std::to_string(attempt);
        struct stat st{};
        if (lstat(out.c_str(), &st) != 0 && errno == ENOENT) return ok();
    }
    return fail(EEXIST, "allocate temporary destination");
}

Result publish_copy(const std::string &source, const std::string &destination) {
    std::string temporary;
    Result result = temporary_path(destination, temporary);
    if (!result.ok) return result;
    result = copy_node(source, temporary);
    if (!result.ok) {
        Result cleanup = remove(temporary);
        if (!cleanup.ok) result.detail += "; temporary cleanup failed: " + cleanup.detail;
        return result;
    }
    sync();
    if (renameat2(temporary.c_str(), destination.c_str(), RENAME_NOREPLACE) != 0) {
        int error = errno;
        Result cleanup = remove(temporary);
        Result published = fail(error, "publish destination");
        if (!cleanup.ok) published.detail += "; temporary cleanup failed: " + cleanup.detail;
        return published;
    }
    return ok();
}

} // namespace

Result copy(const std::string &source, const std::string &destination) {
    struct stat st{};
    if (lstat(source.c_str(), &st) != 0) return fail(errno, "inspect source");
    if (S_ISDIR(st.st_mode) && descendant(source, destination)) return fail(EINVAL, "destination is inside source");
    return publish_copy(source, destination);
}

Result move(const std::string &source, const std::string &destination) {
    struct stat st{};
    if (lstat(source.c_str(), &st) != 0) return fail(errno, "inspect source");
    if (S_ISDIR(st.st_mode) && descendant(source, destination)) return fail(EINVAL, "destination is inside source");
    if (renameat2(source.c_str(), destination.c_str(), RENAME_NOREPLACE) == 0) return ok();
    int error = errno;
    if (error != EXDEV) return fail(error, "move source");
    Result result = publish_copy(source, destination);
    if (!result.ok) return result;
    result = remove(source);
    if (!result.ok) return {false, result.error, "published destination, but source cleanup failed: " + result.detail};
    return ok();
}

Result remove(const std::string &path) {
    struct stat st{};
    if (lstat(path.c_str(), &st) != 0) return fail(errno, "inspect removal target");
    if (!S_ISDIR(st.st_mode) || S_ISLNK(st.st_mode)) {
        if (unlink(path.c_str()) != 0) return fail(errno, "remove file");
        return ok();
    }
    DIR *dir = opendir(path.c_str());
    if (!dir) return fail(errno, "open removal directory");
    Result result = ok();
    while (auto *entry = readdir(dir)) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        result = remove(path + "/" + entry->d_name);
        if (!result.ok) break;
    }
    closedir(dir);
    if (!result.ok) return result;
    if (rmdir(path.c_str()) != 0) return fail(errno, "remove directory");
    return ok();
}

} // namespace Szponter::FileOperations
