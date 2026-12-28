/* Ordered worksheet import for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_io.hpp"
#include <algorithm>
#include <atomic>
#include <dirent.h>
#include <set>

namespace CalcDocument {

inline bool exchange_document(const std::string &path) {
    return import_suffix(path, ".csv") || import_suffix(path, ".tsv");
}

struct RowErrors {
    size_t count{};
    std::string first;
};

struct ImportSource {
    Target target;
    std::string relative_base;
    char tsv_point{};
    bool branch{};
    std::vector<Record> rows;
    RowErrors errors;
    std::vector<CsvIssue> issues;
    size_t input_bytes{};
    bool included = true;
    std::optional<TextEncoding> encoding;
    std::optional<CsvFormat> csv;

    template<class Worksheet>
    std::string read_text(TextEncoding choice) {
        TextTransfer data;
        data.source = target;
        data.encoding = choice;
        data.csv = csv;
        data.tsv_point = tsv_point;
        auto error = Worksheet::preview_file(data);
        if (!error.empty()) return error;
        adopt(std::move(data));
        return {};
    }

    void adopt(TextTransfer data) {
        target = std::move(data.source);
        input_bytes = data.input_bytes;
        issues = std::move(data.issues);
        encoding = data.encoding;
        rows.clear();
        errors = {};
        for (size_t i = 0; i < data.rows.size(); ++i) {
            if (!data.rows[i].result.empty()) rows.push_back(std::move(data.rows[i]));
            else if (!errors.count++) errors.first = data.entry(i).title;
        }
        if (!issues.empty()) errors.first = issues.front().location() + ": " + issues.front().reason();
    }
};

struct ImportRepair {
    size_t index{};
    std::vector<size_t> marks;
    std::optional<TextTransfer> revision;

    std::vector<SzpontUI::ListEntry> differences(const std::vector<Record> &before,
                                                const std::vector<CsvIssue> &prior) const {
        std::vector<SzpontUI::ListEntry> entries;
        auto describe = [](const Record *row) -> std::string {
            if (!row) return "—";
            auto text = display(row->expression);
            if (text.size() > 160) text = text.substr(0, SzpontUI::Utf8::previous(text, 160)) + "…";
            return text + " = " + display(row->result) + (row->corrected_line ? Msg::corrected_l() + std::to_string(row->corrected_line) : "");
        };
        size_t a = 0, b = 0, index = 0;
        auto next = [](const auto &rows, size_t &pos) -> const Record * {
            while (pos < rows.size() && rows[pos].result.empty()) ++pos;
            return pos < rows.size() ? &rows[pos++] : nullptr;
        };
        for (;;) {
            auto old = next(before, a), now = next(revision->rows, b);
            if (!old && !now) break;
            ++index;
            if (old && now && *old == *now) continue;
            entries.push_back({std::to_string(index) + " · − " + describe(old), "+ " + describe(now), {}});
        }
        if (entries.empty()) entries.push_back({polish() ? "Wyniki bez zmian" : "Results unchanged", {}, {}});
        for (const auto &issue : prior) entries.push_back({"− " + issue.location(), issue.reason(), {}});
        for (const auto &issue : revision->issues) entries.push_back({"+ " + issue.location(), issue.reason(), {}});
        return entries;
    }
};

struct ImportPreview {
    std::vector<Target> sources;
    std::vector<Record> rows;
    std::vector<bool> duplicates;
    bool unique{};
    size_t skipped{}, invalid{}, csv_changes{}, result_bytes{}, result_rows{};
    bool overflow{};
    bool ready() const { return !overflow && !invalid && !rows.empty(); }
};

struct SheetImport {
    std::vector<ImportSource> sources;
    std::vector<Target> manifests;
    struct Directory {
        std::string path;
        file_version_t version;
        bool scanned = true;
        std::vector<std::string> names{};
    };
    std::vector<Directory> directories;
    std::string suggested_base;
    std::vector<Target> roots;
    std::shared_ptr<std::atomic<bool>> cancelled;
    size_t scan_budget = 4096, overlaps{};
    bool full{};
    size_t manifest_budget = 256 * 1024;
    std::optional<size_t> choosing_encoding;
    bool unique = true;
    std::optional<ImportPreview> preview;

    // Bound the working set separately from the final worksheet: several
    // overlapping sheets may fit only after duplicate removal.
    std::string check_limits() const {
        size_t bytes = 0, count = 0, remaining = max_transfer_bytes;
        for (const auto &source : sources) {
            if (source.input_bytes > remaining) return Msg::source_files_exceed_4_mib();
            remaining -= source.input_bytes;
            for (const auto &row : source.rows) bytes += row.bytes();
            count += source.rows.size() + source.errors.count;
            if (bytes > 4 * max_bytes || count > 4 * max_rows)
                return Msg::import_exceeds_4_mib_or();
        }
        return {};
    }

    bool current_project() const {
        for (const auto &dir : directories) {
            if (cancelled && cancelled->load()) return false;
            file_version_t now{};
            if (!local_import_path(dir.path) || szpont_lversion(dir.path.c_str(), &now) ||
                !same(now, dir.version) || (dir.scanned && now.changes != dir.version.changes)) return false;
        }
        for (const auto &manifest : manifests)
            if ((cancelled && cancelled->load()) || !local_import_path(manifest.path) || !current(manifest)) return false;
        return true;
    }

    static bool available(const ImportSource &source) {
        return local_import_path(source.target.path) && current(source.target);
    }

    // Atomic editor saves change the directory token. Only renew it if the
    // visible membership of the scanned folder is still exactly the same.
    std::string check_revision(size_t index, const Target &target) const {
        if (!same(target.parent, sources[index].target.parent)) return failure(EAGAIN);
        for (size_t i = 0; i < sources.size(); ++i)
            if (i != index && sources[i].target.version && same(*sources[i].target.version, *target.version))
                return Msg::overlap();
        for (const auto &dir : directories) {
            if (!dir.scanned || !same(dir.version, target.parent) || dir.version.changes == target.parent.changes) continue;
            auto handle = opendir(dir.path.c_str());
            if (!handle) return failure(errno);
            std::vector<std::string> names;
            bool ok = false;
            while (names.size() <= dir.names.size()) {
                errno = 0;
                auto item = readdir(handle);
                if (!item) { ok = !errno; break; }
                if (item->d_name[0] != '.') names.emplace_back(item->d_name);
            }
            file_version_t now{};
            ok = ok && !fversion(dirfd(handle), &now) && same(now, target.parent) && now.changes == target.parent.changes;
            closedir(handle);
            std::sort(names.begin(), names.end());
            if (!ok || names != dir.names) return failure(EAGAIN);
        }
        return {};
    }

    bool current_inputs() const {
        if (!current_project()) return false;
        for (const auto &source : sources)
            if (source.included && (source.errors.count || !available(source))) return false;
        return true;
    }

    static std::string pin(Target &file) {
        if (!SzpontUI::Utf8::valid(file.path)) return Msg::invalid_utf_8_in_file();
        if (!local_import_path(file.path)) return Msg::choose_an_accessible_local_path();
        auto disk = observe(file.path);
        if (disk.error == EACCES || disk.error == EPERM) return failure(disk.error);
        if (disk.error || (file.version && !disk.matches(file))) return Msg::file_unavailable_or_changed_select();
        file.parent = disk.parent;
        file.version = disk.file;
        return {};
    }

    bool stopped() const { return full || (cancelled && cancelled->load()); }

    void problem(const std::string &path, std::string reason) {
        if (stopped()) return;
        if (sources.size() >= max_import_files) {
            reason = Msg::select_at_most_256_sources();
            full = true;
        }
        auto &source = sources.emplace_back();
        source.target.path = path;
        source.branch = true;
        source.errors = {1, std::move(reason)};
    }

    bool room(const std::string &path) {
        if (stopped()) return false;
        if (sources.size() < max_import_files) return true;
        problem(path, Msg::select_at_most_256_sources());
        return false;
    }

    // Even absolute records wait for the base decision. The manifest itself
    // is pinned before showing that dialog, including its parent identity.
    void collect(Target input) {
        for (const auto &prior : manifests)
            if (same(*prior.version, *input.version)) { ++overlaps; return; }
        std::string bytes;
        if (auto error = read_sheet(input, bytes, manifest_budget); !error.empty())
            return problem(input.path, error);
        manifest_budget -= bytes.size();
        if (bytes.empty() || bytes.back() != '\0') return problem(input.path, Msg::expected_nul_terminated_paths());
        manifests.push_back(input);
        auto root = folder(input.path);
        if (suggested_base.empty()) suggested_base = root;
        for (size_t pos = 0; pos < bytes.size() && room(input.path);) {
            auto end = bytes.find('\0', pos);
            auto name = bytes.substr(pos, end - pos);
            pos = end + 1;
            if (name.empty() || name.size() >= PATH_MAX) problem(input.path, Msg::empty_or_oversized_path());
            else if (!SzpontUI::Utf8::valid(name)) problem(input.path, Msg::invalid_utf_8_in_file());
            else {
                auto &record = sources.emplace_back();
                record.target.path = std::move(name);
                record.relative_base = root;
            }
        }
    }

    // The first pass discovers manifests only in explicitly selected trees.
    // The second pass expands their records, never following another manifest.
    void visit(Target input, unsigned depth, bool record) {
        const auto &path = input.path;
        if (stopped()) return;
        if (!SzpontUI::Utf8::valid(path)) return problem(Msg::invalid_utf_8_in_file(), Msg::expected_a_local_filename());
        if (path.empty() || path.front() != '/' || path.find('\0') != path.npos)
            return problem(path, Msg::expected_a_local_filename());
        if (path.size() >= PATH_MAX) return problem(path, Msg::empty_or_oversized_path());
        struct stat st{};
        if (lstat(path.c_str(), &st)) return problem(path, errno == ELOOP ? Msg::import_link() : failure(errno));
        if (S_ISLNK(st.st_mode)) return problem(path, Msg::import_link());
        if (!S_ISDIR(st.st_mode)) {
            bool manifest = import_suffix(path, ".files0");
            if (depth && !worksheet_name(path) && (!manifest || record)) return;
            if (manifest && record) return problem(path, Msg::nested_collections_are_not_supported());
            if (!S_ISREG(st.st_mode)) return problem(path, Msg::expected_a_local_filename());
            if (auto error = pin(input); !error.empty()) return problem(path, error);
            if (manifest) return collect(std::move(input));
            add_file(std::move(input));
            return;
        }
        if (depth > 16) return problem(path, Msg::import_depth());
        file_version_t version{};
        if (!local_import_path(path)) return problem(path, Msg::import_link());
        if (szpont_lversion(path.c_str(), &version)) return problem(path, failure(errno));
        if (input.version && !current(input)) return problem(path, failure(EAGAIN));
        for (const auto &dir : directories)
            if (dir.scanned && same(dir.version, version)) { ++overlaps; return; }
        if (directories.size() >= 512) return problem(path, Msg::folder_search_incomplete());
        auto dir = opendir(path.c_str());
        if (!dir) return problem(path, failure(errno));
        file_version_t opened{};
        if (fversion(dirfd(dir), &opened) || !same(opened, version) || opened.changes != version.changes) {
            closedir(dir);
            return problem(path, failure(EAGAIN));
        }
        std::vector<std::string> names;
        std::string error;
        while (!stopped()) {
            errno = 0;
            auto entry = readdir(dir);
            if (!entry) {
                if (errno) error = failure(errno);
                break;
            }
            std::string name = entry->d_name;
            if (name == "." || name == "..") continue;
            if (!scan_budget) { error = Msg::folder_search_incomplete(); break; }
            --scan_budget;
            if (!name.empty() && name.front() != '.') names.push_back(std::move(name));
        }
        closedir(dir);
        if (stopped()) return;
        if (!error.empty()) return problem(path, error);
        std::sort(names.begin(), names.end());
        directories.push_back({path, version, true, names});
        size_t before = sources.size(), skipped = overlaps;
        for (const auto &name : names) {
            if (stopped()) break;
            visit({(path == "/" ? path : path + "/") + name, {}, {}}, depth + 1, record);
        }
        if (!depth && !stopped() && before == sources.size() && skipped == overlaps)
            problem(path, polish() ? "Brak arkuszy w folderze." : "No worksheets in folder.");
    }

    void add_file(Target file) {
        for (const auto &source : sources)
            if (source.target.version && same(*source.target.version, *file.version)) { ++overlaps; return; }
        if (room(file.path)) sources.emplace_back().target = std::move(file);
    }

    std::string prepare(const std::vector<Target> &inputs) {
        if (inputs.empty() || inputs.size() > max_import_files) return Msg::choose_1_to_256_files();
        roots = inputs;
        for (const auto &input : roots) {
            if (stopped()) break;
            visit(input, 0, false);
        }
        return {};
    }

    template<class Worksheet>
    std::string load(std::optional<Directory> base = {}, const SheetImport *previous = nullptr) {
        if (base) {
            struct stat st{};
            if (!local_import_path(base->path) || lstat(base->path.c_str(), &st) || !S_ISDIR(st.st_mode))
                return failure(EAGAIN);
            base->scanned = false;
            directories.push_back(*base);
        }
        if (!current_project()) return failure(EAGAIN);
        std::vector<ImportSource> pending;
        pending.swap(sources);
        full = false;
        for (auto &item : pending) {
            if (stopped()) break;
            if (item.relative_base.empty()) {
                if (item.errors.count) problem(item.target.path, item.errors.first);
                else add_file(std::move(item.target));
                continue;
            }
            const auto &root = base ? base->path : item.relative_base;
            std::string path;
            auto error = project_path(root, item.target.path, path);
            if (!error.empty()) problem(item.target.path, error);
            else visit({std::move(path), {}, {}}, 0, true);
        }
        size_t remaining = max_transfer_bytes;
        for (auto &source : sources) {
            if (cancelled && cancelled->load()) return {};
            if (previous) {
                for (const auto &old : previous->sources) {
                    if (old.target.path != source.target.path) continue;
                    source.included = old.included;
                    if (!old.errors.count && old.target.version && source.target.version &&
                        same(old.target.parent, source.target.parent) &&
                        same(*old.target.version, *source.target.version) &&
                        old.target.version->changes == source.target.version->changes && old.input_bytes <= remaining)
                        source = old;
                    break;
                }
            }
            if (source.errors.count) continue;
            std::string limit;
            if (!source.input_bytes) limit = load_one<Worksheet>(source, remaining);
            if (limit.empty()) limit = check_limits();
            if (!limit.empty()) {
                source.rows.clear();
                source.input_bytes = 0;
                source.encoding.reset();
                source.branch = true;
                source.errors = {1, limit};
            }
            remaining -= source.input_bytes;
        }
        return current_project() ? check_limits() : failure(EAGAIN);
    }

    template<class Worksheet>
    static std::string load_one(ImportSource &source, size_t remaining) {
        auto &file = source.target;
        struct stat st{};
        if (!available(source) || lstat(file.path.c_str(), &st)) {
            source.errors = {1, failure(EAGAIN)};
            return {};
        }
        if (st.st_size < 0 || static_cast<size_t>(st.st_size) > remaining)
            return Msg::source_files_exceed_4_mib();
        source.input_bytes = st.st_size;
        bool text = import_suffix(file.path, ".txt") || exchange_document(file.path);
        // A native header takes precedence over a Save As extension.
        std::string bytes, error;
        if (!text || source.input_bytes <= max_bytes) {
            error = read_sheet(file, bytes);
            if (!error.empty()) { source.errors = {1, error}; return {}; }
            if (native_header(bytes)) text = false;
        }
        if (text) {
            source.encoding = TextEncoding::Auto;
            if (import_suffix(file.path, ".csv")) {
                source.csv.emplace();
                error = polish() ? "Wybierz format CSV i kodowanie." : "Choose CSV format and encoding.";
            } else error = source.read_text<Worksheet>(TextEncoding::Auto);
        } else {
            Worksheet sheet;
            size_t corrected = 0;
            error = sheet.parse(bytes, corrected, nullptr, &source.errors);
            if (error.empty()) source.rows = std::move(sheet.records);
        }
        if (!error.empty()) source.errors = {1, error};
        return {};
    }

    template<class Worksheet>
    std::string replacement(size_t index, ImportSource &candidate) const {
        if (import_suffix(candidate.target.path, ".files0")) return Msg::nested_collections_are_not_supported();
        if (auto error = pin(candidate.target); !error.empty()) return error;
        for (size_t i = 0; i < sources.size(); ++i)
            if (i != index && sources[i].target.version && same(*sources[i].target.version, *candidate.target.version))
                return Msg::overlap();
        size_t remaining = max_transfer_bytes;
        for (size_t i = 0; i < sources.size(); ++i)
            if (i != index) remaining -= sources[i].input_bytes;
        return load_one<Worksheet>(candidate, remaining);
    }

    ImportPreview render(const Snapshot &local) const {
        ImportPreview out;
        out.sources = manifests;
        out.unique = unique;
        size_t bytes = local.size;
        // Compare expressions, never rounded results. The first occurrence
        // wins, including rows already present in the destination.
        std::set<std::string> seen;
        for (const auto &row : local.records) seen.insert(row.expression);
        for (const auto &source : sources) {
            if (!source.included) continue;
            out.sources.push_back(source.target);
            out.invalid += source.errors.count;
            for (const auto &row : source.rows) {
                bool duplicate = !seen.insert(row.expression).second;
                out.duplicates.push_back(duplicate);
                if (unique && duplicate) { ++out.skipped; continue; }
                if (source.csv && row.corrected_line) ++out.csv_changes;
                bytes += row.bytes();
                out.rows.push_back({row.expression, row.result});
            }
        }
        out.result_bytes = bytes;
        out.result_rows = local.records.size() + out.rows.size();
        out.overflow = bytes > max_bytes || out.result_rows > max_rows;
        return out;
    }

    // Only project the worker's decisions; never re-read files or deduplicate
    // again when a committed profile changes during review.
    std::vector<SzpontUI::ListEntry> preview_entries() const {
        std::vector<SzpontUI::ListEntry> entries;
        entries.reserve(preview->duplicates.size());
        size_t order = 0, index = 0;
        for (const auto &source : sources) {
            if (!source.included) continue;
            auto name = std::to_string(++order) + " · " + source.target.path.substr(source.target.path.rfind('/') + 1);
            if (source.errors.count) {
                if (source.issues.empty()) entries.push_back({Msg::invalid_sheet() + name, source.errors.first, {}});
                for (const auto &issue : source.issues)
                    entries.push_back({issue.location() + " · " + name, issue.reason(), {}});
            }
            for (const auto &row : source.rows) {
                bool duplicate = preview->duplicates[index++];
                bool skip = preview->unique && duplicate;
                auto label = std::string(skip ? Msg::skip_duplicate() : duplicate ?
                    (polish() ? "Duplikat · " : "Duplicate · ") : "") + "= " + display(row.result);
                if (row.corrected_line) label += Msg::corrected_l() + std::to_string(row.corrected_line);
                label += " · " + name;
                auto detail = display(row.expression);
                if (detail.size() > 256) {
                    detail.resize(SzpontUI::Utf8::previous(detail, 256));
                    detail += "…";
                }
                entries.push_back({std::move(label), std::move(detail), {}});
            }
        }
        return entries;
    }

    std::optional<std::pair<size_t, size_t>> preview_issue(size_t row) const {
        for (size_t i = 0; i < sources.size(); ++i) {
            const auto &source = sources[i];
            if (!source.included) continue;
            if (row < source.issues.size()) return std::make_pair(i, row);
            size_t count = source.rows.size() + (source.errors.count && source.issues.empty() ? 1 : source.issues.size());
            if (row < count) break;
            row -= count;
        }
        return {};
    }
};
} // namespace CalcDocument
