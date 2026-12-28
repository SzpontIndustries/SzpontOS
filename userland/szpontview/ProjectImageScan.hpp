#pragma once

#include "CollectionInput.hpp"
#include <algorithm>
#include <dirent.h>
#include <map>

namespace SzpontView {

// Expand only explicitly listed folders. A project can list subfolders in
// any order, without accidentally importing an entire tree or following links.
struct ProjectImageScan {
    using Record = CollectionInput::Record;
    std::vector<Record> sources;
    std::map<size_t, std::vector<Record>> retained;
    size_t visited{}, children{}, bytes{};
    bool folders{};

    static int open_folder(const std::string &path) {
        constexpr int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
        std::string name = path;
        int fd = open("/", flags);
        for (size_t at = 1; fd >= 0 && at < name.size();) {
            auto end = name.find('/', at);
            if (end != name.npos) name[end] = 0;
            if (end != at) {
                int next = openat(fd, name.c_str() + at, flags);
                int error = errno;
                close(fd);
                fd = next;
                if (fd < 0) errno = error;
            }
            if (end == name.npos) break;
            at = end + 1;
        }
        return fd;
    }

    template<class Cancel, class Supported>
    bool expand(CollectionInput &input, Cancel cancelled, Supported supported) {
        if (sources.empty()) sources.swap(input.records);
        auto &out = input.records;
        out.clear();
        visited = children = bytes = 0;
        folders = false;
        for (const auto &group : retained) for (const auto &row : group.second) {
            if (!row.folder || !row.parent.filesystem) continue; // Only expanded children consume the scan budget.
            ++children;
            bytes += row.path.size();
        }
        for (size_t i = 0; i < sources.size(); ++i) {
            if (cancelled()) return false;
            auto saved = retained.find(i);
            if (saved != retained.end()) {
                for (auto &record : saved->second) {
                    folders |= record.folder;
                    out.push_back(std::move(record));
                }
                continue;
            }
            Record row = sources[i];
            row.source = i;
            auto issue = [&](Message message) {
                row.error = message;
                row.retry = true;
                out.push_back(std::move(row));
            };
            if (!row.error.empty()) { out.push_back(std::move(row)); continue; }
            // A separately approved image is never relative to a manifest
            // base, nor may a replacement directory expand its approval.
            if (!input.sources.empty() && !input.sources[row.origin].manifest) {
                out.push_back(std::move(row));
                continue;
            }
            auto &path = row.path;
            while (path.size() > 1 && path.back() == '/') path.pop_back();
            std::string full = path;
            if (input.base) {
                // Resolve a leaf under the folder to allow '.' itself as a root.
                if (!input.base->resolve(path, full)) {
                    if (!input.base->resolve(path + "/x", full)) {
                        issue(tr("Expected a relative path without parent steps"));
                        continue;
                    }
                    full.resize(std::max<size_t>(1, full.size() - 2));
                }
            } else if (path.front() != '/') {
                if (!input.sources.empty()) {
                    row.error = tr("Relative path requires a base folder");
                    out.push_back(std::move(row));
                    continue;
                }
                char cwd[PATH_MAX];
                if (!getcwd(cwd, sizeof cwd)) { issue(viewer_error(errno)); continue; }
                full = std::string(cwd) + (strcmp(cwd, "/") ? "/" : "") + path;
            }
            if (full.size() >= PATH_MAX) { issue(viewer_error(ENAMETOOLONG)); continue; }
            struct stat st{};
            if (lstat(full.c_str(), &st)) { issue(viewer_error(errno)); continue; }
            if (!S_ISDIR(st.st_mode)) {
                if (!input.sources.empty() && !supported(path)) row.error = tr("Expected PNG, JPEG or BMP");
                out.push_back(std::move(row));
                continue;
            }
            folders = row.folder = true;
            if (input.base && !input.base->current()) { issue(tr(PortableCollection::changed)); continue; }
            int fd = open_folder(full);
            if (fd < 0) { issue(viewer_error(errno)); continue; }
            std::unique_ptr<DIR, decltype(&closedir)> dir(fdopendir(fd), closedir);
            if (!dir) { int error = errno; close(fd); issue(viewer_error(error)); continue; }
            file_version_t parent{};
            if (fversion(fd, &parent) || !parent.filesystem || parent.inode != st.st_ino) {
                issue(tr("Cannot verify image or parent folder")); continue;
            }
            size_t first = out.size(), skipped = 0;
            Message problem;
            for (;;) {
                if (cancelled()) return false;
                if (visited >= 32768) { problem = tr("Folder scan limit reached"); break; }
                errno = 0;
                auto *item = readdir(dir.get());
                if (!item) { if (errno) problem = viewer_error(errno); break; }
                ++visited;
                std::string name = item->d_name;
                if (name == "." || name == "..") continue;
                if (!supported(name) || name.find('/') != name.npos) { ++skipped; continue; }
                std::string child = path + (path == "/" ? "" : "/") + name;
                if (children >= CollectionInput::max_records || child.size() > CollectionInput::max_bytes - bytes) {
                    problem = tr("Folder scan limit reached"); break;
                }
                Record result{child, {}, i, true, false, parent};
                result.origin = row.origin;
                if (fstatat(fd, name.c_str(), &st, AT_SYMLINK_NOFOLLOW)) result.error = viewer_error(errno);
                else if (!S_ISREG(st.st_mode)) { ++skipped; continue; }
                else {
                    auto absolute = full + (full == "/" ? "" : "/") + name;
                    if (absolute.size() >= PATH_MAX) result.error = viewer_error(ENAMETOOLONG);
                    else if (szpont_lversion(absolute.c_str(), &result.image)) result.error = viewer_error(errno);
                    else if (result.image.inode != st.st_ino) result.error = tr("Selected image changed");
                }
                result.retry = !result.error.empty();
                bytes += child.size();
                ++children;
                out.push_back(std::move(result));
            }
            file_version_t named{};
            if (szpont_lversion(full.c_str(), &named) || named.filesystem != parent.filesystem ||
                named.inode != parent.inode || named.generation != parent.generation || named.changes != parent.changes) {
                out.resize(first);
                issue(tr("Source changed; review files again"));
                continue;
            }
            std::sort(out.begin() + first, out.end(), [](const Record &a, const Record &b) { return a.path < b.path; });
            if (problem) issue(problem);
            else if (first == out.size()) issue(tr("No readable PNG, JPEG or BMP in selection"));
            else if (skipped && !input.sources.empty()) {
                // Report omissions without letting unrelated files exhaust the image budget.
                row.error = tr("Skipped ") + std::to_string(skipped) + " · " + tr("Expected PNG, JPEG or BMP");
                out.push_back(std::move(row));
            }
        }
        retained.clear();
        return true;
    }
};

} // namespace SzpontView
