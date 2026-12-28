#pragma once

// FilePicker and Settings share the same native document format.
struct CollectedDocument {
    std::string path;
    DocumentVersion approved;
    std::vector<FilePicker::OpenPosition> positions{};

    static bool encoding(std::string_view name) {
        return SzpontDesktop::DocumentLaunch::position_encoding(name);
    }

    bool compatible(const CollectedDocument &other) const {
        return positions.empty() || other.positions.empty() || positions.front().encoding == other.positions.front().encoding;
    }

    // Multiset union in encounter order. Reimporting the same stream is
    // idempotent, but repeated hits and distinct declarations survive.
    bool merge_hits(const CollectedDocument &other) {
        if (other.positions.empty()) return false;
        auto key = [](const FilePicker::OpenPosition &p) {
            return std::make_tuple(p.line, p.column, p.versioned, p.automatic);
        };
        std::map<decltype(key(other.positions.front())), size_t> remaining;
        for (const auto &point : positions) ++remaining[key(point)];
        size_t before = positions.size();
        for (const auto &point : other.positions) {
            auto &copies = remaining[key(point)];
            if (copies) --copies;
            else positions.push_back(point);
        }
        return positions.size() != before;
    }
};

// Keep the full approval, including
// symlink tokens and stat fallback, rather than just the public OpenFile view.
struct PickerCollections {
    using Documents = std::vector<CollectedDocument>;
    static constexpr size_t max_sets = 16;
    static constexpr size_t max_bytes = 1024 * 1024;
    uint64_t revision{};
    file_version_t version{}; // Snapshot token, never serialized into the profile.
    std::map<std::string, Documents> sets;

    static bool valid_text(const std::string &s, size_t limit) {
        return !s.empty() && s.size() <= limit && Utf8::valid(s) &&
            std::none_of(s.begin(), s.end(), [](unsigned char c) { return c < 32 || c == 127; });
    }

    static bool valid_path(const std::string &s) {
        return !s.empty() && s.size() <= 255 && Utf8::valid(s) &&
            std::none_of(s.begin(), s.end(), [](unsigned char c) {
                return (c < 32 && c != '\t' && c != '\n' && c != '\r') || c == 127;
            });
    }

    // Version 1: little-endian 64-bit fields and length-prefixed strings.
    // Never persist struct padding, pointers or ABI-dependent field widths.
    struct Codec {
        std::string bytes;
        size_t pos{};
        bool reading{};

        bool number(uint64_t &n) {
            if (reading) {
                if (bytes.size() - pos < 8) return false;
                n = 0;
                for (unsigned i = 0; i < 8; ++i) n |= uint64_t((unsigned char)bytes[pos++]) << (8 * i);
            } else {
                for (unsigned i = 0; i < 8; ++i) bytes += char(n >> (8 * i));
            }
            return true;
        }

        bool text(std::string &s, size_t limit, bool path = false) {
            uint64_t length = s.size();
            if (!number(length) || length > limit) return false;
            if (reading) {
                if (length > bytes.size() - pos) return false;
                s.assign(bytes, pos, length);
                pos += length;
            } else bytes += s;
            return path ? valid_path(s) : valid_text(s, limit);
        }

        bool version(file_version_t &v) {
            return number(v.filesystem) && number(v.inode) && number(v.generation) && number(v.changes);
        }

        bool identity(PickerIdentity &id, mode_t type) {
            if (!version(id.object) || !version(id.link)) return false;
            uint64_t size = id.size, mt = id.modified.tv_sec, mn = id.modified.tv_nsec;
            uint64_t ct = id.changed.tv_sec, cn = id.changed.tv_nsec;
            if (!number(size) || !number(mt) || !number(mn) || !number(ct) || !number(cn) ||
                mn >= 1000000000 || cn >= 1000000000) return false;
            id.type = type;
            id.size = size;
            id.modified = {time_t(mt), long(mn)};
            id.changed = {time_t(ct), long(cn)};
            return true;
        }

        // The approval immediately preceding this stream owns its revision.
        bool positions(CollectedDocument &doc) {
            uint64_t n = doc.positions.size();
            if (!number(n) || n > 4096 || (n && !doc.approved.file.object.filesystem)) return false;
            doc.positions.resize(n);
            for (auto &hit : doc.positions) {
                uint64_t flags = hit.versioned | (hit.automatic << 1);
                if (!number(hit.line) || !hit.line || hit.line > INT64_MAX ||
                    !number(hit.column) || !hit.column || hit.column > INT64_MAX ||
                    !text(hit.encoding, 12) || !CollectedDocument::encoding(hit.encoding) ||
                    hit.encoding != doc.positions.front().encoding || !number(flags) || flags > 3) return false;
                hit.versioned = flags & 1;
                hit.automatic = flags & 2;
            }
            return true;
        }

        bool process(PickerCollections &data) {
            constexpr uint64_t magic = 0x3153544553505a53ULL; // SZPSETS1
            constexpr uint64_t with_hits = 0x3253544553505a53ULL; // SZPSETS2
            uint64_t tag = with_hits, uid = geteuid(), count = data.sets.size();
            if (!number(tag) || (tag != magic && tag != with_hits) || !number(uid) || uid != geteuid() ||
                !number(data.revision) || !data.revision || !number(count) || count > max_sets) return false;
            auto it = data.sets.begin();
            for (size_t i = 0; i < count; ++i) {
                std::string name = reading ? std::string{} : it->first;
                if (!text(name, 64) || ProfileIO::trim(name) != name) return false;
                if (reading && !data.sets.try_emplace(name).second) return false;
                auto &docs = data.sets.at(name);
                uint64_t n = docs.size();
                if (!number(n) || !n || n > FilePicker::collection_limit) return false;
                docs.resize(n);
                std::set<std::string> seen;
                for (auto &doc : docs) {
                    if (!text(doc.path, 255, true) || doc.path.front() != '/' || doc.path.back() == '/' ||
                        !seen.insert(doc.path).second || !identity(doc.approved.file, S_IFREG) ||
                        !identity(doc.approved.parent, S_IFDIR) || (tag == with_hits && !positions(doc))) return false;
                }
                if (!reading) ++it;
            }
            return reading ? pos == bytes.size() : bytes.size() <= max_bytes;
        }
    };

    static bool load(int fd, PickerCollections &data, const std::string *expected = nullptr) {
        struct stat st{};
        if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 0077) ||
            st.st_nlink != 1 || st.st_size <= 0 || size_t(st.st_size) > max_bytes) return false;
        Codec codec;
        codec.reading = true;
        codec.bytes.resize(st.st_size);
        for (size_t pos = 0; pos < codec.bytes.size();) {
            auto n = read(fd, codec.bytes.data() + pos, codec.bytes.size() - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) return false;
            pos += n;
        }
        return (!expected || codec.bytes == *expected) && codec.process(data);
    }
};

#include "PickerCollectionJournal.hpp"
#include "CollectionRelocation.hpp"
#include "PickerCollectionImport.hpp"

struct CollectionEdit {
    enum Operation { Read, Create, Update, Delete, Merge, Move, Import } operation{Read};
    PickerCollectionImport import;
    std::string output;
    bool working() const { return operation == Import && name.empty(); }
    bool exporting() const { return !output.empty(); }
    std::string name;
    using Documents = PickerCollections::Documents;
    // Empty is unambiguous: the codec forbids empty named sets.
    Documents base, documents, disk, working_base;
    std::set<std::string> unresolved;
    std::vector<bool> local_valid, disk_valid;
    bool review{}, copy{}, accept_disk{};
    PickerCollections result;
    ProfileSave state{ProfileSave::Failed};
    std::string error;

    static bool same_file(const CollectedDocument &a, const CollectedDocument &b) {
        return a.path == b.path && a.approved.same_parent(b.approved) &&
               a.approved.file.same_revision(b.approved.file);
    }

    static bool same(const CollectedDocument &a, const CollectedDocument &b) {
        return same_file(a, b) && a.positions == b.positions;
    }

    static bool equal(const Documents &a, const Documents &b) {
        return std::equal(a.begin(), a.end(), b.begin(), b.end(), same);
    }

    using Reader = int (*)(const std::string &, DocumentVersion &, bool);
    Documents dependencies; // Spellings folded into a representative during review.
    std::set<std::string> unavailable_targets;

    static bool combine(Documents &out, const CollectedDocument &doc, std::string &error) {
        for (auto &target : out) {
            if (target.path != doc.path && !PickerIdentity::same(target.approved.file.object, doc.approved.file.object)) continue;
            if (!(target.path == doc.path ? same_file(target, doc) :
                  PickerCollectionImport::same_alias_revision(target.approved.file, doc.approved.file))) {
                error = picker_text("Revision conflict: exclude conflicting entries or repair the sets first.");
                return false;
            }
            if (!target.compatible(doc)) {
                error = picker_text("Select one encoding per document.");
                return false;
            }
            target.merge_hits(doc);
            if (target.positions.size() <= PickerCollectionImport::max_hits) return true;
            error = picker_text("Too many records in the list.");
            return false;
        }
        out.push_back(doc);
        return true;
    }

    struct Input {
        std::string set;
        CollectedDocument doc;
        int issue{};
        bool included{};
        size_t position{};
        bool duplicate{}, conflict{};
        std::string original{}; // Before any folder remapping.

        std::string locations{};
        bool collision{};
        bool discovered{};
        std::vector<size_t> hit_indices{};
        size_t cursor{};
        PickerIdentity reviewed_parent{};

        int check(Reader read_version, PickerIdentity *capture = nullptr) const {
            DocumentVersion now;
            if (int rc = read_version(doc.path, now, true)) return rc;
            if (capture) *capture = now.parent;
            else if (reviewed_parent.type && !reviewed_parent.same_revision(now.parent)) return EAGAIN;
            return doc.approved.same_parent(now) && doc.approved.file.same_revision(now.file) ? 0 : EAGAIN;
        }
    };
    std::vector<std::string> sources;
    std::vector<Input> inputs;
    uint64_t expected_revision{};
    file_version_t expected_version{};
    bool preview{};
    size_t selected{}, selected_hits{}, duplicates{}, unavailable{}, conflicts{};
    bool transfer() const { return operation == Merge || operation == Move || operation == Import; }

    // The destination prefix is immutable. Keep original approvals even when
    // unavailable; moving a reference never approves a replacement file.
    void plan() {
        documents = working_base;
        base.clear(); // remainder of the single move source
        selected = selected_hits = duplicates = unavailable = conflicts = 0;
        std::map<std::string, size_t> positions;
        PickerCollectionImport::Index target;
        for (size_t i = 0; i < documents.size(); ++i) {
            positions.emplace(documents[i].path, i);
            target.emplace(PickerCollectionImport::identity(documents[i].approved.file), i);
        }
        bool encoding_conflict = false, too_many = false;
        for (auto &row : inputs) {
            row.duplicate = row.conflict = false;
            unavailable += row.issue != 0;
            if (!row.included) {
                row.position = 0;
                if (operation == Move) {
                    base.push_back(row.doc);
                    row.position = base.size();
                }
                continue;
            }
            selected += working() || row.set != name;
            if (!row.hit_indices.empty()) {
                row.doc.positions.clear();
                for (size_t index : row.hit_indices) {
                    const auto &hit = import.reviewed_hits[index];
                    if (!hit.included) continue;
                    ++selected_hits;
                    if (!row.doc.positions.empty() && row.doc.positions.front().encoding != hit.encoding)
                        row.conflict = encoding_conflict = true;
                    row.doc.positions.push_back(hit.position());
                }
                if (row.conflict) { ++conflicts; continue; }
            }
            auto [it, added] = positions.emplace(row.doc.path, documents.size());
            bool alias = false;
            if (added && (!row.issue || !row.doc.positions.empty())) {
                auto key = PickerCollectionImport::identity(row.doc.approved.file);
                auto [found, fresh] = target.emplace(key, documents.size());
                if (!fresh && (row.set.empty() || (row.set != name &&
                    (!row.doc.positions.empty() || !documents[found->second].positions.empty())))) {
                    // Keep the existing target spelling and its own link approval.
                    it->second = found->second;
                    alias = true;
                }
            }
            row.position = it->second + 1;
            if (added && !alias) {
                documents.push_back(row.doc);
                continue;
            }
            auto &prior = documents[it->second];
            bool compatible = prior.path != row.doc.path ?
                PickerCollectionImport::same_alias_revision(prior.approved.file, row.doc.approved.file) : same_file(prior, row.doc);
            if (!row.doc.positions.empty() && (row.issue || unavailable_targets.count(prior.path))) compatible = false;
            if (compatible && !prior.compatible(row.doc)) {
                compatible = false;
                encoding_conflict = true;
            }
            if (!compatible) {
                row.conflict = true;
                ++conflicts;
                continue;
            }
            row.duplicate = !prior.merge_hits(row.doc);
            too_many |= prior.positions.size() > PickerCollectionImport::max_hits;
            duplicates += row.duplicate;
        }
        error.clear();
        if (import.limited) error = picker_text("Scan limit reached (2048 entries, 128 folders, 16 levels). Narrow the list and preview again.");
        else if (encoding_conflict) error = picker_text("Encoding conflict. Exclude the conflicting document or choose another set.");
        else if (conflicts) error = picker_text("Revision conflict: exclude conflicting entries or repair the sets first.");
        else if (too_many) error = picker_text("Too many records in the list.");
        else if (operation == Import && selected == duplicates) error = picker_text("No new readable documents selected. Go back to repair paths.");
        else if (!selected) error = picker_text("Select documents to transfer.");
        else if (documents.size() > FilePicker::collection_limit) error = picker_text("Too many documents. Exclude some entries.");
        else if (!working() && result.sets.size() >= PickerCollections::max_sets && !result.sets.count(name) &&
                 !(operation == Move && base.empty())) error = picker_text("Limit: 16 document sets.");
    }

    bool current_import(Reader read_version) {
        auto epoch = szpont_tree_epoch();
        auto current = [&](const std::string &path, const DocumentVersion &approved) {
            DocumentVersion now;
            return !import.inspect(path, now, read_version) && approved.same_parent(now) &&
                   (!import.report || approved.parent.same_revision(now.parent)) &&
                   approved.file.same_revision(now.file);
        };
        const size_t prefix = name.empty() ? 0 : std::count_if(inputs.begin(), inputs.end(),
            [](const Input &row) { return !row.set.empty(); });
        for (const auto &[path, alias] : import.aliases) {
            size_t index = prefix + alias.document;
            if (index >= inputs.size() || (inputs[index].included && !current(path, alias.approved))) {
                error = picker_text("Imported document changed. Go back and preview again.");
                return false;
            }
        }
        for (const auto &row : inputs) {
            if (!row.set.empty() || !row.included) continue;
            if (!exporting() && import.report && row.position && row.position <= working_base.size()) {
                const auto &target = working_base[row.position - 1];
                DocumentVersion now;
                if (read_version(target.path, now, true) || !target.approved.parent.same_revision(now.parent) ||
                    !target.approved.file.same_revision(now.file)) {
                    error = picker_text("Document status changed. Preview again: ") + target.path;
                    return false;
                }
            }
            if (!current(row.doc.path, row.doc.approved)) {
                error = picker_text("Imported document changed. Go back and preview again.");
                return false;
            }
        }
        if (import.current() && (!import.report || epoch == szpont_tree_epoch())) return true;
        error = picker_text("List or folder changed. Go back and preview again.");
        return false;
    }

    void save_positions(const PickerViewProfile &, Reader, const std::vector<PickerCollectionImport::Hit> &, size_t);

    bool prepare_transfer(const PickerViewProfile &profile, Reader read_version) {
        auto &sets = result.sets;
        if (expected_revision != result.revision || !picker_revision(expected_version, result.version)) {
            state = ProfileSave::Conflict;
            return false;
        }
        if ((!working() && !PickerCollections::valid_text(name, 64)) || ProfileIO::trim(name) != name ||
            (operation != Import && sources.empty()) || (operation == Move && sources.size() != 1)) return false;
        std::set<std::string> seen{name};
        size_t index = 0;
        auto append = [&](const std::string &from) {
            for (const auto &doc : sets.at(from)) {
                if (preview) {
                    inputs.push_back({from, doc, 0, from == name || operation == Merge});
                    auto &row = inputs.back();
                    row.issue = row.check(read_version, &row.reviewed_parent);
                    if (row.issue && from == name) unavailable_targets.insert(doc.path);
                } else {
                    if (index >= inputs.size()) return false;
                    auto &row = inputs[index];
                    if (row.set != from || !same(row.doc, doc) || (from == name && !row.included)) return false;
                    row.doc = doc;
                }
                ++index;
            }
            return true;
        };
        if (sets.count(name) && !append(name)) return false;
        if (preview && working() && import.report) {
            for (auto &target : working_base) {
                DocumentVersion now;
                if (!read_version(target.path, now, true) && target.approved.same_parent(now) &&
                    target.approved.file.same_revision(now.file)) target.approved.parent = now.parent;
                else unavailable_targets.insert(target.path);
            }
        }
        if (operation == Import) {
            std::vector<PickerCollectionImport::Record> paths;
            std::vector<PickerCollectionImport::Hit> hits;
            if (!import.load(paths, error, hits) || !import.group(paths, hits, preview, read_version, error)) return false;
            const size_t prefix = index;
            for (auto &record : paths) {
                if (preview) {
                    inputs.push_back({{}, {std::move(record.resolved), record.approved}});
                    auto &row = inputs.back();
                    row.collision = record.collision;
                    row.discovered = record.discovered;
                    if (record.hits) row.locations = picker_text("Hits: ") + std::to_string(record.hits) + " · " + record.first +
                        (record.hits > 3 ? ", …" : "");
                    if (record.alias_count) row.locations += picker_text(" · Aliases: ") + std::to_string(record.alias_count);
                    row.original = std::move(record.original);
                    row.issue = record.issue;
                    row.included = !row.issue && !row.collision;
                } else if (index >= inputs.size() || !inputs[index].set.empty() ||
                           inputs[index].doc.path != record.resolved || (inputs[index].included && inputs[index].issue)) return false;
                ++index;
            }
            if (import.report) {
                using Hit = PickerCollectionImport::Hit;
                std::vector<bool> selected_rows(paths.size());
                std::vector<std::string> interpretations(paths.size());
                for (size_t i = 0; i < import.reviewed_hits.size(); ++i) {
                    const auto &hit = import.reviewed_hits[i];
                    auto &row = inputs[prefix + hit.document];
                    if (preview) row.hit_indices.push_back(i);
                    if (hit.included) {
                        auto &encoding = interpretations[hit.document];
                        if (!encoding.empty() && encoding != hit.encoding) {
                            error = picker_text("Select one encoding per document.");
                            return false;
                        }
                        encoding = hit.encoding;
                        selected_rows[hit.document] = true;
                    }
                    if (hit.included && (hit.state != Hit::Current || (!preview && !row.included) ||
                        (import.versioned && !picker_revision(hit.expected, row.doc.approved.file.object)))) {
                        error = picker_text("Imported document changed. Go back and preview again.");
                        return false;
                    }
                }
                for (size_t i = 0; i < paths.size(); ++i) {
                    auto &row = inputs[prefix + i];
                    if (preview) row.included = selected_rows[i];
                    else if (row.included != selected_rows[i]) return false;
                }
            }
            if (exporting()) {
                if (index == inputs.size() && !hits.empty()) save_positions(profile, read_version, hits, prefix);
                return false;
            }
        } else {
            for (const auto &from : sources)
                if (!seen.insert(from).second || !sets.count(from) || !append(from)) return false;
        }
        if (index != inputs.size()) return false;
        plan();
        if (preview) {
            state = ProfileSave::Saved;
            return false;
        }
        if (working()) {
            if (error.empty() && current_import(read_version)) state = ProfileSave::Saved;
            return false;
        }
        if (!error.empty() || result.revision == UINT64_MAX) return false;
        if (operation == Move) {
            if (base.empty()) sets.erase(sources.front());
            else sets.at(sources.front()) = std::move(base);
        }
        sets[name] = std::move(documents);
        return true;
    }

    template<class Current>
    bool prepare_single(Current current) {
        auto &sets = result.sets;
        if (auto it = sets.find(name); it != sets.end()) disk = it->second;
        // Rebase just this name onto the locked catalogue. Never hold the
        // journal locks across user interaction, even on a second conflict.
        if (!equal(base, disk)) {
            if (copy) {
                error = picker_text("Name already used. Choose another name.");
                return false;
            }
            for (auto &doc : documents) local_valid.push_back(current(doc, &doc.approved.parent));
            for (auto &doc : disk) disk_valid.push_back(current(doc, &doc.approved.parent));
            review = true;
            state = ProfileSave::Conflict;
            return false;
        }
        if (accept_disk) {
            state = ProfileSave::Saved;
            return false;
        }
        if (result.revision == UINT64_MAX || (operation == Create) != disk.empty()) {
            error = picker_text("Cannot apply this edit. Reload sets.");
            return false;
        }
        if (operation == Delete) sets.erase(name);
        else sets[name] = std::move(documents);
        return true;
    }

    void execute(const PickerViewProfile &profile, Reader read_version) {
        if (!profile.attached()) return;
        PickerCollectionJournal journal(profile);
        state = journal.resolve(result);
        if (state != ProfileSave::Saved) {
            error = picker_text("Cannot recover document sets. Working list kept.");
            return;
        }
        if (operation == Read && !accept_disk) return;
        state = ProfileSave::Failed;
        if (!profile.attached()) return;
        auto &sets = result.sets;
        auto current = [&](const CollectedDocument &doc, PickerIdentity *capture = nullptr, bool reviewed = false) {
            DocumentVersion now;
            if (read_version(doc.path, now, true) || !doc.approved.same_parent(now) ||
                !doc.approved.file.same_revision(now.file)) return false;
            if (capture) *capture = now.parent;
            return !reviewed || doc.approved.parent.same_revision(now.parent);
        };
        bool importing_new = operation == Import && !sets.count(name);
        if (!(transfer() ? prepare_transfer(profile, read_version) : prepare_single(current))) return;
        ++result.revision; // Keep the revision even after deleting the last set.
        PickerCollections::Codec codec;
        if (!codec.process(result)) {
            error = sets.size() > PickerCollections::max_sets ? picker_text("Limit: 16 document sets.") : picker_text("Invalid set name or document path.");
            state = ProfileSave::Failed;
            return;
        }
        auto kind = importing_new || operation == Create ? PickerCollectionJournal::Create :
                    operation == Import || operation == Merge ? PickerCollectionJournal::Merge :
                    operation == Move ? PickerCollectionJournal::Move :
                    operation == Update ? PickerCollectionJournal::Update : PickerCollectionJournal::Delete;
        state = journal.save(kind, result, codec.bytes, [&] {
            if (transfer()) {
                for (const auto &row : inputs) {
                    if (operation == Import && row.set.empty()) continue;
                    if (row.included && row.check(read_version) != row.issue) {
                        error = picker_text("Document status changed. Preview again: ") + row.doc.path;
                        return false;
                    }
                }
                return operation != Import || current_import(read_version);
            }
            if (operation == Delete) return true;
            for (const auto &doc : dependencies) if (!current(doc, nullptr, true)) {
                error = picker_text("Document status changed. Preview again: ") + doc.path;
                return false;
            }
            const auto &next = sets.at(name);
            for (size_t i = 0; i < next.size(); ++i) {
                // An ordinary partial repair can carry an unresolved entry
                // forward unchanged. Merge and Save As require fresh tokens.
                if (unresolved.count(next[i].path) && i < disk.size() && same(next[i], disk[i])) continue;
                if (!current(next[i])) {
                    error = picker_text("Document changed or missing. Check the list again: ") + next[i].path;
                    return false;
                }
            }
            return true;
        });
        if (state == ProfileSave::Failed && error.empty()) error = picker_text("Cannot save document sets. Working list kept.");
    }
};
