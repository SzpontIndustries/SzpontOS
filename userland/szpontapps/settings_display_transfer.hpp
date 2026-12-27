#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <optional>
#include <string_view>

namespace SettingsTransfer::Screen {
using SzpontUI::DisplayMode;
inline constexpr std::string_view header = "SzpontScreen/1\n";
inline constexpr size_t limit = 192;

// Never replay a foreign RandR key, XID, EDID or topology. The connector is
// only a hint to disambiguate multiple active outputs on the destination.
struct Mode {
    std::string connector;
    int width{}, height{}, millihertz{};

    std::string encode() const {
        if (connector.empty() || connector.size() > 96 ||
            connector.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._- ") != connector.npos ||
            width < 1 || width > 65535 || height < 1 || height > 65535 ||
            millihertz < 1 || millihertz > 10000000) return {};
        auto data = std::string(header) + connector + '\n' + std::to_string(width) + '\n' +
                    std::to_string(height) + '\n' + std::to_string(millihertz) + '\n';
        return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
    }

    const DisplayMode *current(const std::vector<DisplayMode> &modes) const {
        const DisplayMode *first = nullptr;
        bool multiple = false;
        for (const auto &m : modes) if (m.current) {
            if (m.name == connector) return &m;
            if (first) multiple = true;
            first = &m;
        }
        return multiple ? nullptr : first;
    }

    const DisplayMode *match(const std::vector<DisplayMode> &modes) const {
        auto active = current(modes);
        if (!active) return nullptr;
        const DisplayMode *found = nullptr;
        for (const auto &m : modes) {
            if (m.output != active->output || m.width != width || m.height != height ||
                m.millihertz != millihertz) continue;
            if (m.current) return &m;
            if (!found) found = &m;
        }
        return found;
    }
};

// The optional fixed-length field list precedes the existing MIME tail.
inline bool consume(std::string_view &tail, std::optional<Mode> &out) {
    out.reset();
    if (tail.substr(0, header.size()) != header) return true;
    auto data = tail.substr(0, limit);
    auto rest = data.substr(header.size());
    auto end = rest.find('\n');
    if (end == rest.npos) return false;
    Mode mode{std::string(rest.substr(0, end))};
    rest.remove_prefix(end + 1);
    for (auto field : {&mode.width, &mode.height, &mode.millihertz}) {
        end = rest.find('\n');
        if (!end || end > 8) return false;
        for (char c : rest.substr(0, end)) {
            if (c < '0' || c > '9') return false;
            *field = *field * 10 + (c - '0');
        }
        rest.remove_prefix(end + 1);
    }
    auto canonical = mode.encode();
    if (canonical.empty() || data.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(mode);
    return true;
}
} // namespace SettingsTransfer::Screen
