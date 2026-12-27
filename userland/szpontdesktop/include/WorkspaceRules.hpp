#pragma once

#include <algorithm>
#include <map>
#include <string>
#include <string_view>

namespace SzpontDesktop::WorkspaceRules {
// Wire values are one-based. Zero denotes absence in a diff or journal only.
using Values = std::map<std::string, unsigned>;
inline constexpr unsigned count = 4, limit = 128;

inline bool valid_id(const std::string &id) {
    return !id.empty() && id.size() <= 255 && id.front() != ' ' && id.back() != ' ' &&
           id != "." && id != ".." && std::none_of(id.begin(), id.end(), [](unsigned char c) {
               return c < 32 || c == 127 || c == '/';
           });
}

inline unsigned get(const Values &rows, const std::string &id) {
    auto it = rows.find(id);
    return it == rows.end() ? 0 : it->second;
}

inline bool parse(std::string_view line, std::string &id, unsigned &target, bool journal = false) {
    if (line.size() < 6 || line.size() > 260 || line.substr(0, 3) != "w1 " || line[4] != ' ' ||
        line[3] < (journal ? '0' : '1') || line[3] > '0' + int(count)) return false;
    target = line[3] - '0';
    id.assign(line.substr(5));
    return valid_id(id);
}

inline std::string encode(const Values &rows) {
    if (rows.size() > limit) return {};
    std::string bytes;
    for (const auto &[id, target] : rows) {
        if (!valid_id(id) || !target || target > count) return {};
        bytes += "w1 " + std::to_string(target) + " " + id + '\n';
    }
    return bytes;
}
} // namespace SzpontDesktop::WorkspaceRules
