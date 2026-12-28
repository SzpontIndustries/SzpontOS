#pragma once

// Included in PickerCollectionImport. The budget covers the entire manifest,
// including rejected entries. Never offer a partial scan as a complete set.
static constexpr size_t max_entries = 2048, max_folders = 128, max_depth = 16;

int enumerate(const std::string &path, const PickerIdentity &expected,
              std::vector<std::string> &names, size_t &entries) {
    if (!expected.object.filesystem) return ENOTSUP;
    auto epoch = szpont_tree_epoch();
    if (int rc = CollectionRelocation::directories(path)) return rc;
    if (access(path.c_str(), R_OK | X_OK)) return errno;
    PickerCollectionJournal::Stage opened{open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)};
    if (opened.fd < 0) return errno;
    file_version_t version{};
    if (fversion(opened.fd, &version)) return errno;
    if (!picker_revision(expected.object, version) || epoch != szpont_tree_epoch()) return EAGAIN;
    std::unique_ptr<DIR, decltype(&closedir)> stream(fdopendir(opened.fd), closedir);
    if (!stream) return errno ? errno : EIO;
    int fd = opened.fd;
    opened.fd = -1;
    while (!cancelled()) {
        errno = 0;
        auto *entry = readdir(stream.get());
        if (!entry) {
            if (errno == EINTR) continue;
            if (errno) return errno;
            break;
        }
        std::string name(entry->d_name);
        if (name == "." || name == "..") continue;
        if (++entries > max_entries) {
            limited = true;
            return EOVERFLOW;
        }
        names.push_back(std::move(name));
    }
    if (cancelled()) return ECANCELED;
    if (fversion(fd, &version) || !picker_revision(expected.object, version)) return EAGAIN;
    if (closedir(stream.release())) return EIO;
    std::sort(names.begin(), names.end());
    return 0;
}

template<class Reader>
bool scan_files(std::vector<Record> &paths, Reader reader, std::string &error) {
    struct Folder { std::string original, path; PickerIdentity token; size_t depth; };
    std::vector<Folder> queue;
    std::set<Key> queued;
    std::set<std::string> seen;
    Index files;
    std::vector<Record> rows;
    auto visit = [&](Record record, size_t depth) {
        auto &path = record.resolved;
        if (!seen.insert(path).second) {
            skipped.push_back({path, "Duplicate"});
            return;
        }
        record.discovered = depth != 0;
        PickerIdentity entry;
        record.issue = inspect(path, record.approved, reader, &entry);
        if (record.issue == EISDIR) {
            if (!expand) {
                skipped.push_back({path, "Folder expansion disabled"});
                return;
            }
            if (!queued.insert(identity(entry)).second) {
                skipped.push_back({path, "Duplicate"});
                return;
            }
            if (depth > max_depth || queue.size() >= max_folders) {
                limited = true;
                return;
            }
            queue.push_back({std::move(record.original), std::move(path), entry, depth});
            return;
        }
        if (!record.issue) {
            if (filter && !filter->matches_extension(picker_key(path.substr(path.rfind('/') + 1)))) {
                skipped.push_back({path, "Outside file type filter"});
                return;
            }
            auto [it, fresh] = files.emplace(identity(record.approved.file), rows.size());
            if (!fresh) {
                auto &first = rows[it->second];
                if (!first.approved.file.same_revision(record.approved.file)) {
                    error = picker_text("Imported document changed. Go back and preview again.");
                    return;
                }
                aliases.emplace(path, Alias{it->second, record.approved});
                ++first.alias_count;
                skipped.push_back({path, "Alias"});
                return;
            }
            if (depth) ++discovered;
            else ++direct;
        }
        rows.push_back(std::move(record));
    };

    // Explicit files win over descendants. Queue all roots first so nested
    // roots get their own depth budget regardless of manifest order.
    for (auto &record : paths) {
        if (cancelled() || !error.empty()) return false;
        visit(std::move(record), 0);
    }
    size_t entries = 0;
    for (size_t i = 0; i < queue.size() && !limited; ++i) {
        if (cancelled() || !error.empty()) return false;
        auto folder = std::move(queue[i]);
        std::vector<std::string> names;
        int rc = enumerate(folder.path, folder.token, names, entries);
        if (limited) break;
        if (rc) {
            rows.push_back({folder.original, folder.path, {}, rc});
            continue;
        }
        folders.emplace(folder.path, folder.token);
        if (names.empty()) skipped.push_back({folder.path, "Empty folder"});
        for (const auto &name : names) {
            if (cancelled() || !error.empty()) return false;
            auto path = join_path(folder.path, name);
            if (name.find('/') != name.npos || !CollectionRelocation::safe(path)) {
                skipped.push_back({std::move(path), "Invalid or oversized path"});
                continue;
            }
            visit({join_path(folder.original, name), std::move(path)}, folder.depth + 1);
            if (limited) break;
        }
    }
    if (cancelled() || !error.empty()) return false;
    if (!current()) {
        error = picker_text("List or folder changed. Go back and preview again.");
        return false;
    }
    for (const auto &row : rows) reviewed.push_back(row.resolved);
    paths.swap(rows);
    return true;
}
