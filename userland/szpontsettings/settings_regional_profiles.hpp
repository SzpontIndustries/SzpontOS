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
    file_version_t parent{}, version{};
    unsigned rows{};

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
    file_version_t history{};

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

// A portable record can outlive the installation that supplied its resources.
// Check its canonical wire representation without probing the local catalogs.
inline bool parse_record(const std::string &bytes, Values &out) {
    auto pos = bytes.find('\n');
    Values fields;
    for (auto &field : fields) {
        if (pos == bytes.npos) return false;
        auto end = bytes.find('\n', pos + 1);
        if (end == bytes.npos) return false;
        field = bytes.substr(pos + 1, end - pos - 1);
        pos = end;
    }
    auto number = [&](int index, int low, int high) {
        const auto &s = fields[index];
        if (s.empty() || s.size() > 6 || (s.size() > 1 && s.front() == '0') ||
            s.find_first_not_of("0123456789") != s.npos) return false;
        int n = atoi(s.c_str());
        return n >= low && n <= high;
    };
    const auto &zone = fields[PROFILE_ZONE];
    constexpr auto letters = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_+-";
    auto token = [&](int index, size_t max, const std::string &extra) {
        const auto &s = fields[index];
        return !s.empty() && s.size() <= max && s.find_first_not_of(letters + extra) == s.npos;
    };
    if (!token(PROFILE_LANGUAGE, 26, ".@") || !token(PROFILE_LAYOUT, 12, "") ||
        (zone != ":/etc/localtime" && (!token(PROFILE_ZONE, 47, "/") || zone.front() == '/' ||
         zone.back() == '/' || zone.find("//") != zone.npos)) ||
        !number(PROFILE_REPEAT, 0, 1) || !number(PROFILE_DELAY, SESSION_DELAY_MIN, SESSION_DELAY_MAX) ||
        !number(PROFILE_RATE, SESSION_RATE_MIN, SESSION_RATE_MAX) || encode(fields) != bytes) return false;
    out = std::move(fields);
    return true;
}

inline unsigned unavailable(const Values &fields) {
    session_settings_t session{};
    unsigned missing = 0;
    for (int i : {PROFILE_LANGUAGE, PROFILE_LAYOUT, PROFILE_ZONE})
        if (!session_setting(&session, profile_keys[i], fields[i].c_str())) missing |= 1u << i;
    if (!(missing & (1u << PROFILE_LAYOUT))) {
        auto symbols = std::string("/usr/share/X11/xkb/symbols/") + session_layout(&session);
        struct stat st{};
        if (stat(symbols.c_str(), &st) || !S_ISREG(st.st_mode) || !st.st_size || access(symbols.c_str(), R_OK))
            missing |= 1u << PROFILE_LAYOUT;
    }
    return missing;
}

inline bool decode(const std::string &bytes, Values &out) {
    Values fields;
    if (!parse_record(bytes, fields) || unavailable(fields)) return false;
    out = std::move(fields);
    return true;
}
} // namespace RegionalProfiles
