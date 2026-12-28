#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <array>
#include <optional>
#include <string>
#include <string_view>

namespace SettingsTransfer::Directories {
inline constexpr std::string_view header = "SzpontFolders/1\n";
inline constexpr size_t limit = 2048;
inline constexpr const char *names[] = {"DOCUMENTS", "DOWNLOAD", "DESKTOP", "PICTURES", "MUSIC", "VIDEOS"};
using Locations = std::array<std::string, std::size(names)>;

// A bare $HOME/ disables a location. '?' carries no information about
// the source account's external path and always requires a local choice.
inline bool portable(const std::string &value) {
    if (value == "?" || value == "$HOME/") return true;
    if (value.size() > 260 || value.rfind("$HOME/", 0) || value.back() == '/' ||
        value.find_first_of("$`\"\\", 6) != value.npos || value.find("//") != value.npos ||
        value.find("/.") != value.npos || (value + '/').find("/Trash/") != value.npos) return false;
    for (unsigned char c : value) if (c < 32 || c == 127) return false;
    return true;
}

inline std::string encode(const Locations &values) {
    std::string data(header);
    for (size_t i = 0; i < values.size(); ++i) {
        if (!portable(values[i])) return {};
        data += names[i];
        data += '=' + values[i] + '\n';
    }
    return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
}

inline bool consume(std::string_view &tail, std::optional<Locations> &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    auto rest = tail.substr(0, limit).substr(header.size());
    Locations values;
    for (size_t i = 0; i < values.size(); ++i) {
        auto end = rest.find('\n');
        auto key = std::string(names[i]) + '=';
        if (end == rest.npos || rest.substr(0, key.size()) != key) return false;
        values[i] = rest.substr(key.size(), end - key.size());
        rest.remove_prefix(end + 1);
    }
    auto canonical = encode(values);
    if (canonical.empty() || tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(values);
    return true;
}
} // namespace SettingsTransfer::Directories
