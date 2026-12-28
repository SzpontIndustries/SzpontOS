#pragma once

// SZGREP1 fields borrow storage from the bounded, immutable input. Only M
// records acquire operand indices; C records stay in source order for review.
struct GrepMatchReport {
    using View = std::string_view;
    struct Record {
        View path, encoding, match, text;
        Position position;
        size_t start{}, end{};
        size_t before{}, first{}, last{}, after{};
        bool fresh{};

        bool context() const { return !position.column; }
        const LegacyText::CodePage *page() const {
            if (encoding == "Windows-1250") return &LegacyText::windows1250;
            if (encoding == "ISO-8859-2") return &LegacyText::iso88592;
            return nullptr;
        }

        bool valid_text(View value, size_t *length = nullptr) const {
            if (!SzpontUI::Utf8::valid(value) || value.find_first_of("\r\n") != View::npos) return false;
            auto legacy = page();
            size_t count = 0;
            for (size_t i = 0; i < value.size(); ++count) {
                unsigned cp = SzpontUI::StringUtils::decode_utf8(value, i);
                if (legacy && !legacy->encode(cp)) return false;
            }
            if (length) *length = count;
            return true;
        }
    };

    static bool matches(const Record &r) {
        size_t byte = 0;
        Szponter::EditorColumn columns;
        for (size_t scalar = 0; scalar < r.start; ++scalar) {
            if (byte == r.text.size()) return false;
            columns.push(SzpontUI::StringUtils::decode_utf8(r.text, byte));
        }
        if (r.text.substr(byte, r.match.size()) != r.match) return false;
        size_t column = byte == r.text.size() ? columns.end_column() :
            columns.push(SzpontUI::StringUtils::decode_utf8(r.text, byte));
        return column == r.position.column;
    }

    std::string bytes;
    std::vector<Record> records;
    std::vector<size_t> hits;
    size_t record_number{}; // Zero for stream/header errors before the first record.
    bool with_lines{};

    bool read_report(int fd, size_t limit, size_t max_records) {
        char block[8192];
        for (;;) {
            ssize_t n = read(fd, block, sizeof(block));
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 || size_t(n) > limit - bytes.size()) return false;
            if (!n) break;
            bytes.append(block, n);
        }
        View input(bytes), tag;
        auto field = [&](View &out) {
            size_t end = input.find('\0');
            if (end == View::npos) return false;
            out = input.substr(0, end);
            input.remove_prefix(end + 1);
            return true;
        };
        auto number = [&](size_t &value) {
            View s;
            if (!field(s)) return false;
            if (s == "0") { value = 0; return true; }
            return !s.empty() && s.front() != '0' && Position::number(s, value);
        };
        if (!field(tag) || tag != "SZGREP1") return false;
        for (;;) {
            record_number = records.size() + 1;
            if (!field(tag)) return false;
            if (tag == "COMPLETE") {
                size_t m{}, c{};
                return number(m) && number(c) && input.empty() && m == hits.size() &&
                       c == records.size() - m && link_context();
            }
            if ((tag != "M" && tag != "C") || records.size() == max_records) return false;
            auto &r = records.emplace_back();
            if (!field(r.path) || r.path.empty() || r.path.front() != '/' || r.path.back() == '/' ||
                r.path.size() >= PATH_MAX || !number(r.position.line) || !r.position.line) return false;
            if (tag == "M" && (!number(r.position.column) || !r.position.column || !number(r.start) ||
                !number(r.end) || r.end < r.start || (r.position.column - 1 + 3) / 4 > r.start)) return false;
            if (!field(r.encoding) || !DocumentLaunch::position_encoding(r.encoding)) return false;
            r.position.encoding = r.encoding;
            size_t length{};
            if (!r.context() && (!field(r.match) || !r.valid_text(r.match, &length) || length != r.end - r.start))
                return false;
            if (!field(r.text) || !r.valid_text(r.text)) return false;
            if (r.context()) continue;
            if (!r.text.empty()) {
                if (!matches(r)) return false;
                with_lines = true;
            }
            hits.push_back(records.size() - 1);
        }
    }

    // A run of context can bridge two matching lines. Attach it to both,
    // but never across a gap, a new input operand or an encoding change.
    bool link_context() {
        size_t covered = 0;
        for (size_t i = 0; i < records.size();) {
            auto &r = records[i];
            if (r.context()) { ++i; continue; }
            size_t end = i + 1;
            while (end < records.size() && !records[end].context() && records[end].path == r.path &&
                   records[end].encoding == r.encoding && records[end].position.line == r.position.line) ++end;
            size_t left = i, right = end;
            auto adjacent = [&](size_t j) {
                return records[j].path == records[j + 1].path && records[j].encoding == records[j + 1].encoding &&
                       records[j].position.line + 1 == records[j + 1].position.line;
            };
            while (left && records[left - 1].context() && adjacent(left - 1)) --left;
            while (right < records.size() && records[right].context() && adjacent(right - 1)) ++right;
            if (left > covered) { record_number = covered + 1; return false; }
            covered = right;
            size_t first = i;
            for (; i < end; ++i) {
                auto &hit = records[i];
                if (with_lines && hit.text.empty() && hit.end) { record_number = i + 1; return false; }
                hit.before = left;
                hit.first = first;
                hit.last = end;
                hit.after = right;
            }
        }
        record_number = covered + 1;
        return covered == records.size();
    }
};
