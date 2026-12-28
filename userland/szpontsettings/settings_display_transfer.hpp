#pragma once

#include <SzpontSession/SettingsJournal.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <algorithm>
#include <optional>
#include <set>
#include <string_view>

namespace SettingsTransfer::Screen {
using SzpontUI::DisplayMode;
inline constexpr std::string_view legacy = "SzpontScreen/1\n", header = "SzpontScreen/2\n";
inline constexpr size_t max_outputs = 16, limit = 64 + max_outputs * 192;

// Never replay a foreign RandR key, XID, EDID or topology. The connector is
// only a hint to disambiguate multiple active outputs on the destination.
struct Mode {
    std::string connector;
    int width{}, height{}, millihertz{};

    std::string hint{}; // Only a portable EDID digest, never a connector-bound fallback ID.

    bool valid() const {
        return !connector.empty() && connector.size() <= 96 &&
            connector.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789._- ") == connector.npos &&
            width > 0 && width <= 65535 && height > 0 && height <= 65535 &&
            millihertz >= 0 && millihertz <= 10000000 &&
            (hint.empty() || (hint.size() >= 2 && hint.size() <= 21 && hint.front() == 'E' &&
                              hint.find_first_not_of("0123456789", 1) == hint.npos));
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

    const DisplayMode *match(const std::vector<DisplayMode> &modes, const std::string &name) const {
        const DisplayMode *found = nullptr;
        for (const auto &m : modes) {
            if (m.name != name || m.width != width || m.height != height || m.millihertz != millihertz) continue;
            if (m.current) return &m;
            if (!found) found = &m;
        }
        return found;
    }
};

struct Layout {
    std::vector<Mode> outputs;

    std::string encode(bool old = false) const {
        if (outputs.empty() || outputs.size() > max_outputs || (old && outputs.size() != 1)) return {};
        std::string data(old ? legacy : header);
        if (!old) data += std::to_string(outputs.size()) + '\n';
        std::set<std::string> names;
        for (const auto &m : outputs) {
            if (!m.valid() || !names.insert(m.connector).second || (old && !m.millihertz)) return {};
            data += m.connector + '\n';
            if (!old) data += m.hint + '\n';
            data += std::to_string(m.width) + '\n' + std::to_string(m.height) + '\n' + std::to_string(m.millihertz) + '\n';
        }
        return data + std::to_string(settings_hash(data.data(), data.size())) + '\n';
    }

    std::vector<std::string> suggest(const std::vector<DisplayMode> &modes) const {
        std::vector<std::string> result(outputs.size());
        std::set<std::string> taken;
        // Reserve unique monitor identities before considering connector names.
        for (int pass = 0; pass < 3; ++pass) for (size_t i = 0; i < outputs.size(); ++i) {
            const auto &src = outputs[i];
            if (!result[i].empty() || (!pass && (src.hint.empty() ||
                std::count_if(outputs.begin(), outputs.end(), [&](auto &o) { return o.hint == src.hint; }) != 1))) continue;
            std::string candidate;
            for (const auto &m : modes) if (m.current && !taken.count(m.name)) {
                if (pass == 0 && m.monitor_id != src.hint) continue;
                if (pass == 1 && (m.name != src.connector || (!src.hint.empty() && m.monitor_id != src.hint))) continue;
                if (pass == 2 && outputs.size() != 1) continue;
                if (!candidate.empty()) { candidate.clear(); break; }
                candidate = m.name;
            }
            if (src.match(modes, candidate)) { result[i] = candidate; taken.insert(candidate); }
        }
        return result;
    }
};

inline std::optional<Layout> capture(const std::vector<DisplayMode> &modes) {
    Layout layout;
    for (const auto &m : modes) if (m.current)
        layout.outputs.push_back({m.name, m.width, m.height, m.millihertz, m.monitor_id.rfind("E", 0) == 0 ? m.monitor_id : ""});
    if (layout.encode().empty()) return {};
    return layout;
}

inline bool consume(std::string_view &tail, std::optional<Layout> &out) {
    out.reset();
    bool old = tail.substr(0, legacy.size()) == legacy;
    if (!old && tail.substr(0, header.size()) != header) return tail.find("SzpontScreen/") != 0;
    auto rest = tail.substr(0, limit);
    rest.remove_prefix(header.size());
    auto line = [&]() {
        auto end = rest.find('\n');
        if (end == rest.npos) return std::string{};
        std::string value(rest.substr(0, end));
        rest.remove_prefix(end + 1);
        return value;
    };
    auto number = [&]() {
        auto value = line();
        if (value.empty() || value.size() > 8 || value.find_first_not_of("0123456789") != value.npos) return -1;
        int n = 0;
        for (char c : value) n = n * 10 + (c - '0');
        return n;
    };
    int count = old ? 1 : number();
    if (count < 1 || size_t(count) > max_outputs) return false;
    Layout layout;
    while (count--) {
        Mode m{line()};
        if (!old) m.hint = line();
        m.width = number(); m.height = number(); m.millihertz = number();
        layout.outputs.push_back(std::move(m));
    }
    auto canonical = layout.encode(old);
    if (canonical.empty() || tail.substr(0, canonical.size()) != canonical) return false;
    tail.remove_prefix(canonical.size());
    out = std::move(layout);
    return true;
}
} // namespace SettingsTransfer::Screen
