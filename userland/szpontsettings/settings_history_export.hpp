#pragma once

#include "settings_restore_points.hpp"

namespace SettingsHistory {
// Only the selection and version cross the file picker. Re-read that exact
// point on Save rather than keeping an image or private paths in UI state.
struct Export {
    enum Part { Associations, StartupApps, ShellId, ViewerDefaults, EditorDefaults, Desktops, Display, Folders, Background, Places, Rules, Searches, Scope, FileSearches, TermSearches, Shortcuts, Collections, RegionalLibrary, LauncherPins, Positions, Formats, Count };
    static constexpr const char *labels[] = {
        "Export document associations", "Export startup apps", "Export shell preference",
        "Export SzpontView defaults", "Export SzpontEdit defaults", "Export workspaces", "Export display mode", "Export user folders", "Wallpaper",
        "Export directory bookmarks", "Export workspace rules", "Desktop searches", "Default launcher scope",
        "Szponter searches", "Szponterm searches", "Export keyboard shortcuts", "Export document sets", "Export regional profiles",
        "Export pinned documents and folders", "Include pin positions", "SzpontCalc exchange profiles"
    };
    Entry point;
    std::array<bool, Count> available{}, selected{};
    std::vector<std::string> preset_names;
    std::set<std::string> selected_presets;
    bool preset_row(int i) const { return i >= Count && size_t(i - Count) < preset_names.size(); }
    std::vector<std::string> missing_types;
    bool local_wallpaper{}, private_names{};

    const char *omission(size_t part) const {
        if (part == ShellId || (part == Desktops && private_names)) return "Skipped: local only";
        if (part == Background && local_wallpaper) return "Skipped: image not stored";
        return "Skipped: not in point";
    }

    const char *read(std::string *output = nullptr) {
        using namespace SettingsTransfer;
        FileSnapshot file;
        Local local;
        {
            Store store;
            if (!store.open_history(point.named())) return unavailable;
            if (!store.read_point(point, file, local)) return SettingsHistory::invalid;
        }
        // Import substitutes the recipient's wallpaper and shell. Unpack the
        // wire fields directly instead, preserving absence and embedded art.
        Draft core;
        std::string payload;
        Mime::Registry::Choices apps;
        std::optional<Screen::Layout> screen;
        std::optional<Directories::Locations> dirs;
        std::string_view image;
        Startup::Choices startup;
        Editor::Section editor;
        Viewer::Section viewer;
        Workspaces::Section workspaces;
        Bookmarks::Section bookmarks;
        Placement::Section rules;
        Launcher::Section searches;
        AppSearch::Sections catalogs;
        Bindings::Section keys;
        Picker::Section sets;
        Regions::Section regions;
        Named::Section named;
        DocumentPins::Section documents;
        Calc::Section calc;
        if (!unpack(file.data, payload, apps, &screen, &dirs, &image, &startup, nullptr, &viewer, &workspaces, &editor, &bookmarks, &rules, nullptr, &searches, &catalogs, &keys, &sets, &regions, &named, &documents, &calc))
            return SettingsHistory::invalid;
        if (auto error = core.decode(payload)) return error;
        local_wallpaper = !local.wallpaper.empty();
        if (local_wallpaper && core.look.wallpaper != "/-") return SettingsHistory::invalid;
        private_names = false;
        if (workspaces) for (const auto &name : workspaces->names)
            if (name.find('/') != name.npos) private_names = true;
        available = {!apps.empty(), !startup.empty(), !Shell::id(local.shell).empty(), bool(viewer), bool(editor),
                     workspaces && !private_names, bool(screen), bool(dirs), !image.empty() || artwork(core.look.wallpaper), bool(bookmarks), bool(rules),
                      bool(searches.catalog), !searches.scope.empty(), bool(catalogs[AppSearch::Files]), bool(catalogs[AppSearch::Terminal]), bool(keys), sets && !sets->sets.empty(), regions && !regions->empty(),
                      documents && !documents->empty(), documents && DocumentPins::with_positions(*documents), bool(calc)};
        if (!output) {
            preset_names.clear();
            selected_presets.clear();
            if (named) for (const auto &[name, record] : *named) preset_names.push_back(name);
            selected = available;
            selected[Searches] = false; // Queries may contain private text.
            selected[Collections] = false;
            selected[RegionalLibrary] = false;
            selected[LauncherPins] = false;
            selected[Positions] = selected[Formats] = false;
            selected[FileSearches] = selected[TermSearches] = false;
            missing_types.clear();
            for (const auto &type : Mime::Registry::document_types())
                if (!apps.empty() && !apps.count(type)) missing_types.push_back(type);
            return nullptr;
        }
        for (size_t i = 0; i < Count; ++i)
            if (selected[i] && !available[i]) return SettingsHistory::invalid;
        if (!selected[Associations]) apps.clear();
        if (!selected[StartupApps]) startup.clear();
        if (!selected[EditorDefaults]) editor.reset();
        if (!selected[ViewerDefaults]) viewer.reset();
        if (!selected[Desktops]) workspaces.reset();
        if (!selected[Display]) screen.reset();
        if (!selected[Folders]) dirs.reset();
        if (!selected[Places]) bookmarks.reset();
        if (!selected[Searches]) searches.catalog.reset();
        if (!selected[Scope]) searches.scope.clear();
        if (!selected[FileSearches]) catalogs[AppSearch::Files].reset();
        if (!selected[TermSearches]) catalogs[AppSearch::Terminal].reset();
        if (!selected[Rules]) rules.reset();
        if (!selected[Shortcuts]) keys.reset();
        if (!selected[Collections]) sets.reset();
        if (!selected[RegionalLibrary]) regions.reset();
        if (!selected[LauncherPins]) documents.reset();
        if (documents && !selected[Positions]) for (auto &r : *documents) {
            r.has_positions = false;
            r.line = r.column = 0;
            r.encoding.clear();
        }
        if (!selected[Formats]) calc = {};
        if (selected_presets.empty()) named.reset();
        else {
            if (!named) return SettingsHistory::invalid;
            for (auto it = named->begin(); it != named->end();) {
                if (!selected_presets.count(it->first)) it = named->erase(it);
                else ++it;
            }
            if (named->size() != selected_presets.size()) return SettingsHistory::invalid;
        }
        if (!selected[Background]) {
            core.look.wallpaper = "/-";
            image = {};
        }
        if (selected[ShellId]) core.term.shell = local.shell;
        *output = SettingsTransfer::encode(core, apps, screen, dirs, image, startup, selected[ShellId], viewer, workspaces, editor, bookmarks, rules, {}, searches, catalogs, keys, sets, regions, named, documents, calc);
        return output->empty() ? SettingsHistory::invalid : nullptr;
    }
};
} // namespace SettingsHistory
