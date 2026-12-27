#pragma once

#include "settings_catalog.hpp"
#include "settings_mime_transfer.hpp"
#include <optional>

namespace SettingsTransfer::Startup {
using Entry = SzpontDesktop::XdgRegistry::AutostartEntry;
enum class Intent { Default, Enable, Disable };
using Choices = std::map<std::string, Intent>;
inline constexpr std::string_view header = "SzpontStartup/1\n";
inline constexpr size_t limit = 256 * 1024;
inline constexpr size_t max_entries = 1024;

inline std::string encode(const Choices &choices) {
    if (choices.empty() || choices.size() > max_entries) return {};
    std::string data(header);
    for (const auto &[id, intent] : choices) {
        if (!Mime::portable_id(id)) return {};
        data += id;
        switch (intent) {
        case Intent::Default: data += "=default\n"; break;
        case Intent::Enable: data += "=enable\n"; break;
        case Intent::Disable: data += "=disable\n"; break;
        default: return {};
        }
        if (data.size() > limit) return {};
    }
    data += std::to_string(settings_hash(data.data(), data.size())) + '\n';
    return data.size() <= limit ? data : std::string{};
}

inline bool consume(std::string_view &tail, Choices &choices) {
    choices.clear();
    if (tail.substr(0, header.size()) != header) return true;
    auto data = tail.substr(0, limit);
    size_t pos = header.size();
    for (;;) {
        auto end = data.find('\n', pos);
        if (end == data.npos) return false;
        auto line = data.substr(pos, end - pos);
        auto eq = line.find('=');
        if (eq == line.npos) {
            if (choices.empty() || line != std::to_string(settings_hash(data.data(), pos))) return false;
            tail.remove_prefix(end + 1);
            return true;
        }
        auto id = line.substr(0, eq), action = line.substr(eq + 1);
        Intent intent;
        if (action == "default") intent = Intent::Default;
        else if (action == "enable") intent = Intent::Enable;
        else if (action == "disable") intent = Intent::Disable;
        else return false;
        if (choices.size() >= max_entries || !Mime::portable_id(id) ||
            !choices.emplace(std::string(id), intent).second) return false;
        pos = end + 1;
    }
}

inline bool capture(Choices &choices) {
    SettingsCatalog::Startup entries;
    if (SettingsCatalog::read_startup(entries)) return false;
    choices.clear();
    for (const auto &entry : entries) {
        if (!entry.editable || !Mime::portable_id(entry.app.id)) continue;
        // A system entry follows the destination's default, even if that
        // default is different. A user entry expresses an explicit choice.
        choices.emplace(entry.app.id, !entry.user ? Intent::Default :
                        entry.active() ? Intent::Enable : Intent::Disable);
    }
    return true;
}

struct Guard {
    SzpontSession::FileSnapshot source, local, system;

    bool entries_match(bool published) const {
        return (published || local.path.empty() || local.matches(local.base)) &&
               (system.path.empty() || system.matches(system.base));
    }
};

struct Row {
    std::string id;
    Intent intent;
    std::optional<Entry> base;
    Guard guard;
    bool selected{}, conflict{};

    bool enabled() const { return intent == Intent::Default ? base->default_enabled : intent == Intent::Enable; }
    bool selectable() const { return base && base->editable && !conflict && enabled() != base->active(); }
};

inline std::vector<Row> compare(const Choices &choices, const SettingsCatalog::Startup &entries,
                                const SzpontSession::FileSnapshot &source) {
    std::vector<Row> rows;
    rows.reserve(choices.size());
    for (const auto &[id, intent] : choices) {
        Row row{id, intent, {}, {}};
        for (const auto &entry : entries) if (entry.app.id == id) {
            row.base = entry; // retain the registry's opaque local and system CAS tokens
            row.guard.source.path = source.path;
            row.guard.source.base = source.base;
            if (entry.user) row.guard.local.path = entry.app.desktop_file;
            row.guard.system.path = entry.user ? entry.system.desktop_file : entry.app.desktop_file;
            for (auto file : {&row.guard.local, &row.guard.system})
                if (!file->path.empty() && (szpont_lversion(file->path.c_str(), &file->base) || !file->base.filesystem))
                    row.conflict = true;
            break;
        }
        rows.push_back(std::move(row));
    }
    return rows;
}
} // namespace SettingsTransfer::Startup
