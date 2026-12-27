#pragma once

#include "../szpontdesktop/include/WorkspacePreferences.hpp"
#include <SzpontSession/SettingsJournal.hpp>

namespace SettingsTransfer::Workspaces {
// Fixed by the desktop's workspaces-v1 schema. Index count denotes the
// independent startup field; its wire and display values are one-based.
inline constexpr unsigned count = 4;
using Profile = SzpontDesktop::WorkspacePreferences<count>;
inline constexpr std::string_view header = "SzpontWorkspaces/1\n";
inline constexpr size_t limit = header.size() + count * 97 + 2 + 21;

struct Values {
    Profile::Names names;
    unsigned startup{};

    std::string field(unsigned i) const {
        return i == count ? std::to_string(startup + 1) : names[i];
    }

    bool set(unsigned i, const std::string &value) {
        if (i == count) {
            if (value.size() != 1 || value[0] < '1' || value[0] > '0' + int(count)) return false;
            startup = value[0] - '1';
        } else {
            if (i > count || !Profile::valid(value)) return false;
            names[i] = value;
        }
        return true;
    }

    std::string payload() const {
        if (startup >= count) return {};
        auto text = field(count) + '\n';
        for (const auto &name : names) {
            if (!Profile::valid(name)) return {};
            text += name + '\n';
        }
        return text;
    }
};
using Section = std::optional<Values>;

inline std::string encode(const Values &values) {
    auto payload = values.payload();
    if (payload.empty()) return {};
    auto bytes = std::string(header) + payload;
    return bytes + std::to_string(settings_hash(bytes.data(), bytes.size())) + '\n';
}

inline bool consume(std::string_view &tail, Section &out) {
    out.reset();
    constexpr std::string_view prefix = "SzpontWorkspaces/";
    if (tail.substr(0, prefix.size()) != prefix) return true;
    if (tail.substr(0, header.size()) != header) return false;
    auto body = tail.substr(header.size(), limit - header.size());
    Values values;
    for (unsigned n = 0; n <= count; ++n) {
        auto end = body.find('\n');
        if (end == body.npos || !values.set(n ? n - 1 : count, std::string(body.substr(0, end)))) return false;
        body.remove_prefix(end + 1);
    }
    auto canonical = encode(values);
    if (canonical.empty() || tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(values);
    return true;
}

struct Snapshot {
    Profile profile;
    SzpontSession::FileSnapshot file;
    Values values() const { return {profile.names, profile.startup}; }

    bool differs(const Values &other, unsigned i) const {
        return i == count ? profile.startup != other.startup : profile.names[i] != other.names[i];
    }

    static std::string account_path() {
        auto home = getenv("HOME");
        auto root = SzpontUI::ProfileIO::profile_directory();
        if (!home || *home != '/' || root.empty() || getuid() != geteuid() ||
            !settings_config_root(home, root.c_str(), SETTINGS_OPTIONAL)) return {};
        return root + "/workspaces-" + std::to_string(geteuid()) + ".conf";
    }

    bool matches() const {
        return !file.path.empty() && file.path == account_path() && file.matches(file.base);
    }

    bool capture() {
        auto path = account_path();
        file = {};
        if (path.empty() || !file.capture(path, 4096)) return false;
        profile.load();
        // load() intentionally falls back to defaults on damage. Never turn
        // that fallback into permission to replace an unknown profile version.
        return matches() && (!file.base.filesystem || (file.original.st_uid == geteuid() &&
            (file.original.st_mode & 07777) == 0600 && file.original.st_nlink == 1 &&
            file.data == "workspaces-v1\n" + values().payload()));
    }
};
} // namespace SettingsTransfer::Workspaces
