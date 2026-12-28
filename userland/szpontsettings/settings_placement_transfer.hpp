#pragma once

#include "../szpontdesktop/include/WorkspaceRules.hpp"
#include <SzpontSession/SettingsJournal.hpp>
#include <optional>

namespace SettingsTransfer::Placement {
namespace Rules = SzpontDesktop::WorkspaceRules;
using Section = std::optional<Rules::Values>;
inline constexpr std::string_view header = "SzpontWorkspaceRules/1\n";
inline constexpr size_t limit = header.size() + 261 * Rules::limit + 21;

inline std::string encode(const Rules::Values &values) {
    auto rows = Rules::encode(values);
    if (rows.empty() && !values.empty()) return {};
    auto data = std::string(header) + rows;
    return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
}

inline bool consume(std::string_view &tail, Section &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    auto body = tail.substr(header.size(), limit - header.size());
    Rules::Values rows;
    while (body.substr(0, 3) == "w1 ") {
        auto end = body.find('\n');
        std::string id;
        unsigned target;
        if (end == body.npos || rows.size() >= Rules::limit ||
            !Rules::parse(body.substr(0, end), id, target) || !rows.emplace(id, target).second) return false;
        body.remove_prefix(end + 1);
    }
    auto canonical = encode(rows);
    if (tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(rows);
    return true;
}
} // namespace SettingsTransfer::Placement
