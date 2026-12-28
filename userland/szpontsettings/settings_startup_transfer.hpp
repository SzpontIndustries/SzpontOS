#pragma once

#include "settings_catalog.hpp"
#include "settings_mime_transfer.hpp"
#include "AutostartSchedule.hpp"
#include <algorithm>
#include <optional>

namespace SettingsTransfer::Startup {
using Entry = SzpontDesktop::XdgRegistry::AutostartEntry;
enum class Intent { Default, Enable, Disable };
struct Choice {
    Intent intent;
    std::optional<SzpontDesktop::StartupSchedule> schedule;
};
using Choices = std::map<std::string, Choice>;
inline constexpr std::string_view header = "SzpontStartup/2\n", legacy = "SzpontStartup/1\n";
inline constexpr size_t limit = 256 * 1024;
inline constexpr size_t max_entries = SzpontDesktop::AutostartProfile::capacity;

inline std::string encode(const Choices &choices) {
    if (choices.empty() || choices.size() > max_entries) return {};
    std::string data(header);
    for (const auto &[id, choice] : choices) {
        if (!Mime::portable_id(id)) return {};
        data += id;
        switch (choice.intent) {
        case Intent::Default: data += "=default"; break;
        case Intent::Enable: data += "=enable"; break;
        case Intent::Disable: data += "=disable"; break;
        default: return {};
        }
        if (choice.schedule) {
            if (!choice.schedule->valid()) return {};
            data += ':' + choice.schedule->encode();
        }
        data += '\n';
        if (data.size() > limit) return {};
    }
    data += std::to_string(settings_hash(data.data(), data.size())) + '\n';
    return data.size() <= limit ? data : std::string{};
}

inline bool consume(std::string_view &tail, Choices &choices) {
    choices.clear();
    bool old = tail.substr(0, legacy.size()) == legacy;
    if (!old && tail.substr(0, header.size()) != header) return true;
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
        std::optional<SzpontDesktop::StartupSchedule> schedule;
        auto sep = action.find(':');
        if (sep != action.npos) {
            if (old || !schedule.emplace().parse(action.substr(sep + 1))) return false;
            action = action.substr(0, sep);
        }
        Intent intent;
        if (action == "default") intent = Intent::Default;
        else if (action == "enable") intent = Intent::Enable;
        else if (action == "disable") intent = Intent::Disable;
        else return false;
        if (choices.size() >= max_entries || !Mime::portable_id(id) ||
            !choices.emplace(std::string(id), Choice{intent, schedule}).second) return false;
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
        choices.emplace(entry.app.id, Choice{!entry.user ? Intent::Default :
                        entry.active() ? Intent::Enable : Intent::Disable, entry.schedule});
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
    std::optional<SzpontDesktop::StartupSchedule> schedule;
    std::optional<Entry> base;
    Guard guard;
    bool selected{}, conflict{};

    bool enabled() const { return intent == Intent::Default ? base->default_enabled : intent == Intent::Enable; }
    SzpontDesktop::StartupPreference preference() const { return {enabled(), schedule.value_or(base->schedule)}; }
    bool selectable() const { return base && base->editable && !conflict && preference() != base->preference(); }
};

inline std::vector<Row> compare(const Choices &choices, const SettingsCatalog::Startup &entries,
                                const SzpontSession::FileSnapshot &source) {
    std::vector<Row> rows;
    rows.reserve(choices.size());
    for (const auto &[id, choice] : choices) {
        Row row{id, choice.intent, choice.schedule, {}, {}};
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
    // Preview in destination launch order, including local delays retained
    // when importing a v1 backup. Keep missing applications visible last.
    std::sort(rows.begin(), rows.end(), [](const Row &a, const Row &b) {
        if (!a.base || !b.base) return a.base ? true : b.base ? false : a.id < b.id;
        return SzpontDesktop::AutostartTimeline::earlier(a.preference().schedule, a.id,
                                                        b.preference().schedule, b.id);
    });
    return rows;
}
} // namespace SettingsTransfer::Startup
