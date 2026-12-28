#pragma once

// Lists supply paths and optional coordinates. Approvals come from this account's
// filesystem, and the worker reads the same list again under the catalogue lock.
struct PickerCollectionImport {
    std::string source, base, from, to;
    file_version_t version{};
    PickerIdentity source_parent{};
    bool report{}, versioned{}, from_collection{};
    static constexpr std::string_view header{"\0SZPOS1\0", 8};
    size_t hit_count{}, unique_count{};
    std::string snapshot{};
    std::vector<std::string> invalid{};
    size_t remapped{}, collisions{};
    struct Alias { size_t document; DocumentVersion approved; };
    std::map<std::string, Alias> aliases{};
    bool expand{}, limited{};
    std::optional<FilePicker::Filter> filter{};
    std::shared_ptr<std::atomic<bool>> stop{};
    // A transient project has no manifest. Bind its explicit operands to the
    // transfer tokens before enqueueing any directory, including cut parents.
    struct Transfer {
        const std::atomic<uint64_t> &generation;
        uint64_t expected;
        struct Source { file_version_t file, parent; };
        std::map<std::string, Source> sources{};
    };
    const Transfer *transfer{}; // borrowed only for the worker's scan_files call
    bool cancelled() const {
        return (stop && stop->load()) || (transfer && transfer->generation != transfer->expected);
    }
    using Folders = std::map<std::string, PickerIdentity>;
    Folders folders{};
    std::vector<std::string> reviewed{};
    struct Skip { std::string path; const char *reason; };
    std::vector<Skip> skipped{};
    size_t direct{}, discovered{};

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

    template<class Cancelled>
    static bool check_folders(const Folders &folders, Cancelled cancelled) {
        for (const auto &[path, expected] : folders) {
            PickerIdentity now;
            if (cancelled() || CollectionRelocation::directories(parent_dir(path)) ||
                now.read(path, -1, false) || !expected.same_revision(now) || access(path.c_str(), R_OK | X_OK)) return false;
        }
        return true;
    }

    bool current(bool staged = false) const {
        auto epoch = szpont_tree_epoch();
        if (!check_folders(folders, [this] { return cancelled(); })) return false;
        if (transfer) return epoch == szpont_tree_epoch();
        PickerIdentity parent;
        auto directory = parent_dir(source);
        return version.filesystem && !CollectionRelocation::directories(directory) &&
               !parent.read(directory, -1, false) && parent == source_parent &&
               (!report || staged || parent.same_revision(source_parent)) &&
               PickerJournal::matches(source, version) && epoch == szpont_tree_epoch();
    }

    // Match grep --positions0, independently of the document set limit.
    static constexpr size_t max_report_bytes = 512 * 1024, max_hits = 4096;

    static bool positions(const std::string &file) {
        return file.size() >= 11 && picker_key(std::string_view(file).substr(file.size() - 11)) == ".positions0";
    }

    struct Record {
        std::string original, resolved;
        DocumentVersion approved{};
        int issue{};
        size_t alias_count{};
        size_t hits{};
        std::string first{};
        bool collision{};
        bool discovered{};
    };
    struct Hit {
        size_t document{};
        std::string line, column;
        std::string metadata{}, encoding{}, context{};
        file_version_t expected{};
        enum State { Unchecked, Current, Stale, InvalidText, Outside, Limit, Unreadable } state{Unchecked};
        bool included{};

        bool parse_metadata() {
            auto colon = metadata.find(':');
            if (colon == metadata.npos || metadata.size() != colon + 65) return false;
            encoding = metadata.substr(0, colon);
            if (!encoding.empty() && !CollectedDocument::encoding(encoding)) return false;
            size_t offset = colon + 1;
            for (auto word : {&expected.filesystem, &expected.inode, &expected.generation, &expected.changes}) {
                uint64_t value = 0;
                for (unsigned i = 0; i < 16; ++i) {
                    char c = metadata[offset++];
                    unsigned digit;
                    if (c >= '0' && c <= '9') digit = c - '0';
                    else if (c >= 'a' && c <= 'f') digit = c - 'a' + 10;
                    else if (c >= 'A' && c <= 'F') digit = c - 'A' + 10;
                    else return false;
                    value = (value << 4) | digit;
                }
                *word = value;
            }
            return expected.filesystem != 0;
        }

        bool operator==(const Hit &other) const {
            return document == other.document && line == other.line && column == other.column && metadata == other.metadata;
        }

        FilePicker::OpenPosition position() const {
            return {strtoull(line.c_str(), nullptr, 10), strtoull(column.c_str(), nullptr, 10),
                    encoding, !metadata.empty(), metadata.empty() || metadata.front() == ':'};
        }
    };
    std::vector<Hit> reviewed_hits{}, export_hits{};
    void verify_positions(std::vector<Record> &, std::vector<Hit> &);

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
        auto epoch = szpont_tree_epoch();
        PickerIdentity named, parent;
        const auto directory = parent_dir(source);
        if (Move::directories(directory) || parent.read(directory, -1, false) ||
            named.read(source, -1, false) || !S_ISREG(named.type)) return false;
        PickerCollectionJournal::Stage file{open(source.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK)};
        if (file.fd < 0) return false;
        struct stat st{};
        file_version_t held{};
        if (fstat(file.fd, &st) || !S_ISREG(st.st_mode) || fversion(file.fd, &held) || !held.filesystem) return false;
        error = picker_text("List changed. Go back and preview again.");
        if (epoch != szpont_tree_epoch() || !picker_revision(named.object, held) ||
            (version.filesystem && (!(source_parent == parent) || (report && !source_parent.same_revision(parent)) ||
                                    !picker_revision(version, held)))) return false;
        source_parent = parent;
        version = held;

        const size_t limit = report ? max_report_bytes : FilePicker::collection_limit * 256;
        error = picker_text("Empty or oversized list. Limit: ") + std::to_string(FilePicker::collection_limit) + picker_text(" paths.");
        if (report) error = picker_text("Empty or oversized positions0 report (512 KiB maximum).");
        if (st.st_size <= 0 || uint64_t(st.st_size) > limit) return false;
        std::string bytes(size_t(st.st_size), '\0');
        error = picker_text("Incomplete list or read error. Every path must end with NUL.");
        for (size_t total = 0; total < bytes.size();) {
            auto n = read(file.fd, bytes.data() + total, bytes.size() - total);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            total += n;
        }
        error = picker_text("List or folder changed. Go back and preview again.");
        if (fversion(file.fd, &held) || !picker_revision(version, held) || !file.finish() || !current() ||
            (!snapshot.empty() && snapshot != bytes)) return false;
        snapshot = std::move(bytes);
        invalid.clear();
        remapped = collisions = 0;
        const auto &root = base.empty() ? directory : base;
        std::map<std::string, size_t> groups;
        versioned = report && std::string_view(snapshot).substr(0, header.size()) == header;
        size_t offset = versioned ? header.size() : 0;
        if (report && (offset == snapshot.size() || snapshot[offset] == '\0')) {
            error = picker_text("Invalid or empty SZPOS1 report.");
            return false;
        }
        auto field = [&](std::string &value) {
            auto end = snapshot.find('\0', offset);
            if (end == snapshot.npos) return false;
            value.assign(snapshot, offset, end - offset);
            offset = end + 1;
            return true;
        };
        for (size_t number = 1; offset < snapshot.size(); ++number) {
            if (cancelled()) return false;
            if (number > (report ? max_hits : FilePicker::collection_limit)) {
                error = picker_text("Too many records in the list.");
                return false;
            }
            // Consume the entire tuple before resolving anything. Only a fully
            // framed invalid record can be skipped without losing alignment.
            std::string record;
            Hit hit;
            if (!field(record) || (report && (!field(hit.line) || !field(hit.column)))) {
                error = report ? picker_text("Incomplete positions0 record: expected path, line and column ending in NUL.")
                               : picker_text("Incomplete list or read error. Every path must end with NUL.");
                return false;
            }
            if (versioned && (!field(hit.metadata) || !hit.parse_metadata())) {
                error = picker_text("Invalid SZPOS1 encoding or revision at hit ") + std::to_string(number);
                return false;
            }
            if (report && (!coordinate(hit.line) || !coordinate(hit.column))) {
                invalid.push_back(picker_text("Invalid or overflowing line or column at hit ") + std::to_string(number));
                continue;
            }
            auto original = record.empty() || record.front() == '/' ? record : join_path(root, record);
            auto path = original;
            bool safe = Move::safe(original) && original != "/";
            if (safe && !report && expand && original == from) {
                path = to;
            } else if (safe && !from.empty() && Move::below(original, from)) {
                path = join_path(to, original.substr(from.size() + (from != "/")));
                safe = Move::safe(path);
            }
            if (!safe) {
                error = picker_text("Invalid or oversized path at record ") + std::to_string(number);
                if (!report) return false;
                invalid.push_back(error);
                continue;
            }
            if (report) {
                auto [it, fresh] = groups.emplace(path, paths.size());
                hit.document = it->second;
                hits.push_back(std::move(hit));
                if (!fresh) {
                    auto &prior = paths[it->second];
                    // A mapped and an unmapped operand may now name one file.
                    // Require explicit inclusion, regardless of encounter order.
                    if (prior.original != original && !prior.collision) {
                        prior.collision = true;
                        ++collisions;
                        if (original != path) {
                            prior.original = std::move(original);
                            ++remapped;
                        }
                    }
                    continue;
                }
                remapped += original != path;
            }
            paths.push_back({std::move(original), std::move(path)});
        }
        error.clear();
        return true;
    }

    // Settings restore and collection verification inspect standalone documents
    // without an active walker or any clipboard provenance.
    template<class Reader>
    static int inspect(const std::string &path, DocumentVersion &now, Reader read_version) {
        return inspect_entry(path, now, read_version, nullptr, nullptr);
    }

    template<class Reader>
    int inspect(const std::string &path, DocumentVersion &now, Reader read_version, PickerIdentity *entry) const {
        return inspect_entry(path, now, read_version, entry, transfer);
    }

    template<class Reader>
    static int inspect_entry(const std::string &path, DocumentVersion &now, Reader read_version,
                             PickerIdentity *entry, const Transfer *transfer) {
        auto epoch = szpont_tree_epoch();
        if (int rc = CollectionRelocation::directories(parent_dir(path))) return rc;
        if (entry) {
            if (int rc = entry->read(path, -1, false)) return rc;
            if (transfer) {
                auto it = transfer->sources.find(path);
                if (it != transfer->sources.end()) {
                    const auto &source = it->second;
                    if (source.file.filesystem && !picker_revision(source.file, entry->object)) return EAGAIN;
                    if (source.parent.filesystem) {
                        PickerIdentity parent;
                        if (int rc = parent.read(parent_dir(path), -1, false)) return rc;
                        if (!PickerIdentity::same(source.parent, parent.object)) return EAGAIN;
                    }
                }
            }
            if (epoch != szpont_tree_epoch()) return EAGAIN;
            if (S_ISDIR(entry->type)) return EISDIR;
        }
        if (int rc = read_version(path, now, false)) return rc;
        if (entry && !entry->same_revision(now.file)) return EAGAIN;
        return epoch == szpont_tree_epoch() ? 0 : EAGAIN;
    }

#include "PickerDirectoryImport.hpp"

    // Resolve each distinct spelling once. Replay the preview's grouping on
    // commit so a replaced alias can never become a newly selected document.
    template<class Reader>
    bool group(std::vector<Record> &paths, std::vector<Hit> &hits, bool preview, Reader reader,
               std::string &error) {
        if (!report) {
            if (preview) return scan_files(paths, reader, error);
            // load() already verified the exact manifest and every directory.
            // Replay only the reviewed spellings, never select new children.
            paths.clear();
            for (const auto &path : reviewed) paths.push_back({{}, path});
            return true;
        }
        Index identities;
        std::vector<Record> rows;
        std::vector<size_t> remap;
        for (auto &path : paths) {
            if (cancelled()) return false;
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
                        rows[index].collision |= path.collision;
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
        if (preview) {
            verify_positions(rows, hits);
            if (cancelled() || !current()) {
                error = picker_text("List or folder changed. Go back and preview again.");
                return false;
            }
            reviewed_hits = std::move(hits);
        } else if (hits != reviewed_hits) {
            error = picker_text("List changed. Go back and preview again.");
            return false;
        }
        paths.swap(rows);
        return true;
    }
};
