/* Ordered worksheet import for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_io.hpp"
#include <set>

namespace CalcDocument {

struct RowErrors {
    size_t count{};
    std::string first;
};

struct ImportSource {
    Target target;
    std::vector<Record> rows;
    RowErrors errors;
    bool included = true;
    std::optional<TextEncoding> encoding;

    template<class Worksheet>
    std::string read_text(TextEncoding choice) {
        TextTransfer data;
        data.source = target;
        data.encoding = choice;
        auto error = Worksheet::preview_file(data);
        if (!error.empty()) return error;
        encoding = data.encoding;
        rows.clear();
        errors = {};
        for (size_t i = 0; i < data.rows.size(); ++i) {
            if (!data.rows[i].result.empty()) rows.push_back(std::move(data.rows[i]));
            else if (!errors.count++) errors.first = data.entries[i].title;
        }
        return {};
    }
};

struct ImportPreview {
    std::vector<Target> sources;
    std::vector<Record> rows;
    std::vector<SzpontUI::ListEntry> entries;
    size_t skipped{}, invalid{};
    bool overflow{};
    bool ready() const { return !overflow && !invalid && !rows.empty(); }
};

struct SheetImport {
    std::vector<ImportSource> sources;
    std::vector<Target> manifests;
    std::optional<size_t> choosing_encoding;
    bool unique = true;
    std::optional<ImportPreview> preview;

    // Bound the working set separately from the final worksheet: several
    // overlapping sheets may fit only after duplicate removal.
    std::string check_limits() const {
        size_t bytes = 0, count = 0;
        for (const auto &source : sources) {
            for (const auto &row : source.rows) bytes += row.bytes();
            count += source.rows.size() + source.errors.count;
            if (bytes > 4 * max_bytes || count > 4 * max_rows)
                return "Import exceeds 4 MiB or 16384 rows. Choose fewer sheets.";
        }
        return {};
    }

    template<class Worksheet>
    std::string load(const std::vector<Target> &inputs) {
        std::vector<Target> files;
        auto error = expand_import(inputs, files, manifests);
        if (!error.empty()) return error;
        size_t remaining = max_transfer_bytes;
        for (auto &file : files) {
            struct stat st{};
            if (lstat(file.path.c_str(), &st) || !current(file)) return failure(EAGAIN) + "\n" + file.path;
            if (st.st_size < 0 || static_cast<size_t>(st.st_size) > remaining)
                return "Source files exceed 4 MiB. Choose fewer sheets.";
            remaining -= st.st_size;
            auto &source = sources.emplace_back();
            source.target = std::move(file);
            auto &path = source.target.path;
            bool text = import_suffix(path, ".txt") || import_suffix(path, ".tsv");
            // Save As accepts arbitrary extensions. A native header takes
            // precedence, so dropping a worksheet named .txt still offers Open.
            std::string bytes;
            if (!text || static_cast<size_t>(st.st_size) <= max_bytes) {
                error = read_sheet(source.target, bytes);
                if (!error.empty()) return error + "\n" + path;
                size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
                if (!bytes.compare(start, bytes.find_first_of("\r\n", start) - start, header)) text = false;
            }
            if (text) {
                source.encoding = TextEncoding::Auto;
                error = source.read_text<Worksheet>(TextEncoding::Auto);
                if (!error.empty()) source.errors = {1, error};
            } else {
                Worksheet sheet;
                size_t corrected = 0;
                error = sheet.parse(bytes, corrected, nullptr, &source.errors);
                if (!error.empty()) return error + "\n" + path;
                source.rows = std::move(sheet.records);
            }
            if (auto limit = check_limits(); !limit.empty()) return limit;
        }
        return {};
    }

    ImportPreview render(const Snapshot &local) const {
        ImportPreview out;
        out.sources = manifests;
        size_t bytes = local.size;
        // Compare expressions, never rounded results. The first occurrence
        // wins, including rows already present in the destination.
        std::set<std::string> seen;
        if (unique) for (const auto &row : local.records) seen.insert(row.expression);
        for (const auto &source : sources) {
            if (!source.included) continue;
            out.sources.push_back(source.target);
            auto name = source.target.path.substr(source.target.path.rfind('/') + 1);
            if (source.errors.count) {
                out.invalid += source.errors.count;
                out.entries.push_back({"Invalid sheet · " + name, source.errors.first, {}});
            }
            for (const auto &row : source.rows) {
                bool skip = unique && !seen.insert(row.expression).second;
                auto label = std::string(skip ? "Skip duplicate · " : "") + "= " + display(row.result);
                if (row.corrected_line) label += " · corrected L" + std::to_string(row.corrected_line);
                label += " · " + name;
                auto detail = display(row.expression);
                if (detail.size() > 256) {
                    detail.resize(SzpontUI::Utf8::previous(detail, 256));
                    detail += "…";
                }
                out.entries.push_back({std::move(label), std::move(detail), {}});
                if (skip) { ++out.skipped; continue; }
                bytes += row.bytes();
                out.rows.push_back({row.expression, row.result});
            }
        }
        out.overflow = bytes > max_bytes || local.records.size() + out.rows.size() > max_rows;
        return out;
    }
};
} // namespace CalcDocument
