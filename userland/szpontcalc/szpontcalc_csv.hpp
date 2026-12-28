/* CSV exchange for expression/result pairs. */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "szpontcalc_numbers.hpp"

namespace CalcDocument {

struct CsvFormat {
    char column = polish_numbers() ? ';' : ',';
    char point = polish_numbers() ? ',' : '.';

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

// Consume decoded chunks without splitting physical lines. Keep only the
// current record; a quote or CRLF can straddle two chunks.
class CsvReader {
    enum class State { Start, Plain, Quoted, Closing } state_ = State::Start;
    size_t line_ = 1, first_ = 1, count_ = 0, column_ = 0;
    bool cr_ = false;
    Record fields_;
    char separator_;

    std::string problem(const char *message) const {
        return Msg::line() + std::to_string(first_) + ": " + message;
    }

    template<class Emit>
    std::string finish(Emit &emit) {
        if (column_ != 1) return problem(polish() ? "CSV: oczekiwano wyrażenia i wyniku. Sprawdź separator."
                                                 : "CSV: expected expression and result. Check the separator.");
        if (++count_ > max_rows) return problem(Msg::too_many_nonblank_lines_for());
        emit(first_, std::move(fields_));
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
            if (newline && !paired) ++line_;
            if (state_ == State::Quoted) {
                if (c == '"') { state_ = State::Closing; continue; }
            } else if (newline) {
                if (auto error = finish(emit); !error.empty()) return error;
                first_ = line_;
                continue;
            } else if (c == separator_) {
                if (++column_ > 1) return problem(polish() ? "CSV: za dużo kolumn. Sprawdź separator i cytowanie."
                                                         : "CSV: extra columns. Check separator and quoting.");
                state_ = State::Start;
                continue;
            } else if (c == '"') {
                if (state_ == State::Plain) return problem(Msg::invalid_quoted_field());
                bool escaped = state_ == State::Closing;
                state_ = State::Quoted;
                if (!escaped) continue;
            } else {
                if (state_ == State::Closing) return problem(Msg::invalid_quoted_field());
                state_ = State::Plain;
            }
            if (fields_.bytes() >= max_bytes) return problem(Msg::worksheet_limit());
            (column_ ? fields_.result : fields_.expression) += c;
        }
        if (!final) return {};
        if (state_ == State::Quoted) return problem(Msg::invalid_quoted_field());
        if (column_ || state_ != State::Start) return finish(emit);
        return count_ ? "" : Msg::no_nonblank_lines_to_preview();
    }
};
} // namespace CalcDocument
