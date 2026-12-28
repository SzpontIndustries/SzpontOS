#pragma once

#include "settings_transfer.hpp"
#include "AutostartSchedule.hpp"
#include <SzpontUI/Widgets/Controls.hpp>

namespace SettingsBackup {
struct Selection {
    bool mime{}, screen{}, dirs{}, wallpaper{}, startup{}, shell{}, editor{}, viewer{}, workspaces{}, bookmarks{}, rules{};
    bool snippets{}, queries{}, scope{}, files{}, terminal{}, keys{}, sets{}, regions{}, named{}, documents{};
    std::vector<bool> snippet_marks, query_marks, document_marks;
    bool positions{};
    uint64_t calc_mask{};
    std::set<std::string> file_marks, set_marks, region_marks, named_marks;
    std::map<std::string, bool> skipped_rules;
};

struct Revisions {
    std::map<std::string, file_version_t> versions;

    bool observe(const std::string &path) {
        if (path.empty()) return false;
        auto [it, inserted] = versions.try_emplace(path);
        return inserted ? !session_probe_name(path.c_str(), &it->second) : settings_matches(path.c_str(), &it->second);
    }

    bool stable() const {
        auto epoch = szpont_tree_epoch();
        for (const auto &[path, version] : versions)
            if (!settings_matches(path.c_str(), &version)) return false;
        return epoch == szpont_tree_epoch();
    }
};

// Only the capture worker builds this object. After handoff, publication
// consumes the wire image, never the sources (which may since have changed).
struct Snapshot : Revisions {
    Selection selected;
    file_version_t wallpaper_version{}; // Opened image, possibly reached through a symlink.
    std::string bytes;
    SzpontUI::FilePicker::SaveRequirements requirements;

    bool capture_documents(const SettingsTransfer::DocumentPins::Snapshot &reviewed,
                           SettingsTransfer::DocumentPins::Section &out) {
        const auto &marks = selected.document_marks;
        if (marks.size() != reviewed.pins.entries.size() || !reviewed.matches()) return false;
        for (size_t i = 0; i < marks.size(); ++i) {
            if (!marks[i]) continue;
            const auto &entry = reviewed.pins.entries[i];
            auto current = SettingsTransfer::DocumentPins::Pins::inspect(entry.file.path);
            if (current && current->matches(entry) && !observe(entry.file.path)) return false;
        }
        out = reviewed.portable(&marks, selected.positions);
        return !out->empty() && reviewed.matches();
    }

    static bool capture_catalogs(const SettingsTransfer::AppSearch::FileExport *files, bool terminal,
                                 SettingsTransfer::AppSearch::Sections &out) {
        namespace Search = SettingsTransfer::AppSearch;
        Search::Snapshot current;
        if (terminal && (!current.capture(Search::Terminal) || !current.export_to(Search::Terminal, out))) return false;
        return !files || files->export_to(out);
    }

    static bool capture_searches(const SettingsTransfer::Launcher::Snapshot *reviewed,
                                 const std::vector<bool> &marks, bool scope, SettingsTransfer::Launcher::Section &out) {
        if (reviewed && !reviewed->export_to(out, &marks)) return false;
        if (!scope) return true;
        SettingsTransfer::Launcher::Snapshot current;
        if (!current.capture(false, true)) return false;
        out.scope = current.scope;
        return !reviewed || reviewed->matches();
    }

    static bool capture_snippets(const SettingsTransfer::Snippets::Snapshot &reviewed,
                                 const std::vector<bool> &selected, SettingsTransfer::Snippets::Section &out) {
        SettingsTransfer::Snippets::Snapshot current;
        if (selected.size() != reviewed.entries.size() || !current.capture() || !reviewed.matches() ||
            current.entries != reviewed.entries) return false;
        out.clear();
        for (size_t i = 0; i < selected.size(); ++i)
            if (selected[i]) out.push_back(std::move(current.entries[i]));
        return !out.empty();
    }

    static bool capture_bookmarks(const SettingsTransfer::Bookmarks::Mapping &map,
                                  SettingsTransfer::Bookmarks::Section &section) {
        SettingsTransfer::Bookmarks::Snapshot saved;
        return saved.capture() && saved.export_to(map, section);
    }

    template<class Policy>
    static bool capture_library(const typename SettingsTransfer::Regions::LibraryTransfer<Policy>::Snapshot &reviewed,
                                const std::set<std::string> &selected,
                                typename SettingsTransfer::Regions::LibraryTransfer<Policy>::Section &section) {
        using Transfer = SettingsTransfer::Regions::LibraryTransfer<Policy>;
        SettingsPresets::Store store;
        if (selected.empty() || !Transfer::open_store(store, false) ||
            !store.current(reviewed.directory)) return false;
        typename Transfer::Library captured;
        for (const auto &name : selected) {
            auto it = reviewed.files.find(name);
            SzpontSession::FileSnapshot file;
            if (it == reviewed.files.end() || !store.read(name, file) || !file.matches(it->second.base) ||
                file.data != it->second.data || !Policy::decode(file.data, captured[name])) return false;
        }
        if (!reviewed.matches()) return false;
        section = std::move(captured);
        return true;
    }

    static constexpr auto capture_regions = capture_library<SettingsTransfer::Regions::RegionalPolicy>;
    static constexpr auto capture_presets = capture_library<SettingsTransfer::Named::Policy>;

    static bool capture_sets(const SettingsTransfer::Picker::Snapshot &reviewed, const std::set<std::string> &selected,
                             SettingsTransfer::Picker::Section &section) {
        if (selected.empty() || !reviewed.matches()) return false;
        section.emplace();
        for (const auto &name : selected) {
            auto it = reviewed.profile.sets.find(name);
            if (it == reviewed.profile.sets.end()) return false;
            section->sets.insert(*it);
        }
        return true;
    }

    static bool capture_shortcuts(SettingsTransfer::Bindings::Section &section) {
        SettingsTransfer::Bindings::Snapshot saved;
        if (!saved.capture()) return false;
        section = std::move(saved.profile);
        return true;
    }

    static bool capture_workspaces(SettingsTransfer::Workspaces::Section &section) {
        SettingsTransfer::Workspaces::Snapshot saved;
        if (!saved.capture()) return false;
        section = saved.values();
        return true;
    }

    bool observe_startup() {
        // Include absent roots, so a newly created override or new application
        // cannot slip between enumeration and the final version check.
        int error = 0;
        auto entries = SzpontDesktop::XdgRegistry::autostart_entries(error, [&](const std::string &root) {
            return observe(root) && observe(root + '/' + SzpontDesktop::AutostartProfile::filename);
        });
        if (error) return false;
        for (const auto &entry : entries) {
            if (!observe(entry.app.desktop_file)) return false;
            if (entry.user && !entry.system.desktop_file.empty() && !observe(entry.system.desktop_file)) return false;
        }
        return true;
    }

    bool observe_profiles(const SzpontSession::SettingsJournal &journal) {
        const auto &s = selected;
        const auto root = SzpontUI::ProfileIO::profile_directory();
        return observe(journal.path(0)) && observe(journal.path(1)) && observe(journal.path(2)) &&
            observe(journal.path(SETTINGS_DESKTOP)) && observe("/etc/szpontdesktop.conf") && observe(journal.path(SETTINGS_XDG)) &&
            (!s.mime || observe(journal.path(3))) && (!(s.dirs || s.bookmarks) || observe(journal.path(SETTINGS_DIRS))) &&
            (!s.screen || observe(std::string(getenv("HOME")) + "/.szpontos-display")) &&
            (!s.viewer || observe(SettingsTransfer::Viewer::path())) &&
            (!s.editor || observe(SettingsTransfer::Editor::root() + "/preferences")) &&
            (!s.workspaces || observe(SettingsTransfer::Workspaces::Snapshot::account_path())) &&
            (!s.bookmarks || observe(root + '/' + SettingsTransfer::Bookmarks::name() + ".conf")) &&
            (!s.rules || (observe(root + "/window-placement.conf") && observe(root + "/window-placement-pending.conf"))) &&
            (!s.keys || observe(root + '/' + SzpontDesktop::Shortcuts::name(false) + ".conf")) &&
            (!s.scope || observe(journal.path(SETTINGS_SCOPE))) && (!s.terminal || observe(journal.path(SETTINGS_TERMINAL_SEARCHES))) &&
            (!s.snippets || observe(journal.path(SETTINGS_CLIPBOARD))) && (!s.queries || observe(journal.path(SETTINGS_SEARCHES))) &&
            (!s.files || observe(journal.path(SETTINGS_SZPONTER_SEARCHES))) && (!s.startup || observe_startup());
    }
};
} // namespace SettingsBackup
