/* Ordered worksheet import for SzpontCalc.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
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
    bool unique = true;
    std::optional<ImportPreview> preview;

    // Bound the working set separately from the final worksheet: several
    // overlapping sheets may fit only after duplicate removal.
    template<class Worksheet>
    std::string load(const std::vector<SzpontUI::FilePicker::OpenFile> &files) {
        size_t input_bytes = 0, bytes = 0, count = 0;
        for (const auto &file : files) {
            Worksheet sheet;
            sheet.target = {file.path, file.parent, file.version};
            size_t corrected = 0;
            RowErrors errors;
            // Blank lines and invalid rows don't contribute to sheet.size.
            // Bound the source batch as well as the recalculated records.
            std::string input;
            auto error = read_sheet(sheet.target, input);
            if (!error.empty()) return error + "\n" + file.path;
            input_bytes += input.size();
            if (input_bytes > 4 * max_bytes) return "Source files exceed 4 MiB. Choose fewer sheets.";
            error = sheet.parse(input, corrected, nullptr, &errors);
            if (!error.empty()) return error + "\n" + file.path;
            bytes += sheet.size;
            count += sheet.records.size() + errors.count;
            if (bytes > 4 * max_bytes || count > 4 * max_rows)
                return "Import exceeds 4 MiB or 16384 rows. Choose fewer sheets.";
            sources.push_back({std::move(sheet.target), std::move(sheet.records), std::move(errors)});
        }
        return {};
    }

    ImportPreview render(const Snapshot &local) const {
        ImportPreview out;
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
