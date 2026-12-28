#pragma once

#include "../szpontview/ViewerPreferences.hpp"
#include <SzpontSession/SettingsJournal.hpp>
#include <optional>
#include <string_view>

namespace SettingsTransfer::Viewer {
using Profile = SzpontView::ViewerProfile;
using Values = SzpontView::ViewerPreferences;
using Section = std::optional<Values>;
using Lock = SzpontUI::ProfileIO::ProfileFile;
inline constexpr std::string_view header = "SzpontView/1\n";
inline constexpr size_t limit = header.size() + sizeof(Profile::Record);

// The only portable data is the canonical SVP1 record, including its CRC.
inline std::string bytes(const Values &values) {
    auto record = Profile::encode(values);
    Values checked;
    if (!Profile::decode(record, checked) || checked.seconds != values.seconds) return {};
    return {reinterpret_cast<const char *>(record.data()), record.size()};
}

inline bool consume(std::string_view &tail, Section &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    if (tail.size() < limit) return false;
    Profile::Record record;
    memcpy(record.data(), tail.data() + header.size(), record.size());
    Values values;
    if (!Profile::decode(record, values)) return false;
    out = values;
    tail.remove_prefix(limit);
    return true;
}

inline bool clean(const file_version_t &directory) {
    auto root = SzpontUI::ProfileIO::profile_directory();
    file_version_t now{}, absent{};
    return !root.empty() && settings_matches((root + "/" + Profile::name() + "-intent.conf").c_str(), &absent) &&
           !session_probe_name(root.c_str(), &now) && Profile::same(now, directory);
}

// Share SzpontView's defaults lock. An outstanding intent must be resolved
// by the viewer before its displayed defaults can be treated as stable.
inline bool capture(Profile &out) {
    using SzpontUI::ProfileRead;
    auto root = SzpontUI::ProfileIO::profile_directory();
    if (root.empty() || getuid() != geteuid() || !settings_config_root(getenv("HOME"), root.c_str(), SETTINGS_OPTIONAL))
        return false;
    Lock lock(Profile::name());
    auto state = lock.open_locked(false);
    out = {};
    if (session_probe_name(root.c_str(), &out.directory)) return false;
    if (state == ProfileRead::Loaded) state = SzpontUI::ProfileIO::snapshot(lock, out, Profile::load);
    else if (out.directory.filesystem) return false;
    return (state == ProfileRead::Loaded || state == ProfileRead::Missing) && !out.damaged && clean(out.directory);
}

inline std::string path() {
    return SzpontUI::ProfileIO::profile_directory() + "/" + Profile::name() + ".conf";
}

inline bool matches(const Profile &profile) {
    return clean(profile.directory) && settings_matches(path().c_str(), &profile.version);
}
} // namespace SettingsTransfer::Viewer
