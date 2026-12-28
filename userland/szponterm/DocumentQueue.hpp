#pragma once

#include "DocumentSetImport.hpp"

namespace SzponTerm::DocumentQueue {

using Draft = DocumentSetImport;
using Result = Draft::Result;
enum class State { Waiting, Starting, Confirmed, Failed, Review, Ambiguous };
constexpr size_t limit = (3 * PATH_MAX + 512) * Draft::record_limit + 4 * PATH_MAX;
using Receipt = Draft::Row::Receipt;

inline State state(const Draft::Row &row) {
    if (row.ambiguous) return State::Ambiguous;
    if (row.result == Result::Starting) return State::Starting;
    if (row.result == Result::Opened) return State::Confirmed;
    if (row.result == Result::Conflict) return State::Review;
    if (row.result == Result::Failed) return State::Failed;
    return State::Waiting;
}

// A review record may have no target, identity or detected encoding yet.
// Never save document contents, preview text or executable arguments.
inline std::string encode(const Draft &d) {
    std::string bytes = "SZDQ2";
    auto put = [&](uint64_t value) {
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(char(value >> (8*i)));
    };
    auto text = [&](const std::string &s) { put(s.size()); bytes += s; };
    auto token = [&](const file_version_t &v) {
        put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
    };
    put(geteuid());
    put(d.positioned | (d.rooted << 1) | (d.editor << 2) | (d.versioned_input << 3) | (d.missing_list << 4));
    text(d.list); token(d.version); token(d.list_parent);
    text(d.base_source); text(d.base.path); token(d.base.identity);
    put(std::count_if(d.rows.begin(), d.rows.end(), [](auto &r) { return r.queued; }));
    for (auto &r : d.rows) if (r.queued) {
        put(uint64_t(state(r))); put(r.in_editor | (r.bom << 1));
        text(r.source); text(r.path); token(r.version); token(r.parent);
        text(r.hint); text(r.encoding); put(r.line); put(r.column); put(r.nano_column);
        put(r.ordinal);
        text(r.error.size() <= 256 && SzpontUI::Utf8::valid(r.error) &&
             std::none_of(r.error.begin(), r.error.end(), [](unsigned char c) { return c < 32 || c == 127; })
             ? r.error : "Launch failed");
        put(r.attempts.size());
        for (auto a : r.attempts) bytes.push_back(char(unsigned(a.receipt) * 2 + a.editor));
    }
    return bytes;
}

inline bool decode(std::string_view bytes, Draft &d) {
    const bool legacy = bytes.substr(0, 5) == "SZDQ1";
    if ((!legacy && bytes.substr(0, 5) != "SZDQ2") || bytes.size() > limit) return false;
    bytes.remove_prefix(5);
    bool valid = true;
    auto get = [&]() -> uint64_t {
        if (bytes.size() < 8) { valid = false; return 0; }
        uint64_t n = 0;
        for (unsigned i = 0; i < 8; ++i) n |= uint64_t(uint8_t(bytes[i])) << (8*i);
        bytes.remove_prefix(8);
        return n;
    };
    auto text = [&](std::string &s, size_t cap) {
        size_t n = get();
        if (!valid || n > cap || n > bytes.size()) return false;
        s = bytes.substr(0, n);
        bytes.remove_prefix(n);
        return SzpontUI::Utf8::valid(s) && std::none_of(s.begin(), s.end(), [](unsigned char c) {
            return c < 32 || c == 127;
        });
    };
    auto path = [&](std::string &s) { return text(s, PATH_MAX-1) && !s.empty() && s.front() == '/'; };
    auto token = [&](file_version_t &v, bool optional = false) {
        v.filesystem = get(); v.inode = get(); v.generation = get(); v.changes = get();
        return valid && ((v.filesystem && v.generation) ||
                         (optional && !v.filesystem && !v.inode && !v.generation && !v.changes));
    };
    if (get() != geteuid()) return false;
    auto flags = get();
    d.positioned = flags & 1; d.rooted = flags & 2; d.editor = flags & 4; d.versioned_input = flags & 8;
    d.missing_list = flags & 16;
    if (flags > (legacy ? 15 : 31) || (d.versioned_input && !d.positioned) || !path(d.list) || !token(d.version) ||
        !token(d.list_parent) || !path(d.base_source) || !path(d.base.path) || !token(d.base.identity)) return false;
    d.list_directory = d.list.substr(0, std::max<size_t>(1, d.list.rfind('/')));
    auto count = get();
    if (!count || count > Draft::record_limit) return false;
    size_t previous = 0;
    while (count--) {
        auto &r = d.rows.emplace_back();
        auto status = get(), route = get();
        const bool review = !legacy && status == uint64_t(State::Review);
        if (status > uint64_t(State::Ambiguous) || route > 3 || !path(r.source) ||
            !text(r.path, PATH_MAX-1) || (r.path.empty() ? !review : r.path.front() != '/') ||
            !token(r.version, review) || !token(r.parent, review) || !text(r.hint, 32) || !text(r.encoding, 32) ||
            (!r.hint.empty() && !SzpontDesktop::DocumentLaunch::position_encoding(r.hint)) ||
            (!(review && r.encoding.empty()) && !SzpontDesktop::DocumentLaunch::position_encoding(r.encoding)) ||
            (!review && !r.hint.empty() && r.hint != r.encoding)) return false;
        if (!r.path.empty()) r.directory = r.path.substr(0, std::max<size_t>(1, r.path.rfind('/')));
        r.line = get(); r.column = get(); r.nano_column = get();
        if (d.positioned) {
            if (r.line <= 0 || r.column <= 0 || (!review && !r.nano_column)) return false;
            r.position = "+" + std::to_string(r.line) + "," + std::to_string(r.column);
        } else if (r.line || r.column) return false;
        r.in_editor = route & 1; r.bom = route & 2; r.queued = true;
        r.ordinal = legacy ? previous + 1 : get();
        if (r.ordinal <= previous || r.ordinal > Draft::record_limit) return false;
        previous = r.ordinal;
        if (!legacy) {
            if (!text(r.error, 256)) return false;
            auto n = get();
            if (n > bytes.size()) return false;
            for (size_t i = 0; i < n; ++i) {
                unsigned char code = bytes[i];
                if (code > 7) return false;
                auto receipt = Receipt(code / 2);
                if (receipt == Receipt::Opened && (i + 1 != n || State(status) != State::Confirmed)) return false;
                if (receipt == Receipt::Pending && (i + 1 != n || State(status) != State::Starting)) return false;
                r.attempts.push_back({bool(code & 1), receipt});
            }
            bytes.remove_prefix(n);
            if (State(status) == State::Starting &&
                (!n || r.attempts.back().receipt != Receipt::Pending || r.attempts.back().editor != r.in_editor))
                return false;
        }
        switch (State(status)) {
        case State::Confirmed: r.result = Result::Opened; break;
        case State::Starting: case State::Ambiguous: r.unconfirmed(); break;
        case State::Review: r.conflict(r.error.empty() ? "Review required" : r.error); break;
        case State::Failed: r.result = Result::Failed; break;
        case State::Waiting: r.result = Result::Resolved; r.error.clear(); break;
        }
    }
    d.report = d.recovering = true;
    return valid && bytes.empty();
}

} // namespace SzponTerm::DocumentQueue
