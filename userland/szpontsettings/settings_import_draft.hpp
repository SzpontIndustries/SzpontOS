#pragma once

#include "settings_draft_recovery.hpp"
#include "settings_restore_points.hpp"

namespace SettingsDraft {
namespace Places = SettingsTransfer::Bookmarks;
namespace Clips = SettingsTransfer::Snippets;
namespace Launcher = SettingsTransfer::Launcher;
namespace Searches = SettingsTransfer::AppSearch;
using SzpontSession::FileSnapshot;

inline bool read_source(const std::string &path, bool history, FileSnapshot &file, SettingsHistory::Local &local) {
    if (path.empty() || path.front() != '/' || path.size() >= PATH_MAX) return false;
    if (!history) return file.capture(path, SettingsTransfer::limit) && file.base.filesystem;
    SettingsHistory::Store store;
    if (!store.open_history(path.compare(path.rfind('/') + 1, 6, "named-") == 0)) return false;
    for (const auto &entry : store.entries)
        if (entry.path == path && entry.sequence) return store.read_point(entry, file, local);
    return false;
}

// Hold at most one decoded backup while rebuilding the recovery panel. The
// profile snapshots below are always acquired afresh, never read from disk as
// trusted paths or file data from the draft.
struct Source {
    std::string path;
    file_version_t version{};
    bool history{};
    uint64_t hash{};
    Places::Section places;
    Clips::Section clips;
    Launcher::Section launcher;
    Searches::Sections catalogs;

    bool load(const std::string &name, Reader &in, const SettingsPresets::Draft &current) {
        auto expected = in.version();
        bool point = in.flag();
        auto checksum = in.number();
        if (!in.valid || !expected.filesystem || !settings_matches(name.c_str(), &expected)) return false;
        if (name == path && history == point && session_same_version(&version, &expected)) return checksum == hash;
        *this = {};
        FileSnapshot file;
        SettingsHistory::Local local;
        if (!read_source(name, point, file, local) || !session_same_version(&file.base, &expected) ||
            settings_hash(file.data.data(), file.data.size()) != checksum) return false;
        SettingsPresets::Draft parsed;
        if (SettingsTransfer::decode(file.data, current, parsed, nullptr, nullptr, nullptr, nullptr, nullptr,
                nullptr, nullptr, nullptr, nullptr, &places, nullptr, &clips, &launcher, &catalogs,
                nullptr, nullptr, nullptr, nullptr, nullptr, true) || !file.matches(expected)) return false;
        path = name;
        version = expected;
        history = point;
        hash = checksum;
        return true;
    }

    bool bookmarks(Reader &in, const Places::Mapping &map, Places::Plan &plan) const {
        if (!places || !plan.preview(*places, map) || !in.matches(plan.base.file.base)) return false;
        plan.replace = in.flag();
        std::set<std::string> paths;
        for (auto &row : plan.rows) {
            row.selected = in.flag();
            if (!row.selected) continue;
            auto path = in.text();
            auto id = in.version();
            if (path != row.target.path || !session_same_object(&row.target.identity, &id) ||
                !paths.insert(path).second) return false;
        }
        return in.done() && plan.matches(map);
    }

    bool snippets(Reader &in, Clips::Snapshot &base, Clips::Section &desired) const {
        Clips::Plan plan;
        if (clips.empty() || !plan.base.capture() || !in.parent(plan.base.parent) || !in.matches(plan.base.revision)) return false;
        plan.incoming = clips;
        for (size_t i = 0; i < clips.size(); ++i) {
            auto code = in.number();
            if (code >= plan.base.entries.size() + 2) return false;
            int target = int(code) + Clips::Plan::skip;
            if (target >= 0 && std::find(plan.targets.begin(), plan.targets.end(), target) != plan.targets.end()) return false;
            plan.targets.push_back(target);
        }
        std::vector<uint64_t> keys;
        while (in.valid && !in.bytes.empty() && keys.size() < Clips::Pins::max_count) keys.push_back(in.number());
        if (!in.done() || !plan.result(desired, &keys)) return false;
        base = std::move(plan.base);
        return true;
    }

    bool catalog(Reader &in, Searches::App app, Searches::Edit &edit) const {
        if (!catalogs[app] || !edit.read(app, *catalogs[app]) || !in.parent(edit.base.parent) ||
            !in.matches(edit.base.file.base)) return false;
        bool full = in.flag();
        if (full && !history) return false;
        for (auto &row : edit.rows) {
            row.selected = in.flag();
            if (!row.selected && full) return false;
            if (!row.selected) continue;
            row.name = in.text(128);
            row.replace = in.flag();
            if (row.name.empty() || (full && row.name != row.original)) return false;
            if (app == Searches::Files) row.mapped = {in.text(), in.version()};
        }
        std::vector<std::string> ids;
        if (app == Searches::Terminal) {
            auto count = in.number();
            if (count > Searches::Term::capacity) return false;
            while (ids.size() < count) ids.push_back(in.text(Searches::Term::name_limit + 1));
        }
        return in.done() && !edit.prepare(app, full, &ids) && edit.current();
    }

    bool queries(Reader &in, Launcher::Edit &edit) const {
        auto parent = in.version();
        bool catalog = in.flag(), scope = in.flag();
        if ((!catalog && !scope) || (catalog && !launcher.catalog) || (scope && launcher.scope.empty()) ||
            !edit.base.capture(catalog, scope) || !in.matches(edit.base.searches.base) ||
            !in.matches(edit.base.defaults.base) || (parent.filesystem && !session_same_object(&parent, &edit.base.parent))) return false;
        bool full = in.flag();
        if (full && (!history || !catalog)) return false;
        if (scope) edit.scope = launcher.scope;
        if (!catalog) return in.done();
        Launcher::Transfer transfer;
        if (!launcher.catalog->empty() && !transfer.decode(*launcher.catalog)) return false;
        auto next = full ? Launcher::Catalog::List{} : edit.base.entries;
        for (auto &row : transfer.rows) {
            if (!in.flag()) {
                if (full) return false;
                continue;
            }
            auto &entry = row.entry;
            entry.name = in.text();
            entry.location = in.text();
            entry.directory = in.version();
            entry.revision = in.number();
            bool replace = in.flag();
            if (!in.valid || !entry.revision || (row.source == "ALL") != entry.location.empty() ||
                !entry.valid() || Launcher::Catalog::duplicate(edit.imported, entry.name)) return false;
            auto key = SzpontDesktop::search_key(entry.name);
            auto found = std::find_if(next.begin(), next.end(), [&](const auto &e) {
                return SzpontDesktop::search_key(e.name) == key;
            });
            if (found == next.end()) next.push_back(entry);
            else if (replace) *found = entry;
            else return false;
            edit.imported.push_back(entry);
        }
        if (!in.done() || (edit.imported.empty() && (!full || edit.base.entries.empty()))) return false;
        edit.content = Launcher::Catalog::encode(next);
        Launcher::Catalog::List checked;
        return edit.content.size() <= 40960 && Launcher::Catalog::decode(edit.content, checked) && edit.current();
    }
};
} // namespace SettingsDraft
