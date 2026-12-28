#pragma once

#include "settings_regional_transfer.hpp"
#include "../szpontcalc/szpontcalc_exchange.hpp"

namespace SettingsTransfer::Calc {
namespace Native = CalcDocument::Exchange;
inline constexpr std::string_view marker = "ContainsCalcExchange/1\n";
inline constexpr size_t limit = marker.size() + Native::length + 16;
inline constexpr auto changed = "SzpontCalc profiles changed or unavailable. Refresh the preview.";
inline constexpr const char *labels[Native::Count] = {"Text import", "TSV import", "CSV import", "Text / TSV export", "CSV export"};
inline constexpr uint64_t all = (1ULL << Native::Count) - 1;
struct Section {
    Native::Profiles values{};
    uint64_t mask{};
    explicit operator bool() const { return mask != 0; }
    bool contains(size_t i) const { return mask & (1ULL << i); }
};

inline bool append(std::string &bytes, Section data) {
    Regions::Codec io;
    if (!data.mask || data.mask > all || !io.number(data.mask)) return false;
    for (size_t i = 0; i < Native::Count; ++i) if (!data.contains(i)) data.values[i].reset();
    auto payload = Native::encode(data.values);
    if (payload.empty()) return false;
    io.bytes += payload;
    if (!Regions::checksum(io)) return false;
    bytes += io.bytes;
    return true;
}
inline bool consume(std::string_view &tail, Section &out) {
    Regions::Codec io{std::string(tail.substr(0, limit)), 0, true};
    if (!io.number(out.mask) || !out.mask || out.mask > all ||
        !Native::decode(tail.substr(io.pos, Native::length), out.values)) return false;
    io.pos += Native::length;
    if (!Regions::checksum(io)) return false;
    for (size_t i = 0; i < Native::Count; ++i) if (!out.contains(i) && out.values[i]) return false;
    tail.remove_prefix(io.pos);
    return true;
}

struct Snapshot {
    Native::Profiles values{};
    std::string root, path;
    file_version_t directory{}, version{};
    bool matches() const {
        file_version_t now{};
        return Native::attached() && root == SzpontUI::ProfileIO::profile_directory() &&
            path == root + '/' + Native::name() + ".conf" && !szpont_lversion(root.c_str(), &now) &&
            session_same_object(&directory, &now) && settings_matches(path.c_str(), &version);
    }
    bool capture() {
        root = SzpontUI::ProfileIO::profile_directory();
        path = root + '/' + Native::name() + ".conf";
        return Native::attached() && !szpont_lversion(root.c_str(), &directory) &&
            !session_probe_name(path.c_str(), &version) && Native::capture(values) && matches();
    }
};
} // namespace SettingsTransfer::Calc
