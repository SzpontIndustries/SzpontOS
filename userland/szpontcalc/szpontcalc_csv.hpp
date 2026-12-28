/* CSV exchange for expression/result pairs. */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "szpontcalc_numbers.hpp"

namespace CalcDocument {

struct CsvFormat {
    char column = polish_numbers() ? ';' : ',';
    char point = column == ';' ? ',' : '.';

    void cycle() {
        if (column == ',') point = point == '.' ? ',' : '.';
        column = column == ',' ? ';' : ',';
    }

    std::string description() const {
        return std::string(polish() ? "CSV · kolumny: " : "CSV · columns: ") + column +
               (polish() ? " · liczby: 1" : " · numbers: 1") + point + "25";
    }
};

inline void append_field(std::string &out, const std::string &field, char separator = '\t') {
    if (field.find(separator) == field.npos && field.find_first_of("\r\n\"") == field.npos) {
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

inline void append_csv(std::string &out, const Record &row, CsvFormat format) {
    append_field(out, display(row.expression, format.point), format.column);
    out += format.column;
    append_field(out, display(row.result, format.point), format.column);
}

struct CsvPosition {
    size_t line = 1, column = 1;
    CsvPosition offset(std::string_view field, size_t bytes) const {
        auto pos = *this;
        for (size_t i = 0; i < bytes && i < field.size(); ++i) {
            if (field[i] == '\r' || field[i] == '\n') {
                if (!i || field[i] != '\n' || field[i-1] != '\r') ++pos.line;
                pos.column = 1;
            } else if ((field[i] & 0xc0) != 0x80) pos.column += field[i] == '"' ? 2 : 1;
        }
        return pos;
    }
};

struct CsvIssue {
    CsvPosition at;
    size_t first{}, last{};
    Msg::Message reason;
    std::string location() const {
        auto text = Msg::line() + std::to_string(at.line) + ":" + std::to_string(at.column);
        if (first != last) text += (polish() ? " · rekord " : " · record ") + std::to_string(first) + "–" + std::to_string(last);
        return text;
    }
};

// Consume decoded chunks without splitting physical lines. Keep only the
// current record; a quote or CRLF can straddle two chunks.
class CsvReader {
    enum class State { Start, Plain, Quoted, Closing } state_ = State::Start;
    size_t first_ = 1, count_ = 0, column_ = 0;
    CsvPosition next_, start_[2], opening_;
    CsvIssue issue_;
    bool cr_ = false;
    Record fields_;
    char separator_;

    void reject(CsvPosition at, Msg::Message reason) {
        if (issue_.reason.empty()) issue_ = {at, first_, at.line, reason};
    }

    template<class Emit>
    std::string finish(Emit &emit) {
        if (!column_ && separator_ != '\t') reject(next_, {"Expected expression and result. Check separator.",
                                                           "Oczekiwano wyrażenia i wyniku. Sprawdź separator."});
        bool blank = separator_ == '\t' && issue_.reason.empty() && state_ != State::Closing &&
                     fields_.expression.find_first_not_of(' ') == std::string::npos && fields_.result.empty();
        if (!blank) {
            if (++count_ > max_rows) return Msg::too_many_nonblank_lines_for();
            issue_.first = first_;
            issue_.last = next_.line;
            emit(issue_, std::move(fields_), start_[0], start_[1], column_ != 0);
        }
        issue_ = {};
        fields_ = {};
        column_ = 0;
        state_ = State::Start;
        return {};
    }

public:
    explicit CsvReader(char separator) : separator_(separator) {}

    template<class Emit>
    std::string feed(std::string_view chunk, bool final, Emit &emit) {
        for (char c : chunk) {
            bool paired = cr_ && c == '\n';
            cr_ = c == '\r';
            bool newline = cr_ || c == '\n';
            if (paired && state_ != State::Quoted) continue;
            auto at = next_;
            if (newline && !paired) {
                if (state_ != State::Quoted) {
                    if (auto error = finish(emit); !error.empty()) return error;
                    first_ = next_.line + 1;
                    start_[0] = {first_, 1};
                }
                next_ = {next_.line + 1, 1};
                if (state_ != State::Quoted) continue;
            } else if (!paired && (c & 0xc0) != 0x80) ++next_.column;
            if (state_ == State::Quoted) {
                if (c == '"') { state_ = State::Closing; continue; }
            } else if (c == separator_) {
                if (++column_ > 1) reject(at, {"Extra columns. Check separator and quoting.",
                                               "Za dużo kolumn. Sprawdź separator i cytowanie."});
                else start_[1] = next_;
                state_ = State::Start;
                continue;
            } else if (c == '"') {
                if (state_ == State::Plain) { reject(at, Msg::invalid_quoted_field); continue; }
                bool escaped = state_ == State::Closing;
                state_ = State::Quoted;
                if (!escaped) {
                    opening_ = at;
                    if (column_ < 2) start_[column_] = next_;
                    continue;
                }
            } else {
                if (state_ == State::Closing) reject(at, Msg::invalid_quoted_field);
                state_ = State::Plain;
            }
            if (fields_.bytes() >= max_bytes) reject(at, Msg::worksheet_limit);
            if (!issue_.reason.empty()) continue;
            (column_ ? fields_.result : fields_.expression) += c;
        }
        if (!final) return {};
        if (state_ == State::Quoted) reject(opening_, Msg::invalid_quoted_field);
        if (column_ || state_ != State::Start) return finish(emit);
        return count_ ? "" : Msg::no_nonblank_lines_to_preview();
    }
};
} // namespace CalcDocument
