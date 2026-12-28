#pragma once

#include "DocumentSetImport.hpp"

namespace SzponTerm::DocumentQueue {

using Draft = DocumentSetImport;
using Result = Draft::Result;
enum class State { Waiting, Starting, Confirmed, Failed, Review, Ambiguous };
constexpr size_t limit = (3 * PATH_MAX + 256) * Draft::record_limit + 4 * PATH_MAX;

inline State state(const Draft::Row &row) {
    if (row.ambiguous) return State::Ambiguous;
    if (row.result == Result::Starting) return State::Starting;
    if (row.result == Result::Opened) return State::Confirmed;
    if (row.result == Result::Conflict) return State::Review;
    if (row.result == Result::Failed && row.error != "Interrupted") return State::Failed;
    return State::Waiting;
}

// Save only approved records, never document contents or executable arguments.
inline std::string encode(const Draft &d) {
    std::string bytes = "SZDQ1";
    auto put = [&](uint64_t value) {
        for (unsigned i = 0; i < 8; ++i) bytes.push_back(char(value >> (8*i)));
    };
    auto text = [&](const std::string &s) { put(s.size()); bytes += s; };
    auto token = [&](const file_version_t &v) {
        put(v.filesystem); put(v.inode); put(v.generation); put(v.changes);
    };
    put(geteuid());
    put(d.positioned | (d.rooted << 1) | (d.editor << 2) | (d.versioned_input << 3));
    text(d.list); token(d.version); token(d.list_parent);
    text(d.base_source); text(d.base.path); token(d.base.identity);
    put(std::count_if(d.rows.begin(), d.rows.end(), [](auto &r) { return r.queued; }));
    for (auto &r : d.rows) if (r.queued) {
        put(uint64_t(state(r))); put(r.in_editor | (r.bom << 1));
        text(r.source); text(r.path); token(r.version); token(r.parent);
        text(r.hint); text(r.encoding); put(r.line); put(r.column); put(r.nano_column);
    }
    return bytes;
}

inline bool decode(std::string_view bytes, Draft &d) {
    if (bytes.substr(0, 5) != "SZDQ1" || bytes.size() > limit) return false;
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
    auto token = [&](file_version_t &v) {
        v.filesystem = get(); v.inode = get(); v.generation = get(); v.changes = get();
        return valid && v.filesystem && v.generation;
    };
    if (get() != geteuid()) return false;
    auto flags = get();
    d.positioned = flags & 1; d.rooted = flags & 2; d.editor = flags & 4; d.versioned_input = flags & 8;
    if (flags > 15 || (d.versioned_input && !d.positioned) || !path(d.list) || !token(d.version) ||
        !token(d.list_parent) || !path(d.base_source) || !path(d.base.path) || !token(d.base.identity)) return false;
    d.list_directory = d.list.substr(0, std::max<size_t>(1, d.list.rfind('/')));
    auto count = get();
    if (!count || count > Draft::record_limit) return false;
    while (count--) {
        auto &r = d.rows.emplace_back();
        auto status = get(), route = get();
        if (status > uint64_t(State::Ambiguous) || route > 3 || !path(r.source) || !path(r.path) ||
            !token(r.version) || !token(r.parent) || !text(r.hint, 32) || !text(r.encoding, 32) ||
            !SzpontDesktop::DocumentLaunch::position_encoding(r.encoding) ||
            (!r.hint.empty() && r.hint != r.encoding)) return false;
        r.directory = r.path.substr(0, std::max<size_t>(1, r.path.rfind('/')));
        r.line = get(); r.column = get(); r.nano_column = get();
        if (d.positioned) {
            if (r.line <= 0 || r.column <= 0 || !r.nano_column) return false;
            r.position = "+" + std::to_string(r.line) + "," + std::to_string(r.column);
        } else if (r.line || r.column) return false;
        r.in_editor = route & 1; r.bom = route & 2; r.queued = true;
        switch (State(status)) {
        case State::Confirmed: r.result = Result::Opened; break;
        case State::Starting: case State::Ambiguous: r.unconfirmed(); break;
        case State::Review: r.conflict("Review required"); break;
        case State::Failed: r.result = Result::Failed; break;
        case State::Waiting: r.result = Result::Resolved; break;
        }
    }
    d.report = d.recovering = true;
    return valid && bytes.empty();
}

} // namespace SzponTerm::DocumentQueue
