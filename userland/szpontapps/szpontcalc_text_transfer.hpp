/* Selective calculation exchange. Worksheet records always use UTF-8.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "LegacyText.hpp"
#include "XdgApp.hpp"
#include <SzpontUI/Core/String.hpp>

namespace CalcDocument {

struct TextTransfer {
    Target source{}; // empty for export
    TextEncoding encoding{TextEncoding::Auto};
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

inline const SzpontDesktop::LegacyText::CodePage *code_page(TextEncoding encoding) {
    using namespace SzpontDesktop::LegacyText;
    if (encoding == TextEncoding::Windows1250) return &windows1250;
    if (encoding == TextEncoding::Iso88592) return &iso88592;
    return nullptr;
}

inline std::string decode_transfer(std::string &bytes, TextEncoding &encoding) {
    using E = TextEncoding;
    namespace Wide = SzpontDesktop::Utf16;
    E bom = E::Auto;
    if (!bytes.compare(0, 3, "\xef\xbb\xbf")) bom = E::Utf8;
    else if (Wide::has_bom(bytes)) bom = bytes.front() == '\xff' ? E::Utf16LE : E::Utf16BE;
    if (encoding == E::Auto) encoding = bom == E::Auto ? E::Utf8 : bom;
    if (bom != E::Auto && bom != encoding)
        return std::string("File BOM indicates ") + encoding_name(bom) + ". Choose that encoding.";

    constexpr size_t limit = 2 * max_bytes; // Includes TSV quote escaping.
    constexpr auto too_large = "Decoded text exceeds 2 MiB.";
    auto invalid = std::string("Invalid ") + encoding_name(encoding) + " text. Check the encoding.";
    if (encoding == E::Utf8) {
        if (bom == E::Utf8) bytes.erase(0, 3);
        if (bytes.size() > limit) return too_large;
        if (!SzpontUI::Utf8::valid(bytes)) return invalid;
        for (size_t i = 0; i < bytes.size();)
            if (!Wide::text_scalar(SzpontUI::StringUtils::decode_utf8(bytes, i))) return invalid;
        return {};
    }

    std::string text;
    auto emit = [&](unsigned c) {
        text += SzpontUI::Utf8::encode(c);
        return text.size() <= limit;
    };
    if (auto page = code_page(encoding)) {
        for (unsigned char byte : bytes) {
            auto c = page->decode(byte);
            if (!c) return invalid;
            if (!emit(c)) return too_large;
        }
    } else if (encoding == E::Utf16LE || encoding == E::Utf16BE) {
        if (bom == E::Auto) bytes.insert(0, encoding == E::Utf16LE ? "\xff\xfe" : "\xfe\xff");
        if (!Wide::read_text(bytes, bytes.size(), emit)) return text.size() > limit ? too_large : invalid;
    } else return invalid;
    bytes.swap(text);
    return {};
}

inline std::string encode_transfer(const std::string &text, TextEncoding encoding, std::string &bytes) {
    using E = TextEncoding;
    if (!SzpontUI::Utf8::valid(text)) return "Invalid UTF-8 in worksheet.";
    const auto page = code_page(encoding);
    const bool little = encoding == E::Utf16LE;
    const bool wide = little || encoding == E::Utf16BE;
    if (!page && !wide && encoding != E::Utf8) return "Choose an export encoding.";
    std::string out;
    auto unit = [&](unsigned u) {
        out += static_cast<char>(little ? u : u >> 8);
        out += static_cast<char>(little ? u >> 8 : u);
    };
    if (wide) unit(0xfeff);
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        unsigned c = SzpontUI::StringUtils::decode_utf8(text, i);
        if (!SzpontDesktop::Utf16::text_scalar(c)) return "Invalid worksheet character.";
        if (page) {
            auto byte = page->encode(c);
            if (!byte) return "Cannot encode “" + text.substr(start, i - start) + "” in " + encoding_name(encoding) + ".";
            out += static_cast<char>(byte);
        } else if (!wide) out.append(text, start, i - start);
        else if (c < 0x10000) unit(c);
        else {
            c -= 0x10000;
            unit(0xd800 + (c >> 10));
            unit(0xdc00 + (c & 1023));
        }
    }
    bytes.swap(out);
    return {};
}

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

// Quoted TSV expressions may contain tabs and doubled quotes in comments.
template<class Calculate, class Number>
std::string preview_text(TextTransfer &transfer, Calculate calculate, Number number) {
    std::string bytes;
    auto error = read_sheet(transfer.source, bytes, max_transfer_bytes);
    if (!error.empty()) return error;
    error = decode_transfer(bytes, transfer.encoding);
    if (!error.empty()) return error;
    auto &path = transfer.source.path;
    bool tsv = path.size() >= 4 && !strcasecmp(path.c_str() + path.size() - 4, ".tsv");
    size_t start = 0;
    for (size_t line = 1; start < bytes.size(); ++line) {
        auto end = bytes.find_first_of("\r\n", start);
        auto text = bytes.substr(start, end - start);
        start = end == std::string::npos ? bytes.size() : end + 1;
        if (start < bytes.size() && bytes[end] == '\r' && bytes[start] == '\n') ++start;
        if ((line == 1 && text == header) || text.find_first_not_of(" \t") == std::string::npos) continue;
        if (transfer.rows.size() >= max_rows) return "Too many nonblank lines for preview (4096 maximum).";

        auto split = text.find(tsv ? '\t' : '=');
        std::string expression;
        if (tsv && text.front() == '"') {
            size_t i = 1;
            while (i < text.size()) {
                if (text[i] == '"') {
                    if (i + 1 == text.size() || text[i + 1] != '"') break;
                    ++i;
                }
                expression += text[i++];
            }
            if (i == text.size() || (i + 1 < text.size() && text[i + 1] != '\t')) {
                transfer.add(line, {text, {}}, "Invalid quoted field.");
                continue;
            }
            split = i + 1 == text.size() ? text.npos : i + 1;
        } else expression = text.substr(0, split);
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
