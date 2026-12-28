#pragma once

#include "settings_draft_recovery.hpp"
#include "settings_pins_transfer.hpp"
#include "settings_shortcuts_transfer.hpp"

namespace SettingsDraft {
namespace Bindings = SettingsTransfer::Bindings;
namespace Keys = SzpontDesktop::Shortcuts;

struct Shortcuts {
    Bindings::Snapshot base;
    Keys::Profile desired;
    SettingsPins::Guard apps;

    bool changed(size_t i) const { return Bindings::differs(base.profile, desired, i); }
    bool dirty() const {
        for (size_t i = 0; i < desired.keys.size(); ++i) if (changed(i)) return true;
        return false;
    }

    static std::string field(const Keys::Profile &profile, size_t i) {
        const auto &def = Keys::definitions[i];
        if (def.action != Keys::Action::Launch) return profile.keys[i];
        return profile.keys[i] + " · " + profile.apps[def.index];
    }

    static bool set(Keys::Profile &profile, size_t i, const std::string &value) {
        const auto &def = Keys::definitions[i];
        constexpr std::string_view separator = " · ";
        auto pos = value.find(separator);
        auto chord = value.substr(0, pos);
        if (!Keys::parse(chord).key || (pos != value.npos) != (def.action == Keys::Action::Launch)) return false;
        if (pos != value.npos) {
            auto id = value.substr(pos + separator.size());
            if (id.size() > 255 || !SzpontDesktop::XdgRegistry::valid_id(id)) return false;
            profile.apps[def.index] = id;
        }
        profile.keys[i] = chord;
        return true;
    }

    // Preserve the originally reviewed desktop file across further edits.
    bool bind(const std::map<std::string, SettingsPins::Entry> &available) {
        SettingsPins::Guard next;
        for (size_t i = 0; i < desired.keys.size(); ++i) {
            const auto &def = Keys::definitions[i];
            if (def.action != Keys::Action::Launch || !changed(i)) continue;
            const auto &id = desired.apps[def.index];
            if (apps.entries.count(id)) next.entries.emplace(id, apps.entries.at(id));
            else if (available.count(id)) next.entries.emplace(id, available.at(id));
            else return false;
        }
        apps = std::move(next);
        return true;
    }

    bool current() const {
        return base.matches() && !Bindings::encode(desired).empty() && apps.changed().empty();
    }

    std::string context(size_t i) const {
        auto result = base.profile.revision;
        const auto &def = Keys::definitions[i];
        if (def.action == Keys::Action::Launch) {
            const auto &entry = apps.entries.at(desired.apps[def.index]);
            const auto &v = entry.version;
            result += ':' + std::to_string(v.filesystem) + ':' + std::to_string(v.inode) + ':' +
                      std::to_string(v.generation) + ':' + std::to_string(v.changes) + ':' + entry.path;
        }
        return result;
    }

    void append(Edits &edits) const {
        for (size_t i = 0; i < desired.keys.size(); ++i) if (changed(i))
            edits[shortcut_key(Keys::definitions[i].id)] = {field(base.profile, i), field(desired, i), context(i)};
    }
};
} // namespace SettingsDraft
