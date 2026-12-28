/* Selective calculation exchange. Worksheet records always use UTF-8.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "szpontcalc_portable.hpp"
#include "szpontcalc_csv.hpp"
#include "LegacyText.hpp"
#include "XdgApp.hpp"
#include <SzpontUI/Core/String.hpp>

namespace CalcDocument {

struct TextTransfer {
    Target source{}; // empty for export
    TextEncoding encoding{TextEncoding::Auto};
    bool utf8_bom{};
    std::optional<CsvFormat> csv;
    char tsv_point{}; // zero keeps automatic decimal recognition
    size_t invalid{}, mismatches{};
    std::vector<Record> rows; // empty result denotes an unselectable diagnostic
    struct Note { size_t line; Msg::Message error; std::string saved; bool pasted; };
    std::vector<Note> notes;

    const char *format_name() const { return utf8_bom ? "UTF-8 + BOM" : encoding_name(encoding); }

    void add(size_t line, Record row, Msg::Message error = {}, std::string saved = {}, bool pasted = false) {
        if (row.result.empty()) ++invalid;
        else if (pasted || (row.corrected_line && !source.path.empty())) ++mismatches;
        if (saved.size() > 48) saved = saved.substr(0, 48) + "…";
        notes.push_back({line, std::move(error), std::move(saved), pasted});
        rows.push_back(std::move(row));
    }

    SzpontUI::ListEntry entry(size_t index) const {
        const auto &row = rows[index];
        const auto &[line, problem, saved, pasted] = notes[index];
        std::string error = problem();
        if (pasted) error = Msg::mismatch_calculated() + display(row.result) + Msg::pasted() + saved;
        else if (row.corrected_line && !source.path.empty())
            error = Msg::calculated() + display(row.result) + Msg::file() +
                    (saved.empty() ? (polish() ? "(puste)" : "(empty)") : display(saved));
        auto label = error.empty() ? std::to_string(line) + " · = " + display(row.result) :
                                     Msg::line() + std::to_string(line) + ": " + error;
        auto detail = row.result.empty() ? row.expression : display(row.expression);
        if (csv && source.path.empty()) {
            detail.clear();
            append_csv(detail, row, *csv);
        }
        if (detail.size() > 256) {
            detail.resize(SzpontUI::Utf8::previous(detail, 256));
            detail += "…";
        }
        return {std::move(label), std::move(detail), {}};
    }

    std::vector<SzpontUI::ListEntry> entries() const {
        std::vector<SzpontUI::ListEntry> out;
        out.reserve(rows.size());
        for (size_t i = 0; i < rows.size(); ++i) out.push_back(entry(i));
        return out;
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
    const bool automatic = encoding == E::Auto && bom == E::Auto;
    if (encoding == E::Auto) encoding = bom == E::Auto ? E::Utf8 : bom;
    if (bom != E::Auto && bom != encoding)
        return std::string(Msg::file_bom_indicates()) + encoding_name(bom) + Msg::choose_that_encoding();

    constexpr size_t limit = 2 * max_bytes; // Includes TSV quote escaping.
    const auto too_large = Msg::decoded_text_exceeds_2_mib();
    auto invalid = [&](std::string_view prefix, const char *reason) {
        size_t line = 1;
        for (size_t i = 0; i < prefix.size(); ++i)
            if (prefix[i] == '\r' || (prefix[i] == '\n' && (!i || prefix[i - 1] != '\r'))) ++line;
        auto error = Msg::line() + std::to_string(line) + " · " + encoding_name(encoding) + ": " + reason;
        if (automatic) error += Msg::choose_the_source_encoding_explicitly();
        return error;
    };
    if (encoding == E::Utf8) {
        if (bom == E::Utf8) bytes.erase(0, 3);
        if (bytes.size() > limit) return too_large;
        std::string_view view(bytes);
        if (!SzpontUI::Utf8::valid(view)) {
            size_t start = 0;
            while (start < view.size()) {
                auto end = view.find_first_of("\r\n", start);
                if (!SzpontUI::Utf8::valid(view.substr(start, end - start)) || end == view.npos) break;
                start = end + 1;
            }
            return invalid(view.substr(0, start), Msg::invalid_sequence_or_nul_byte());
        }
        for (size_t i = 0; i < bytes.size();) {
            auto start = i;
            if (!Wide::text_scalar(SzpontUI::StringUtils::decode_utf8(bytes, i)))
                return invalid(view.substr(0, start), Msg::invalid_text_character());
        }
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
            if (!c) return invalid(text, Msg::undefined_byte_or_control_character());
            if (!emit(c)) return too_large;
        }
    } else if (encoding == E::Utf16LE || encoding == E::Utf16BE) {
        if (bom == E::Auto) bytes.insert(0, encoding == E::Utf16LE ? "\xff\xfe" : "\xfe\xff");
        if (!Wide::read_text(bytes, bytes.size(), emit)) {
            if (text.size() > limit) return too_large;
            return invalid(text, Msg::incomplete_code_unit_invalid_surrogate());
        }
    } else return Msg::choose_a_source_encoding();
    bytes.swap(text);
    return {};
}

inline std::string encode_transfer(const std::string &text, TextEncoding encoding, std::string &bytes,
                                   bool utf8_bom = false) {
    using E = TextEncoding;
    if (!SzpontUI::Utf8::valid(text)) return Msg::invalid_utf_8_in_worksheet();
    const auto page = code_page(encoding);
    const bool little = encoding == E::Utf16LE;
    const bool wide = little || encoding == E::Utf16BE;
    if (!page && !wide && encoding != E::Utf8) return Msg::choose_an_export_encoding();
    std::string out;
    auto unit = [&](unsigned u) {
        out += static_cast<char>(little ? u : u >> 8);
        out += static_cast<char>(little ? u >> 8 : u);
    };
    if (wide) unit(0xfeff);
    if (encoding == E::Utf8 && utf8_bom) out += "\xef\xbb\xbf";
    size_t line = 1;
    for (size_t i = 0; i < text.size();) {
        size_t start = i;
        unsigned c = SzpontUI::StringUtils::decode_utf8(text, i);
        if (!SzpontDesktop::Utf16::text_scalar(c))
            return Msg::export_line() + std::to_string(line) + Msg::invalid_worksheet_character();
        if (c == '\n') ++line;
        if (page) {
            auto byte = page->encode(c);
            if (!byte) return Msg::export_line() + std::to_string(line) + Msg::cannot_encode() +
                text.substr(start, i - start) + Msg::in_label() + encoding_name(encoding) + Msg::choose_utf_8_or_utf();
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

inline std::string encode_text(const std::vector<Record> &rows, bool tsv) {
    std::string bytes;
    const char point = polish_numbers() ? ',' : '.';
    for (const auto &row : rows) {
        if (tsv) {
            append_field(bytes, display(row.expression, point));
            bytes += '\t';
            append_field(bytes, display(row.result, point));
        } else bytes += display(row.expression, point) + " = " + display(row.result, point);
        bytes += '\n';
    }
    return bytes;
}

inline std::string prepare_text(const std::vector<Record> &rows, bool tsv, TextEncoding encoding,
                                bool bom, std::string &bytes, std::optional<CsvFormat> csv = {}) {
    if (rows.empty()) return Msg::select_calculations_first();
    std::string text;
    if (csv) {
        for (const auto &row : rows) {
            append_csv(text, row, *csv);
            text += "\r\n";
        }
        if (text.size() > 2 * max_bytes) return Msg::decoded_text_exceeds_2_mib();
    } else text = encode_text(rows, tsv);
    auto error = encode_transfer(text, encoding, bytes, bom);
    if (!error.empty()) return error;
    if (bytes.size() > max_transfer_bytes) return Msg::export_exceeds_the_import_size();
    return {};
}

template<class Calculate, class Number>
std::string preview_csv(TextTransfer &transfer, std::string_view bytes, Calculate calculate, Number number) {
    const auto format = *transfer.csv;
    CsvReader reader(format.column);
    auto emit = [&](size_t line, Record row) {
        auto reject = [&](Msg::Message message) {
            std::string detail;
            append_csv(detail, row, format);
            for (auto &c : detail) if (c == '\r' || c == '\n') c = ' ';
            transfer.add(line, {std::move(detail), {}}, std::move(message));
        };
        // Native serialization uses one line per row, '=' as delimiter and
        // strips trailing padding. Never silently flatten a quoted field.
        if (row.expression.empty() || row.expression.find_first_of("\r\n=") != row.expression.npos ||
            row.expression.back() == ' ' || row.expression.back() == '\t')
            return reject(Msg::preserve_expression);
        if (!canonicalize_field(row.expression, format.point) || !canonicalize_field(row.result, format.point))
            return reject(Msg::check_decimal);
        auto saved = std::move(row.result);
        row.result.clear();
        auto error = calculate(row.expression, row.result);
        if (!error.empty()) {
            row.result = std::move(saved);
            return reject(std::move(error));
        }
        if (saved != row.result) {
            if (!saved.empty() && number(saved).empty()) {
                row.result = std::move(saved);
                return reject(Msg::invalid_result_field);
            }
            row.corrected_line = line;
        }
        transfer.add(line, std::move(row), {}, std::move(saved));
    };
    do {
        auto chunk = bytes.substr(0, 8192);
        bytes.remove_prefix(chunk.size());
        auto error = reader.feed(chunk, bytes.empty(), emit);
        if (!error.empty()) return error;
    } while (!bytes.empty());
    return {};
}

inline bool native_header(const std::string &bytes) {
    size_t start = bytes.compare(0, 3, "\xef\xbb\xbf") == 0 ? 3 : 0;
    return !bytes.compare(start, bytes.find_first_of("\r\n", start) - start, header);
}

// Quoted TSV expressions may contain tabs and doubled quotes in comments.
template<class Calculate, class Number>
std::string preview_text(TextTransfer &transfer, Calculate calculate, Number number, bool *native = nullptr) {
    std::string bytes;
    auto error = read_sheet(transfer.source, bytes, native ? Portable::limit : max_transfer_bytes);
    if (!error.empty()) return error;
    if (native && (native_header(bytes) || !bytes.compare(0, Portable::magic.size(), Portable::magic))) {
        *native = true;
        return {};
    }
    if (bytes.size() > max_transfer_bytes) return Msg::worksheet_exceeds_size_limit();
    transfer.utf8_bom = !bytes.compare(0, 3, "\xef\xbb\xbf");
    error = decode_transfer(bytes, transfer.encoding);
    if (!error.empty()) return error;
    if (transfer.csv) return preview_csv(transfer, bytes, calculate, number);
    auto &path = transfer.source.path;
    bool tsv = path.size() >= 4 && !strcasecmp(path.c_str() + path.size() - 4, ".tsv");
    size_t start = 0;
    for (size_t line = 1; start < bytes.size(); ++line) {
        auto end = bytes.find_first_of("\r\n", start);
        auto text = bytes.substr(start, end - start);
        start = end == std::string::npos ? bytes.size() : end + 1;
        if (start < bytes.size() && bytes[end] == '\r' && bytes[start] == '\n') ++start;
        if ((line == 1 && text == header) || text.find_first_not_of(" \t") == std::string::npos) continue;
        if (transfer.rows.size() >= max_rows)
            return Msg::line() + std::to_string(line) + ": " + Msg::too_many_nonblank_lines_for();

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
                transfer.add(line, {text, {}}, Msg::invalid_quoted_field);
                continue;
            }
            split = i + 1 == text.size() ? text.npos : i + 1;
        } else expression = text.substr(0, split);
        expression.erase(expression.find_last_not_of(" \t") + 1);
        std::string saved;
        if (split != std::string::npos) {
            saved = text.substr(split + 1);
            const char *padding = tsv ? " " : " \t";
            saved.erase(0, saved.find_first_not_of(padding));
            saved.erase(saved.find_last_not_of(padding) + 1);
            if (tsv && saved.size() >= 2 && saved.front() == '"' && saved.back() == '"')
                saved = saved.substr(1, saved.size() - 2);
        }
        if (tsv && transfer.tsv_point) {
            if (!canonicalize_field(expression, transfer.tsv_point) || !canonicalize_field(saved, transfer.tsv_point)) {
                transfer.add(line, {std::move(text), {}}, Msg::check_decimal);
                continue;
            }
        } else if (!canonicalize(expression) || !canonicalize(saved)) {
            transfer.add(line, {std::move(text), {}}, Msg::expected_digits_after_decimal_separator);
            continue;
        }
        Record row{std::move(expression), {}};
        auto diagnostic = calculate(row.expression, row.result);
        if (!diagnostic.empty()) row = {std::move(text), {}};
        else if (split != std::string::npos && saved != row.result) {
            // Exact exported results need no second floating-point conversion.
            auto normalized = number(saved);
            if (normalized.empty()) {
                transfer.add(line, {std::move(text), {}}, Msg::invalid_result_field);
                continue;
            }
            if (normalized != row.result) {
                row.corrected_line = line;
            }
        }
        transfer.add(line, std::move(row), std::move(diagnostic), std::move(saved));
    }
    return transfer.rows.empty() ? Msg::no_nonblank_lines_to_preview() : "";
}

} // namespace CalcDocument
