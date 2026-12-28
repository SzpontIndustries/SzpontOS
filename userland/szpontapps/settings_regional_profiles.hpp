#pragma once

#include "settings_presets.hpp"
#include "settings_regional_recovery.hpp"

namespace RegionalProfiles {
inline constexpr int count = PROFILE_RATE + 1;
inline constexpr unsigned keyboard = SESSION_LAYOUT | SESSION_REPEAT | SESSION_DELAY | SESSION_RATE;
using Values = std::array<std::string, count>;

inline Values values(const session_settings_t &session) {
    char fields[PROFILE_COUNT][52];
    profile_values(fields, session);
    Values result;
    for (int i = 0; i < count; ++i) result[i] = fields[i];
    return result;
}

inline std::string encode(const Values &fields) {
    std::string bytes = "SzpontRegion/1\n";
    for (const auto &value : fields) bytes += value + '\n';
    return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
}

// Fill omitted fields from the draft, including pointer and display settings.
// Validate through the same parser used by login repair, including zone availability.
inline bool merge(const Values &fields, unsigned selected, session_settings_t &session) {
    profile_repair_t proposed{};
    profile_values(proposed.values, session);
    for (int i = 0; i < count; ++i) if (selected & (1u << i)) {
        if (fields[i].size() >= sizeof(proposed.values[i])) return false;
        strcpy(proposed.values[i], fields[i].c_str());
    }
    return profile_parse(&proposed, &session);
}

inline bool decode(const std::string &bytes, Values &out) {
    auto pos = bytes.find('\n');
    Values fields;
    for (auto &field : fields) {
        if (pos == bytes.npos) return false;
        auto end = bytes.find('\n', pos + 1);
        if (end == bytes.npos) return false;
        field = bytes.substr(pos + 1, end - pos - 1);
        pos = end;
    }
    auto session = session_settings(0);
    if (!merge(fields, ~0u, session) || encode(values(session)) != bytes) return false;
    out = std::move(fields);
    return true;
}
} // namespace RegionalProfiles
