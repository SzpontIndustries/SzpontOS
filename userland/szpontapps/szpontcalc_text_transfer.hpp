/* Selective UTF-8 calculation exchange.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"

namespace CalcDocument {

struct TextTransfer {
    Target source{}; // empty for export
    std::vector<Record> rows; // empty result denotes an unselectable diagnostic
    std::vector<SzpontUI::ListEntry> entries;

    void add(size_t line, Record row, std::string error = {}) {
        auto label = std::to_string(line) + " · " + (error.empty() ? "= " + row.result : error);
        auto detail = row.expression;
        if (detail.size() > 256) {
            detail.resize(SzpontUI::Utf8::previous(detail, 256));
            detail += "…";
        }
        entries.push_back({std::move(label), std::move(detail), {}});
        rows.push_back(std::move(row));
    }
};

inline void append_field(std::string &out, const std::string &field) {
    if (field.find_first_of("\t\r\n\"") == std::string::npos) {
        out += field;
        return;
    }
    out += '"';
    for (char c : field) {
        if (c == '"') out += '"';
        out += c;
    }
    out += '"';
}

inline std::string encode_text(const std::vector<Record> &rows, bool tsv) {
    std::string bytes;
    for (const auto &row : rows) {
        if (tsv) {
            append_field(bytes, row.expression);
            bytes += '\t';
            append_field(bytes, row.result);
        } else bytes += row.expression + " = " + row.result;
        bytes += '\n';
    }
    return bytes;
}

// The calculator grammar excludes quotes and line breaks. A quoted TSV
// expression may contain literal tabs; the second column is always numeric.
template<class Calculate, class Number>
std::string preview_text(TextTransfer &transfer, Calculate calculate, Number number) {
    std::string bytes;
    auto error = read_sheet(transfer.source, bytes);
    if (!error.empty()) return error;
    if (bytes.find('\0') != std::string::npos || !SzpontUI::Utf8::valid(bytes))
        return "Choose a UTF-8 text file without NUL characters.";
    auto &path = transfer.source.path;
    bool tsv = path.size() >= 4 && !strcasecmp(path.c_str() + path.size() - 4, ".tsv");
    size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    for (size_t line = 1; start < bytes.size(); ++line) {
        auto end = bytes.find_first_of("\r\n", start);
        auto text = bytes.substr(start, end - start);
        start = end == std::string::npos ? bytes.size() : end + 1;
        if (start < bytes.size() && bytes[end] == '\r' && bytes[start] == '\n') ++start;
        if (text.find_first_not_of(" \t") == std::string::npos) continue;
        if (transfer.rows.size() >= max_rows) return "Too many nonblank lines for preview (4096 maximum).";

        auto split = text.find(tsv ? '\t' : '=');
        if (tsv && text.front() == '"') split = text.rfind('\t');
        auto expression = text.substr(0, split);
        if (tsv && expression.size() >= 2 && expression.front() == '"' && expression.back() == '"')
            expression = expression.substr(1, expression.size() - 2);
        expression.erase(expression.find_last_not_of(" \t") + 1);
        if (split != std::string::npos) {
            auto saved = text.substr(split + 1);
            const char *padding = tsv ? " " : " \t";
            saved.erase(0, saved.find_first_not_of(padding));
            saved.erase(saved.find_last_not_of(padding) + 1);
            if (!number(saved)) {
                transfer.add(line, {text, {}}, "Invalid result field.");
                continue;
            }
        }
        Record row{std::move(expression), {}};
        auto diagnostic = calculate(row.expression, row.result);
        if (!diagnostic.empty()) row.expression = std::move(text);
        transfer.add(line, std::move(row), std::move(diagnostic));
    }
    return transfer.rows.empty() ? "No nonblank lines to preview." : "";
}

} // namespace CalcDocument
