/* Ordered worksheet import for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_io.hpp"
#include <algorithm>
#include <dirent.h>
#include <set>

namespace CalcDocument {

struct RowErrors {
    size_t count{};
    std::string first;
};

struct ImportSource {
    Target target;
    std::string relative_base;
    std::vector<Record> rows;
    RowErrors errors;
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
        auto error = Worksheet::preview_file(data);
        if (!error.empty()) return error;
        encoding = data.encoding;
        rows.clear();
        errors = {};
        for (size_t i = 0; i < data.rows.size(); ++i) {
            if (!data.rows[i].result.empty()) rows.push_back(std::move(data.rows[i]));
            else if (!errors.count++) errors.first = data.entry(i).title;
        }
        return {};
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
    struct Directory { std::string path; file_version_t version; bool scanned = true; };
    std::vector<Directory> directories;
    std::string suggested_base;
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
            file_version_t now{};
            if (!local_import_path(dir.path) || szpont_lversion(dir.path.c_str(), &now) ||
                !same(now, dir.version) || (dir.scanned && now.changes != dir.version.changes)) return false;
        }
        for (const auto &manifest : manifests)
            if (!local_import_path(manifest.path) || !current(manifest)) return false;
        return true;
    }

    static bool available(const ImportSource &source) {
        return local_import_path(source.target.path) && current(source.target);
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
        if (disk.error || (file.version && !disk.matches(file))) return Msg::file_unavailable_or_changed_select();
        file.parent = disk.parent;
        file.version = disk.file;
        return {};
    }

    // Keep each occurrence as a separate choice. Relative records are pinned
    // only after the user has approved their base, never against the cwd.
    std::string collect(Target input) {
        if (sources.size() >= max_import_files) return Msg::select_at_most_256_sources();
        auto error = pin(input);
        if (!error.empty() || !import_suffix(input.path, ".files0")) {
            auto &source = sources.emplace_back();
            source.target = std::move(input);
            if (!error.empty()) {
                source.target.version.reset();
                source.errors = {1, error};
            }
            return {};
        }
        std::string bytes;
        if (auto problem = read_sheet(input, bytes, manifest_budget); !problem.empty()) return problem + "\n" + input.path;
        manifest_budget -= bytes.size();
        if (bytes.empty() || bytes.back() != '\0') return Msg::expected_nul_terminated_paths() + input.path;
        for (size_t pos = 0; pos < bytes.size();) {
            if (sources.size() >= max_import_files) return Msg::select_at_most_256_sources();
            auto end = bytes.find('\0', pos);
            if (end == pos || end - pos >= PATH_MAX) return Msg::empty_or_oversized_path() + input.path;
            auto name = bytes.substr(pos, end - pos);
            pos = end + 1;
            if (!SzpontUI::Utf8::valid(name)) return Msg::invalid_utf_8_in_file() + input.path;
            auto &source = sources.emplace_back();
            auto &path = source.target.path;
            path = std::move(name);
            if (import_suffix(path, ".files0")) source.errors = {1, Msg::nested_collections_are_not_supported()};
            else if (path.front() == '/') {
                if (auto problem = pin(source.target); !problem.empty()) source.errors = {1, problem};
            } else {
                size_t start = 0;
                while (!path.compare(start, 2, "./")) start += 2;
                path.erase(0, start);
                if (path.empty() || path.front() == '/' || path.find("://") != path.npos ||
                    ("/" + path + "/").find("/../") != path.npos) {
                    source.errors = {1, Msg::expected_a_local_filename()};
                    continue;
                }
                source.relative_base = folder(input.path);
                if (suggested_base.empty()) suggested_base = source.relative_base;
            }
        }
        manifests.push_back(std::move(input));
        return {};
    }

    std::string prepare(const std::vector<Target> &inputs) {
        if (inputs.empty() || inputs.size() > max_import_files) return Msg::choose_1_to_256_files();
        size_t scan_budget = 4096;
        for (const auto &input : inputs) {
            struct stat st{};
            if (!SzpontUI::Utf8::valid(input.path)) return Msg::invalid_utf_8_in_file();
            if (!local_import_path(input.path) || lstat(input.path.c_str(), &st) || !S_ISDIR(st.st_mode)) {
                if (auto error = collect(input); !error.empty()) return error;
                continue;
            }
            file_version_t version{};
            if (szpont_lversion(input.path.c_str(), &version) || (input.version && !current(input))) {
                if (sources.size() >= max_import_files) return Msg::select_at_most_256_sources();
                auto &source = sources.emplace_back();
                source.target.path = input.path;
                source.errors = {1, failure(EAGAIN)};
                continue;
            }
            directories.push_back({input.path, version});
            auto dir = opendir(input.path.c_str());
            if (!dir) return failure(errno) + "\n" + input.path;
            std::vector<std::string> names;
            std::string error;
            for (;;) {
                errno = 0;
                auto entry = readdir(dir);
                if (!entry) {
                    if (errno) error = failure(errno);
                    break;
                }
                if (!scan_budget) { error = Msg::folder_search_incomplete(); break; }
                --scan_budget;
                std::string name = entry->d_name;
                if (name.empty() || name.front() == '.') continue;
                if (import_suffix(name, ".txt") || import_suffix(name, ".tsv") || import_suffix(name, ".csv") ||
                    import_suffix(name, ".szcalc") || import_suffix(name, ".calc") || import_suffix(name, ".files0"))
                    names.push_back(std::move(name));
                if (names.size() + sources.size() > max_import_files) { error = Msg::select_at_most_256_sources(); break; }
            }
            closedir(dir);
            if (!error.empty()) return error + "\n" + input.path;
            if (names.empty()) {
                if (sources.size() >= max_import_files) return Msg::select_at_most_256_sources();
                auto &source = sources.emplace_back();
                source.target.path = input.path;
                source.errors = {1, polish() ? "Brak arkuszy w folderze." : "No worksheets in folder."};
            }
            std::sort(names.begin(), names.end());
            for (const auto &name : names) {
                auto path = input.path == "/" ? "/" + name : input.path + "/" + name;
                if (auto problem = collect({path, {}, {}}); !problem.empty()) return problem;
            }
        }
        return {};
    }

    template<class Worksheet>
    std::string load(std::optional<Directory> base = {}) {
        if (base) {
            struct stat st{};
            if (!local_import_path(base->path) || lstat(base->path.c_str(), &st) || !S_ISDIR(st.st_mode))
                return failure(EAGAIN);
            // A lookup root is not a directory listing. Adding a repaired
            // worksheet there must not invalidate unrelated pinned records.
            base->scanned = false;
            directories.push_back(*base);
        }
        if (!current_project()) return failure(EAGAIN);
        for (auto &source : sources) {
            if (source.relative_base.empty()) continue;
            const auto &root = base ? base->path : source.relative_base;
            source.target.path = (root == "/" ? root : root + "/") + source.target.path;
            if (auto problem = pin(source.target); !problem.empty()) source.errors = {1, problem};
        }
        size_t remaining = max_transfer_bytes;
        for (auto &source : sources) {
            if (source.errors.count) continue;
            if (auto limit = load_one<Worksheet>(source, remaining); !limit.empty()) return limit;
            remaining -= source.input_bytes;
            if (auto limit = check_limits(); !limit.empty()) return limit;
        }
        return current_project() ? check_limits() : failure(EAGAIN);
    }

    // Only a batch budget violation aborts loading. Keep per-file failures
    // in order, including files that disappeared after the base dialog.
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
        bool text = import_suffix(file.path, ".txt") || import_suffix(file.path, ".tsv") || import_suffix(file.path, ".csv");
        // A native header takes precedence over a Save As extension.
        std::string bytes, error;
        if (!text || source.input_bytes <= max_bytes) {
            error = read_sheet(file, bytes);
            if (!error.empty()) { source.errors = {1, error}; return {}; }
            size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
            if (!bytes.compare(start, bytes.find_first_of("\r\n", start) - start, header)) text = false;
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
                entries.push_back({Msg::invalid_sheet() + name, source.errors.first, {}});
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
};
} // namespace CalcDocument
