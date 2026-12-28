/* Detached SzpontCalc working copies.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"

namespace CalcDocument::Portable {

// Version 1 wraps a canonical SZCALC06 snapshot (x86-64 little endian).
// The outer checksum covers input, rows and merge data as well as history.
constexpr std::string_view magic = "SZWORK01";
constexpr size_t limit = magic.size() + max_snapshot_bytes + sizeof(size_t);

inline void detach(Snapshot &copy) {
    copy.target = {};
    copy.pending_sync = false;
    copy.history.published(0, false); // no reachable clean point in the new document
    if (copy.review) {
        copy.review->parent = {};
        copy.review->version = {};
    } else copy.base.reset();
}

inline std::string encode(Snapshot copy) {
    detach(copy);
    auto bytes = copy.encode();
    if (bytes.empty()) return {};
    bytes.insert(0, magic);
    auto checksum = HistoryCodec::checksum(bytes);
    bytes.append(reinterpret_cast<const char *>(&checksum), sizeof(checksum));
    return bytes;
}

template<class ValidateRow, class ValidateExpression>
bool decode(const std::string &bytes, Snapshot &out, Merge &plan, ValidateRow valid, ValidateExpression expression) {
    if (bytes.size() > limit || bytes.size() < magic.size() + 8 + sizeof(size_t) ||
        bytes.compare(0, magic.size(), magic) || bytes.compare(magic.size(), 8, "SZCALC06")) return false;
    auto end = bytes.size() - sizeof(size_t);
    size_t checksum;
    std::memcpy(&checksum, bytes.data() + end, sizeof(checksum));
    if (checksum != HistoryCodec::checksum(std::string_view(bytes).substr(0, end))) return false;

    Snapshot next;
    auto payload = bytes.substr(magic.size(), end - magic.size());
    if (!next.decode(payload) || next.history_lost) return false;
    detach(next);
    // Reject injected bindings, sync flags, clean points or noncanonical fields.
    if (next.encode() != payload || !std::all_of(next.records.begin(), next.records.end(), valid) ||
        !HistoryCodec::valid_results(next.history, valid)) return false;
    Merge pending;
    if (next.review) {
        const auto &review = *next.review;
        for (const auto &rows : {&*next.base, &next.review->disk})
            if (!std::all_of(rows->begin(), rows->end(), expression)) return false;
        pending = merge(*next.base, next.expressions(), review.disk);
        size_t matched = 0;
        for (const auto &part : pending) if (part.conflict) {
            auto i = decision_index(review.decisions, part.identity);
            if (i == review.decisions.size()) continue;
            if (review.decisions[i].choice == 'B' && (part.local.empty() || part.disk.empty())) return false;
            ++matched;
        }
        if (matched != review.decisions.size()) return false;
    }
    plan = std::move(pending);
    out = std::move(next);
    return true;
}

inline std::string save(Target dest, const Snapshot &sheet, bool &published) {
    published = false;
    if (dest.version || dest.path == sheet.target.path ||
        (same(dest.parent, sheet.target.parent) && dest.path.substr(dest.path.rfind('/') + 1) ==
                                                  sheet.target.path.substr(sheet.target.path.rfind('/') + 1)))
        return "Choose a new name for the working copy.";
    if (auto home = std::getenv("HOME"); home && *home == '/') {
        file_version_t recovery{};
        auto path = std::string(home) + "/.szpontcalc-recovery";
        if (!szpont_lversion(path.c_str(), &recovery) && same(recovery, dest.parent))
            return "Choose a destination outside the recovery folder.";
    }
    auto bytes = encode(sheet);
    if (bytes.empty()) return "Working copy exceeds the format limits.";
    auto error = save_sheet(dest, bytes, published);
    if (published && !error.empty()) return confirm_sync(dest);
    return error;
}
} // namespace CalcDocument::Portable
