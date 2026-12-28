#pragma once

#include "szpontedit_clipboard.hpp"
#include <dirent.h>
#include <set>
#include <utility>

namespace SzpontEdit {

// Runs on DocumentIO. Keep just the names of one bounded traversal and probe
// one document at a time with the same binary/UTF-16 rules as clipboard import.
class ProjectScan {
    using File = FileList::File;
    using Root = SzpontDesktop::OpenCollectionRoot;
    FileList &result;
    const ExportProgress &progress;
    ClipboardScan probe;
    size_t entries = 4096, paths = 1024 * 1024, bytes = 32 * 1024 * 1024;
    using Key = std::tuple<uint64_t, uint64_t, uint64_t>;
    std::set<Key> directories, documents;

    static Key key(const file_version_t &v) { return {v.filesystem, v.inode, v.generation}; }
    bool cancelled() const { return progress.state == ExportProgress::Cancelled; }

    void document(File file) {
        if (documents.count(key(file.version))) return result.issue("Duplicate document", file.path, EINVAL);
        if (result.files.size() >= session_limit) return result.issue("File list exceeds the tab limit", file.path, E2BIG);
        struct stat st{};
        if (lstat(file.path.c_str(), &st) || !S_ISREG(st.st_mode) || st.st_size < 0)
            return result.issue("Cannot verify file or folder", file.path, EIO);
        size_t cost = st.st_size > off_t(SzpontUI::max_text_bytes) ? 65536 : size_t(st.st_size);
        if (cost > bytes) return result.issue("Scan byte limit", file.path, E2BIG);
        bytes -= cost;
        ClipboardScan::Entry entry;
        entry.file.path = file.path;
        auto problem = probe.check(entry, file.version);
        if (!problem.empty()) {
            int code = problem == "Binary file" ? EINVAL : problem.find("Changed") == 0 ? EAGAIN : EIO;
            return result.issue(code == EAGAIN ? "Project changed since preview" : problem.c_str(), file.path, code);
        }
        if (!SzpontDesktop::DocumentLaunch::same_object(file.parent, entry.file.parent) ||
            !FileList::current(result.project, file)) return result.issue("Project changed since preview", file.path, EAGAIN);
        documents.insert(key(file.version));
        result.files.push_back(std::move(file));
    }

    void walk(const Root &root, const File &folder, unsigned depth) {
        if (!directories.insert(key(folder.version)).second) return result.issue("Duplicate folder", folder.path, EINVAL);
        int fd = open(folder.path.c_str(), O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW);
        if (fd < 0) return result.issue("Cannot verify file or folder", folder.path, EIO);
        auto stable = [&] {
            file_version_t now{};
            return !fversion(fd, &now) && key(now) == key(folder.version) && now.changes == folder.version.changes &&
                   root.current() && ClipboardScan::current(folder) && FileList::current(result.project, folder);
        };
        if (!stable()) {
            close(fd);
            return result.issue("Project changed since preview", folder.path, EAGAIN);
        }
        DIR *dir = fdopendir(fd);
        if (!dir) {
            close(fd);
            return result.issue("Cannot verify file or folder", folder.path, EIO);
        }
        std::vector<std::string> names;
        int error = 0;
        while (!cancelled()) {
            errno = 0;
            auto *item = readdir(dir);
            if (!item) { error = errno; break; }
            std::string name(item->d_name);
            if (name == "." || name == "..") continue;
            size_t cost = folder.path.size() + name.size() + 2;
            if (!entries || cost > paths) { error = E2BIG; break; }
            --entries;
            paths -= cost;
            if (name.empty() || name.find('/') != name.npos || cost > PATH_MAX) { error = EINVAL; break; }
            names.push_back(std::move(name));
        }
        if (!error && !stable()) error = EAGAIN;
        closedir(dir);
        if (cancelled()) return;
        // Never accept a filesystem-order prefix of an oversized directory.
        if (error) return result.issue(error == E2BIG ? "Scan entry or path limit" :
            error == EAGAIN ? "Project changed since preview" : "Cannot read folder", folder.path, error);
        result.project->scanned.emplace(folder.path, folder.version);
        std::sort(names.begin(), names.end());
        for (const auto &name : names) {
            if (cancelled()) return;
            auto path = folder.path == "/" ? "/" + name : folder.path + '/' + name;
            File child{};
            auto relative = path.substr(root.path().size() + (root.path() != "/"));
            if (!root.snapshot(relative, child.path, child.parent, child.version)) {
                int code = errno;
                result.issue(code == ELOOP ? "Symlinks are not allowed in project paths" :
                    code == EINVAL ? "Not a regular file" : "Cannot verify file or folder", path, code);
                continue;
            }
            if (key(child.parent) != key(folder.version) || child.parent.changes != folder.version.changes) {
                result.issue("Project changed since preview", folder.path, EAGAIN);
                break;
            }
            struct stat st{};
            if (lstat(path.c_str(), &st)) result.issue("Cannot verify file or folder", path, EIO);
            else if (!S_ISDIR(st.st_mode)) document(std::move(child));
            else if (depth > 1) walk(root, child, depth - 1);
            else result.issue("Depth limit", path, E2BIG);
        }
    }

public:
    ProjectScan(FileList &list, const ExportProgress &state) : result(list), progress(state) {}

    void run(const std::vector<File> &selected, unsigned depth) {
        auto explicit_files = std::exchange(result.files, {});
        for (auto &file : explicit_files) {
            if (cancelled()) return;
            document(std::move(file));
        }
        if (selected.empty()) return;
        if (!result.project) result.project = std::make_shared<FileList::Tree>();
        for (const auto &folder : selected) {
            if (cancelled()) return;
            // The manifest has just been resolved again. Never expand a stale
            // choice that no longer belongs to this snapshot of the project.
            auto fresh = std::find_if(result.folders.begin(), result.folders.end(),
                [&](const File &item) { return item.path == folder.path; });
            if (fresh == result.folders.end()) continue;
            if (key(fresh->version) != key(folder.version) || fresh->version.changes != folder.version.changes ||
                key(fresh->parent) != key(folder.parent)) {
                result.issue("Project changed since preview", folder.path, EAGAIN);
                continue;
            }
            Root local;
            if (result.project->path().empty()) {
                if (!local.prepare(folder.path.c_str(), true)) {
                    result.issue("Cannot verify file or folder", folder.path, EIO);
                    continue;
                }
                walk(local, folder, depth);
            } else walk(*result.project, folder, depth);
        }
        // A sibling may have been read long after the first branch. Recheck
        // that branch before advertising its documents as available.
        auto &files = result.files;
        files.erase(std::remove_if(files.begin(), files.end(), [&](const File &file) {
            if (cancelled() || (FileList::current(result.project, file) && ClipboardScan::current(file))) return false;
            result.issue("Project changed since preview", file.path, EAGAIN);
            return true;
        }), files.end());
    }
};

} // namespace SzpontEdit
