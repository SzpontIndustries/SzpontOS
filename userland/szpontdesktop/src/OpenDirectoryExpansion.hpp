#pragma once

#include "OpenCollectionRoot.hpp"
#include <algorithm>
#include <dirent.h>
#include <optional>
#include <set>
#include <tuple>

namespace SzpontDesktop::Collection {

// Keep source record numbers separate from the flattened dispatch indices.
// A retry rebuilds the entire snapshot before any selections are made.
struct OpenDirectoryExpansion {
    struct Entry {
        size_t source{};
        bool standalone{};
        const OpenCollectionRoot *root{};
        std::string relative, path;
        file_version_t parent{}, file{};

        bool current(bool check_revision = true) const {
            std::string resolved;
            file_version_t dir{}, now{};
            return root->snapshot(relative, resolved, dir, now) && resolved == path &&
                   DocumentLaunch::same_object(parent, dir) && (!check_revision || dir.changes == parent.changes) &&
                   DocumentLaunch::same_object(file, now) && file.changes == now.changes;
        }
    };
    struct Issue {
        size_t source;
        size_t before;
        std::string record;
        int error;
        bool retryable() const { return error != ELOOP && error != EINVAL && error != ENOTDIR; }
    };
    std::optional<OpenCollectionRoot> base_guard;
    std::vector<std::string> sources;
    std::vector<Entry> documents, directories;
    std::vector<Issue> issues;
    size_t duplicates{};

    bool current() const {
        if (!base_guard->current()) return false;
        for (const auto &dir : directories) if (!dir.current()) return false;
        // Standalone files may have no enumerated ancestor in this manifest.
        for (const auto &doc : documents) if (doc.standalone && !doc.current()) return false;
        return true;
    }

    bool scan(const OpenCollectionRoot &base, bool rooted, std::vector<std::string> &output,
              size_t max_paths, size_t max_bytes) {
        if (!base.current() || !base.version().filesystem) return false;
        output.clear();
        documents.clear();
        directories.clear();
        issues.clear();
        seen.clear();
        duplicates = 0;
        records = max_paths;
        bytes = max_bytes;
        visits = max_paths * 2;
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto &record = sources[i];
            const bool absolute = record.front() == '/';
            if (absolute && rooted) return false;
            if (absolute && !filesystem.version().filesystem && !filesystem.prepare("/")) return false;
            if (!walk(absolute ? filesystem : base, i, record, 0, nullptr, output)) {
                fprintf(stderr, "xdg-open: files0 #%zu: expansion stopped: %s; no documents opened\n",
                        i + 1, strerror(errno));
                return false;
            }
        }
        if (current()) return true;
        fputs("xdg-open: directory changed during expansion; no documents opened\n", stderr);
        return false;
    }

private:
    OpenCollectionRoot filesystem;
    std::set<std::tuple<unsigned long, unsigned long, unsigned long>> seen;
    size_t records{}, bytes{}, visits{};

    static bool list(const Entry &entry, size_t &budget, std::vector<std::string> &names) {
        int fd = open(entry.path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
        if (fd < 0) return false;
        DIR *stream = fdopendir(fd);
        if (!stream) {
            int error = errno;
            close(fd);
            errno = error;
            return false;
        }
        auto stable = [&] {
            file_version_t now{};
            return !fversion(fd, &now) && DocumentLaunch::same_object(entry.file, now) &&
                   entry.file.changes == now.changes;
        };
        int error = stable() ? 0 : EAGAIN;
        while (!error) {
            errno = 0;
            auto *child = readdir(stream);
            if (!child) { error = errno; break; }
            std::string name(child->d_name);
            if (name == "." || name == "..") continue;
            if (name.empty() || name.find('/') != name.npos) { error = EIO; break; }
            if (!budget) { error = E2BIG; break; }
            --budget;
            names.push_back(std::move(name));
        }
        if (!stable()) error = EAGAIN;
        if (closedir(stream) && !error) error = errno;
        if (error) { errno = error; return false; }
        std::sort(names.begin(), names.end());
        return true;
    }

    bool walk(const OpenCollectionRoot &root, size_t source, const std::string &record, size_t depth,
              const file_version_t *expected, std::vector<std::string> &output) {
        if (depth > 32) { errno = E2BIG; return false; }
        Entry entry;
        entry.source = source;
        entry.standalone = !depth;
        entry.root = &root;
        entry.relative = record.substr(record.front() == '/');
        if (!root.valid_record(entry.relative)) { errno = EINVAL; return false; }
        auto reserve = [&] {
            if (!records || record.size() >= bytes) { errno = E2BIG; return false; }
            --records;
            bytes -= record.size() + 1;
            return true;
        };
        auto unavailable = [&](int error) {
            if (error == EAGAIN || error == E2BIG || error == ENAMETOOLONG || !reserve()) return false;
            issues.push_back({source, output.size(), record, error});
            return true;
        };
        if (!root.snapshot(entry.relative, entry.path, entry.parent, entry.file)) return unavailable(errno);
        if (expected && (!DocumentLaunch::same_object(*expected, entry.parent) || expected->changes != entry.parent.changes)) {
            errno = EAGAIN;
            return false;
        }
        struct stat st{};
        if (lstat(entry.path.c_str(), &st) || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode))) {
            errno = EAGAIN;
            return false;
        }
        if (access(entry.path.c_str(), S_ISDIR(st.st_mode) ? R_OK | X_OK : R_OK)) return unavailable(errno);
        const auto &v = entry.file;
        if (!seen.emplace(v.filesystem, v.inode, v.generation).second) { ++duplicates; return true; }
        if (S_ISREG(st.st_mode)) {
            if (!reserve()) return false;
            output.push_back(record);
            documents.push_back(std::move(entry));
            return true;
        }
        std::vector<std::string> names;
        if (!list(entry, visits, names)) return unavailable(errno);
        for (const auto &name : names)
            if (!walk(root, source, record + '/' + name, depth + 1, &entry.file, output)) return false;
        if (!entry.current()) { errno = EAGAIN; return false; }
        directories.push_back(std::move(entry));
        return true;
    }
};
} // namespace SzpontDesktop::Collection
