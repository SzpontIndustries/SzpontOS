#pragma once

// Lists supply paths and optional coordinates. Approvals come from this account's
// filesystem, and the worker reads the same list again under the catalogue lock.
struct PickerCollectionImport {
    std::string source, base, from, to;
    file_version_t version{};
    bool report{};
    size_t hit_count{}, unique_count{};
    struct Alias { size_t document; DocumentVersion approved; };
    std::map<std::string, Alias> aliases{};

    using Key = std::tuple<uint64_t, uint64_t, uint64_t>;
    using Index = std::map<Key, size_t>;
    static Key identity(const PickerIdentity &file) {
        const auto &v = file.object;
        return {v.filesystem, v.inode, v.generation};
    }

    // Imported paths never follow links. A saved target may be a symlink;
    // its own link token is checked independently by the collection worker.
    static bool same_alias_revision(PickerIdentity target, const PickerIdentity &imported) {
        target.link = {};
        return target.same_revision(imported);
    }

    bool current() const {
        return version.filesystem && !CollectionRelocation::directories(parent_dir(source)) &&
               PickerJournal::matches(source, version);
    }

    // Match grep --positions0, independently of the document set limit.
    static constexpr size_t max_report_bytes = 512 * 1024, max_hits = 4096;

    static bool positions(const std::string &file) {
        return file.size() >= 11 && !file.compare(file.size() - 11, 11, ".positions0");
    }

    struct Record {
        std::string original, resolved;
        DocumentVersion approved{};
        int issue{};
        size_t alias_count{};
        size_t hits{};
        std::string first{};
    };
    struct Hit { size_t document; std::string line, column; };

    static bool coordinate(const std::string &field) {
        uint64_t value = 0;
        for (unsigned char c : field) {
            if (c < '0' || c > '9' || value > (uint64_t(INT64_MAX) - (c - '0')) / 10) return false;
            value = value * 10 + (c - '0');
        }
        return value != 0;
    }

    bool load(std::vector<Record> &paths, std::string &error, std::vector<Hit> &hits) {
        using Move = CollectionRelocation;
        error = picker_text("Enter an absolute list filename and valid absolute folders.");
        if (!Move::safe(source) || source == "/" || (!base.empty() && !Move::safe(base)) ||
            ((!from.empty() || !to.empty()) && (!Move::safe(from) || !Move::safe(to) || from == to))) return false;

        error = picker_text("Cannot read list. Choose a regular file without symbolic links.");
        PickerIdentity named;
        if (Move::directories(parent_dir(source)) || named.read(source, -1, false) || !S_ISREG(named.type)) return false;
        PickerCollectionJournal::Stage file{open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        if (file.fd < 0) return false;
        struct stat st{};
        file_version_t held{};
        if (fstat(file.fd, &st) || !S_ISREG(st.st_mode) || fversion(file.fd, &held) || !held.filesystem) return false;
        error = picker_text("List changed. Go back and preview again.");
        if (!picker_revision(named.object, held) || (version.filesystem && !picker_revision(version, held))) return false;
        version = held;

        const size_t limit = report ? max_report_bytes : FilePicker::collection_limit * 256;
        error = picker_text("Empty or oversized list. Limit: ") + std::to_string(FilePicker::collection_limit) + picker_text(" paths.");
        if (report) error = picker_text("Empty or oversized positions0 report (512 KiB maximum).");
        if (st.st_size <= 0 || uint64_t(st.st_size) > limit) return false;
        std::string record, line;
        std::map<std::string, size_t> groups;
        size_t field = 0, document = 0;
        size_t total = 0;
        char buffer[4096];
        for (;;) {
            auto n = read(file.fd, buffer, sizeof(buffer));
            if (n < 0 && errno == EINTR) continue;
            error = picker_text("Incomplete list or read error. Every path must end with NUL.");
            if (n < 0 || total + size_t(n) > size_t(st.st_size)) return false;
            if (!n) break;
            total += n;
            for (ssize_t i = 0; i < n; ++i) {
                if (buffer[i]) {
                    if (!field && record.size() == 255) {
                        error = picker_text("List record exceeds 255 bytes.");
                        return false;
                    }
                    record += buffer[i];
                    continue;
                }
                if (field) {
                    if (!coordinate(record)) {
                        error = picker_text("Invalid or overflowing line or column at hit ") + std::to_string(hits.size() + 1);
                        return false;
                    }
                    if (field == 1) {
                        line.swap(record);
                        field = 2;
                    } else {
                        hits.push_back({document, std::move(line), std::move(record)});
                        field = 0;
                    }
                    record.clear();
                    continue;
                }
                if (hits.size() == max_hits || (!report && paths.size() == FilePicker::collection_limit)) {
                    error = picker_text("Too many records in the list.");
                    return false;
                }
                error = picker_text("Invalid or oversized path at record ") + std::to_string((report ? hits.size() : paths.size()) + 1);
                if (record.empty()) return false;
                auto path = record.front() == '/' ? record : join_path(base.empty() ? parent_dir(source) : base, record);
                record.clear();
                if (!Move::safe(path) || path == "/") return false;
                auto original = path;
                if (!from.empty() && Move::below(path, from)) {
                    path = join_path(to, path.substr(from.size() + (from != "/")));
                    if (!Move::safe(path)) return false;
                }
                if (report) {
                    auto [it, fresh] = groups.emplace(path, paths.size());
                    document = it->second;
                    field = 1;
                    if (!fresh) continue;
                }
                paths.push_back({std::move(original), std::move(path)});
            }
        }
        if (report && (field || !record.empty())) {
            error = picker_text("Incomplete positions0 record: expected path, line and column ending in NUL.");
            return false;
        }
        if (total != size_t(st.st_size) || !record.empty() || paths.empty()) return false;
        error = picker_text("List changed. Preview again.");
        if (fversion(file.fd, &held) || !picker_revision(version, held) || !file.finish() || !current()) return false;
        error.clear();
        return true;
    }

    template<class Reader>
    static int inspect(const std::string &path, DocumentVersion &now, Reader read_version) {
        auto epoch = szpont_tree_epoch();
        if (int rc = CollectionRelocation::directories(parent_dir(path))) return rc;
        if (int rc = read_version(path, now, false)) return rc;
        return epoch == szpont_tree_epoch() ? 0 : EAGAIN;
    }

    // Resolve each distinct spelling once. Replay the preview's grouping on
    // commit so a replaced alias can never become a newly selected document.
    template<class Reader>
    bool group(std::vector<Record> &paths, std::vector<Hit> &hits, bool preview, Reader reader,
               std::string &error) {
        if (!report) {
            if (preview) for (auto &path : paths) path.issue = inspect(path.resolved, path.approved, reader);
            return true;
        }
        Index identities;
        std::vector<Record> rows;
        std::vector<size_t> remap;
        for (auto &path : paths) {
            size_t index = rows.size();
            if (preview) {
                path.issue = inspect(path.resolved, path.approved, reader);
                if (!path.issue) {
                    auto [it, fresh] = identities.emplace(identity(path.approved.file), index);
                    if (!fresh) {
                        index = it->second;
                        if (!rows[index].approved.file.same_revision(path.approved.file)) {
                            error = picker_text("Imported document changed. Go back and preview again.");
                            return false;
                        }
                        aliases.emplace(path.resolved, Alias{index, path.approved});
                        ++rows[index].alias_count;
                    }
                }
            } else if (auto it = aliases.find(path.resolved); it != aliases.end()) {
                index = it->second.document;
                if (index >= rows.size()) return false;
            }
            remap.push_back(index);
            if (index == rows.size()) rows.push_back(std::move(path));
        }
        if (preview) {
            unique_count = identities.size();
            hit_count = hits.size();
        }
        // Keep encounter order even when hits from several aliases interleave.
        for (auto &hit : hits) {
            hit.document = remap[hit.document];
            auto &row = rows[hit.document];
            if (preview && ++row.hits <= 3) {
                if (!row.first.empty()) row.first += ", ";
                row.first += hit.line.substr(hit.line.find_first_not_of('0')) + ":" +
                             hit.column.substr(hit.column.find_first_not_of('0'));
            }
        }
        paths.swap(rows);
        return true;
    }
};
