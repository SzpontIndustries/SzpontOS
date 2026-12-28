#pragma once

#include "settings_presets.hpp"
#include "settings_regional_recovery.hpp"

namespace RegionalProfiles {
inline constexpr int count = PROFILE_RATE + 1;
inline constexpr unsigned keyboard = SESSION_LAYOUT | SESSION_REPEAT | SESSION_DELAY | SESSION_RATE;
using Values = std::array<std::string, count>;

// Profile rows and session_difference bits have different orders. Keep the
// selection in profile order throughout preview, publication and undo.
inline void copy(session_settings_t &to, const session_settings_t &from, unsigned rows) {
    if (rows & (1u << PROFILE_LANGUAGE)) strcpy(to.lang, from.lang);
    if (rows & (1u << PROFILE_LAYOUT)) strcpy(to.layout, from.layout);
    if (rows & (1u << PROFILE_ZONE)) strcpy(to.zone, from.zone);
    if (rows & (1u << PROFILE_REPEAT)) to.input.repeat = from.input.repeat;
    if (rows & (1u << PROFILE_DELAY)) to.input.delay_ms = from.input.delay_ms;
    if (rows & (1u << PROFILE_RATE)) to.input.rate_hz = from.input.rate_hz;
}

struct Undo {
    Values before, after;
    file_version_t parent;
    unsigned rows;

    unsigned available(const Values &disk, const Values &base, const Values &draft, const Values &live) const {
        unsigned safe = rows;
        for (int i = 0; i < count; ++i)
            if (disk[i] != after[i] || base[i] != after[i] || draft[i] != after[i] || live[i] != after[i])
                safe &= ~(1u << i);
        return safe;
    }
};

struct Selection {
    unsigned rows{};
    bool undo{};
    file_version_t parent{}, version{}, collection{};
    std::string name;
    SzpontSession::FileSnapshot source;

    bool verify(SettingsPresets::Store &store) const {
        if (undo) return true;
        SzpontSession::FileSnapshot fresh;
        return store.open(false, SettingsPresets::Store::Collection::Regional) && store.current(collection) &&
               store.read(name, fresh) && fresh.path == source.path && fresh.matches(source.base) && fresh.data == source.data;
    }
};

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
    // The session parser restricts the layout ID; the installed XKB data
    // can still be missing on the receiving machine.
    auto symbols = std::string("/usr/share/X11/xkb/symbols/") + session_layout(&session);
    struct stat st{};
    if (stat(symbols.c_str(), &st) || !S_ISREG(st.st_mode) || !st.st_size || access(symbols.c_str(), R_OK)) return false;
    out = std::move(fields);
    return true;
}
} // namespace RegionalProfiles
