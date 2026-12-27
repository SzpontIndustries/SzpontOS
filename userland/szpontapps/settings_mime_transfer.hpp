#pragma once

#include "XdgApp.hpp"
#include <SzpontSession/SettingsJournal.hpp>
#include <algorithm>

namespace SettingsTransfer::Mime {
using Registry = SzpontDesktop::XdgRegistry;
inline constexpr size_t limit = 16384;
inline constexpr std::string_view header = "SzpontMime/1\n";

// Only portable desktop basenames. In particular, never serialize an Exec
// value, an absolute desktop filename or a list of fallback commands.
inline constexpr std::string_view suffix = ".desktop";
inline bool portable_id(std::string_view value) {
    return value.size() <= 255 - suffix.size() && Registry::valid_id(value) && value != "." && value != ".." &&
        value.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._+-") == value.npos;
}

inline bool parse_id(std::string &value) {
    if (value.empty()) return true; // no local override in the registry
    if (value.size() <= suffix.size() || value.compare(value.size() - suffix.size(), suffix.size(), suffix)) return false;
    value.resize(value.size() - suffix.size());
    return portable_id(value);
}

inline bool supported(const std::string &mime) {
    const auto &types = Registry::document_types();
    return std::find(types.begin(), types.end(), mime) != types.end();
}

inline std::string encode(const Registry::Choices &choices) {
    if (choices.empty()) return {};
    std::string data(header);
    for (const auto &[mime, id] : choices) {
        if (!supported(mime) || (!id.empty() && !portable_id(id))) return {};
        data += mime + "=" + (id.empty() ? "inherit" : id + ".desktop") + "\n";
    }
    return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
}

inline bool decode(std::string_view data, Registry::Choices &out) {
    out.clear();
    if (data.empty()) return true;
    if (data.size() > limit || data.substr(0, header.size()) != header) return false;
    Registry::Choices choices;
    auto rest = data.substr(header.size());
    while (!rest.empty()) {
        auto end = rest.find('\n');
        if (end == rest.npos) return false;
        auto line = rest.substr(0, end);
        if (end + 1 == rest.size()) {
            if (choices.empty() || line != std::to_string(settings_hash(data.data(), data.size() - rest.size())))
                return false;
            out = std::move(choices);
            return true;
        }
        auto eq = line.find('=');
        if (eq == line.npos || eq + 1 == line.size()) return false;
        std::string mime(line.substr(0, eq)), id(line.substr(eq + 1));
        if (!supported(mime)) return false;
        if (id == "inherit") id.clear();
        else if (!parse_id(id)) return false;
        if (!choices.emplace(mime, id).second) return false;
        rest.remove_prefix(end + 1);
    }
    return false;
}

inline bool capture(Registry::Choices &choices) {
    Registry::Version base;
    for (const auto &mime : Registry::document_types()) {
        Registry::Version version;
        if (Registry::read_version(mime, version)) return false;
        if (!base.valid()) base = version;
        std::string id;
        if (!version.require_profile(base) || !version.stored_default(id) || !parse_id(id)) return false;
        choices.emplace(mime, id);
    }
    return true;
}

struct Comparison {
    std::string mime, current, target, effective;
    Registry::Version version;
    bool available{}, valid{}, changed{}, selected{};

    bool supports(const std::vector<SzpontDesktop::XdgApp> &apps) const {
        return target.empty() || std::any_of(apps.begin(), apps.end(),
            [&](const auto &app) { return app.id == target; });
    }
};

struct Preview {
    SzpontSession::FileSnapshot profile;
    std::vector<Comparison> rows;

    bool read(const Registry::Choices &choices) {
        if (choices.empty()) return true;
        profile.path = Registry::defaults_path();
        if (session_probe_name(profile.path.c_str(), &profile.base)) return false;
        for (const auto &mime : Registry::document_types()) {
            auto it = choices.find(mime);
            if (it == choices.end()) continue;
            auto &row = rows.emplace_back();
            row.mime = mime;
            row.target = it->second;
            int error = 0;
            auto apps = Registry::scan_applications(mime, row.version, error);
            if (error || !row.version.require_profile(rows.front().version)) return false;
            if (!apps.empty()) row.effective = apps.front().id;
            row.available = row.supports(apps);
            row.valid = row.version.stored_default(row.current) && parse_id(row.current);
            row.changed = row.valid && row.current != row.target;
        }
        return profile.matches(profile.base);
    }
};
} // namespace SettingsTransfer::Mime
