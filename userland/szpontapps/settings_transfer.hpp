#pragma once

#include "settings_presets.hpp"
#include "settings_mime_transfer.hpp"
#include "settings_display_transfer.hpp"
#include "settings_directories_transfer.hpp"
#include "settings_wallpaper_transfer.hpp"
#include "settings_startup_transfer.hpp"
#include "settings_shell_transfer.hpp"
#include "settings_viewer_transfer.hpp"
#include "settings_editor_transfer.hpp"
#include "settings_workspaces_transfer.hpp"
#include "settings_shortcuts_transfer.hpp"
#include "settings_picker_transfer.hpp"
#include "settings_regional_transfer.hpp"
#include "settings_presets_transfer.hpp"
#include "settings_document_pins_transfer.hpp"
#include "settings_calc_transfer.hpp"
#include "settings_bookmarks_transfer.hpp"
#include "settings_placement_transfer.hpp"
#include "settings_clipboard_transfer.hpp"
#include "settings_search_transfer.hpp"

namespace SettingsTransfer {
namespace AppSearch {
// A picker may stay open while Szponter changes its catalog. Keep marks
// tied to the reviewed snapshot, never to positions in a later read.
struct FileExport {
    Snapshot reviewed;
    std::set<std::string> selected;

    bool load() {
        selected.clear();
        return reviewed.capture(Files) && !reviewed.files.empty();
    }

    bool export_to(Sections &out) const {
        if (selected.empty() || !reviewed.matches()) return false;
        auto subset = reviewed;
        for (auto it = subset.files.begin(); it != subset.files.end();) {
            if (selected.count(it->first)) ++it;
            else it = subset.files.erase(it);
        }
        return subset.files.size() == selected.size() && subset.export_to(Files, out);
    }
};

// Resolve once at preview. The transaction verifies this exact directory
// again at staging, publication and commit, never silently rebinding it.
inline void resolve_home_folders(Edit &edit) {
    for (auto &row : edit.rows) {
        Directory folder{row.suggested(), {}};
        if (inspect(folder.path, folder.identity)) row.mapped = std::move(folder);
    }
}
} // namespace AppSearch

using SettingsPresets::Draft;
inline constexpr auto header = SzpontDesktop::XdgRegistry::settings_header;
inline constexpr const char *invalid = "Invalid or unsupported settings backup.";
// Declare the optional sensitive section before the preset so losing the
// entire section at a file boundary cannot look like an intentional omission.
inline constexpr std::string_view with_snippets = "ContainsClipboardPins\n";
inline constexpr std::string_view with_launcher = "ContainsLauncherSearches\n";
inline constexpr size_t limit = Calc::limit + DocumentPins::limit + Named::limit + Regions::limit + Picker::limit + AppSearch::limit + Launcher::limit + with_launcher.size() + header.size() + SettingsPresets::limit + Screen::limit + Directories::limit +
                                Startup::limit + Shell::limit + Mime::limit + Wallpaper::limit + Viewer::limit + Bindings::limit + Bindings::marker.size() +
                                Workspaces::limit + Editor::limit + Bookmarks::limit + Placement::limit + Snippets::limit + with_snippets.size();

inline bool artwork(const std::string &path) {
    return path == "auto" || path == "/usr/share/artwork/szpont-dark.png" ||
           path == "/usr/share/artwork/szpont-light.png" || path == "/usr/share/artwork/wallpaper.jpg";
}

// V1 wraps the checksummed, fixed-size field list of SzpontPreset/1. Reserve
// two slots instead of transferring an executable or a personal image path.
inline std::string encode(Draft draft, const Mime::Registry::Choices &choices = {},
                          const std::optional<Screen::Layout> &screen = {},
                          const std::optional<Directories::Locations> &dirs = {}, std::string_view image = {},
                          const Startup::Choices &startup = {}, bool include_shell = true,
                          const Viewer::Section &viewer = {}, const Workspaces::Section &workspaces = {},
                          const Editor::Section &editor = {}, const Bookmarks::Section &bookmarks = {},
                          const Placement::Section &rules = {}, const Snippets::Section &snippets = {},
                          const Launcher::Section &launcher = {}, const AppSearch::Sections &catalogs = {},
                          const Bindings::Section &bindings = {}, const Picker::Section &sets = {},
                          const Regions::Section &regions = {}, const Named::Section &named = {},
                          const DocumentPins::Section &documents = {}, const Calc::Section &calc = {}) {
    if (image.size() > Wallpaper::max_bytes) return {};
    auto shell = include_shell ? Shell::encode(draft.term.shell) : std::string{};
    draft.term.shell = "/bin/sh";
    // The checksummed /+ marker makes truncation at the section boundary
    // distinguishable from a legacy backup that intentionally kept local art.
    if (!image.empty()) draft.look.wallpaper = "/+";
    else if (!artwork(draft.look.wallpaper)) draft.look.wallpaper = "/-";
    auto section = Mime::encode(choices);
    if (!choices.empty() && section.empty()) return {};
    auto apps = Startup::encode(startup);
    if (!startup.empty() && apps.empty()) return {};
    auto display = screen ? screen->encode() : std::string{};
    if (screen && display.empty()) return {};
    auto locations = dirs ? Directories::encode(*dirs) : std::string{};
    if (dirs && locations.empty()) return {};
    std::string bytes(header);
    if (!snippets.empty()) bytes += with_snippets;
    if (launcher) bytes += with_launcher;
    for (auto app : AppSearch::apps) if (catalogs[app]) bytes += AppSearch::markers[app];
    if (bindings) bytes += Bindings::marker;
    if (sets) bytes += Picker::marker;
    if (regions) bytes += Regions::marker;
    if (named) bytes += Named::marker;
    if (documents) bytes += DocumentPins::with_positions(*documents) ? DocumentPins::positioned : DocumentPins::marker;
    if (calc) bytes += Calc::marker;
    bytes += draft.encode();
    bytes.reserve(bytes.size() + image.size() + 64 + display.size() + locations.size() + apps.size() + shell.size() + section.size());
    if (!image.empty() && !Wallpaper::append(bytes, image)) return {};
    if (viewer) {
        auto record = Viewer::bytes(*viewer);
        if (record.empty()) return {};
        bytes += Viewer::header;
        bytes += record;
    }
    if (workspaces) {
        auto encoded = Workspaces::encode(*workspaces);
        if (encoded.empty()) return {};
        bytes += encoded;
    }
    if (editor) {
        auto record = Editor::bytes(*editor);
        if (record.empty()) return {};
        bytes += Editor::header;
        bytes += record;
    }
    if (bookmarks) {
        auto encoded = Bookmarks::encode(*bookmarks);
        if (encoded.empty()) return {};
        bytes += encoded;
    }
    if (rules) {
        auto encoded = Placement::encode(*rules);
        if (encoded.empty()) return {};
        bytes += encoded;
    }
    if (!snippets.empty()) {
        auto encoded = Snippets::encode(snippets);
        if (encoded.empty()) return {};
        bytes += encoded;
    }
    if (launcher) bytes += Launcher::encode(launcher);
    for (auto app : AppSearch::apps) if (catalogs[app] && !AppSearch::append(bytes, app, *catalogs[app])) return {};
    if (bindings) {
        auto encoded = Bindings::encode(*bindings);
        if (encoded.empty()) return {};
        bytes += encoded;
    }
    if (sets && !Picker::append(bytes, *sets)) return {};
    if (regions && !Regions::append(bytes, *regions)) return {};
    if (named && !Named::append(bytes, *named)) return {};
    if (documents && !DocumentPins::append(bytes, *documents)) return {};
    if (calc && !Calc::append(bytes, calc)) return {};
    bytes += display + locations + apps + shell + section;
    return bytes;
}

inline bool unpack(const std::string &bytes, std::string &payload, Mime::Registry::Choices &choices,
                   std::optional<Screen::Layout> *screen = nullptr,
                   std::optional<Directories::Locations> *dirs = nullptr,
                   std::string_view *image = nullptr, Startup::Choices *startup = nullptr, std::string *shell = nullptr,
                   Viewer::Section *viewer = nullptr, Workspaces::Section *workspaces = nullptr,
                   Editor::Section *editor = nullptr, Bookmarks::Section *bookmarks = nullptr,
                   Placement::Section *rules = nullptr, Snippets::Section *snippets = nullptr, Launcher::Section *launcher = nullptr,
                   AppSearch::Sections *catalogs = nullptr, Bindings::Section *bindings = nullptr, Picker::Section *sets = nullptr,
                   Regions::Section *regions = nullptr, Named::Section *named = nullptr,
                   DocumentPins::Section *documents = nullptr, Calc::Section *calc = nullptr) {
    if (bytes.size() > limit || bytes.compare(0, header.size(), header)) return false;
    size_t pos = header.size();
    bool declared = !bytes.compare(pos, with_snippets.size(), with_snippets);
    if (declared) pos += with_snippets.size();
    bool searches = !bytes.compare(pos, with_launcher.size(), with_launcher);
    if (searches) pos += with_launcher.size();
    AppSearch::Sections records;
    for (auto app : AppSearch::apps) {
        auto marker = AppSearch::markers[app];
        if (!bytes.compare(pos, marker.size(), marker)) {
            records[app].emplace();
            pos += marker.size();
        }
    }
    bool has_keys = !bytes.compare(pos, Bindings::marker.size(), Bindings::marker);
    if (has_keys) pos += Bindings::marker.size();
    bool has_sets = !bytes.compare(pos, Picker::marker.size(), Picker::marker);
    if (has_sets) pos += Picker::marker.size();
    bool has_regions = !bytes.compare(pos, Regions::marker.size(), Regions::marker);
    if (has_regions) pos += Regions::marker.size();
    bool has_named = !bytes.compare(pos, Named::marker.size(), Named::marker);
    if (has_named) pos += Named::marker.size();
    bool positions = !bytes.compare(pos, DocumentPins::positioned.size(), DocumentPins::positioned);
    bool has_documents = positions || !bytes.compare(pos, DocumentPins::marker.size(), DocumentPins::marker);
    if (has_documents) pos += positions ? DocumentPins::positioned.size() : DocumentPins::marker.size();
    bool has_calc = !bytes.compare(pos, Calc::marker.size(), Calc::marker);
    if (has_calc) pos += Calc::marker.size();
    Calc::Section formats;
    DocumentPins::Section pins;
    Named::Section presets;
    Regions::Section library;
    Picker::Section collections;
    Bindings::Section keys;
    size_t start = pos;
    for (int i = 0; i < 30; ++i) {
        pos = bytes.find('\n', pos);
        if (pos == bytes.npos || pos >= start + SettingsPresets::limit) return false;
        ++pos;
    }
    payload = bytes.substr(start, pos - start);
    std::vector<std::string> lines;
    // Check the reserved slots before the preset validator can probe a shell.
    if (!SettingsPresets::parse_fields(payload, lines) || lines[28] != "/bin/sh" ||
        (lines[13] != "/-" && lines[13] != "/+" && !artwork(lines[13])) || !SzpontUI::PinIntent::valid_id(lines[10]))
        return false;
    auto tail = std::string_view(bytes).substr(pos);
    std::optional<Screen::Layout> mode;
    std::optional<Directories::Locations> locations;
    std::string_view data;
    if (lines[13] == "/+" && !Wallpaper::consume(tail, data)) return false;
    Startup::Choices apps;
    std::string name;
    Viewer::Section defaults;
    Workspaces::Section desks;
    Editor::Section preferences;
    Bookmarks::Section places;
    Placement::Section assignments;
    Snippets::Section texts;
    Launcher::Section queries;
    if (!Viewer::consume(tail, defaults) || !Workspaces::consume(tail, desks) || !Editor::consume(tail, preferences) ||
        !Bookmarks::consume(tail, places) || !Placement::consume(tail, assignments) ||
        !Snippets::consume(tail, texts) || (declared != !texts.empty()) ||
        !Launcher::consume(tail, queries) || searches != bool(queries) ||
        !AppSearch::consume(tail, records) || (has_keys && !Bindings::consume(tail, keys)) ||
        (has_sets && !Picker::consume(tail, collections)) ||
        (has_regions && !Regions::consume(tail, library)) ||
        (has_named && !Named::consume(tail, presets)) ||
        (has_documents && !DocumentPins::consume(tail, pins, positions)) ||
        (has_calc && !Calc::consume(tail, formats)) ||
        !Screen::consume(tail, mode) || !Directories::consume(tail, locations) ||
        !Startup::consume(tail, apps) || !Shell::consume(tail, name) || !Mime::decode(tail, choices)) return false;
    if (bindings) *bindings = std::move(keys);
    if (sets) *sets = std::move(collections);
    if (regions) *regions = std::move(library);
    if (named) *named = std::move(presets);
    if (documents) *documents = std::move(pins);
    if (calc) *calc = formats;
    if (launcher) *launcher = std::move(queries);
    if (catalogs) *catalogs = std::move(records);
    if (snippets) *snippets = std::move(texts);
    if (bookmarks) *bookmarks = std::move(places);
    if (rules) *rules = std::move(assignments);
    if (editor) *editor = std::move(preferences);
    if (viewer) *viewer = defaults;
    if (workspaces) *workspaces = std::move(desks);
    if (shell) *shell = std::move(name);
    if (startup) *startup = std::move(apps);
    if (image) *image = data;
    if (dirs) *dirs = std::move(locations);
    if (screen) *screen = std::move(mode);
    return true;
}

inline const char *decode(const std::string &bytes, const Draft &local, Draft &out,
                          Mime::Registry::Choices *mime = nullptr, std::optional<Screen::Layout> *screen = nullptr,
                          std::optional<Directories::Locations> *dirs = nullptr,
                          Wallpaper::Snapshot *image = nullptr, Startup::Choices *startup = nullptr,
                          std::string *shell = nullptr, Viewer::Section *viewer = nullptr, Workspaces::Section *workspaces = nullptr,
                          Editor::Section *editor = nullptr, Bookmarks::Section *bookmarks = nullptr,
                          Placement::Section *rules = nullptr, Snippets::Section *snippets = nullptr, Launcher::Section *launcher = nullptr,
                          AppSearch::Sections *catalogs = nullptr, Bindings::Section *bindings = nullptr, Picker::Section *sets = nullptr,
                          Regions::Section *regions = nullptr, Named::Section *named = nullptr,
                          DocumentPins::Section *documents = nullptr, bool review = false, Calc::Section *calc = nullptr) {
    std::string payload;
    Mime::Registry::Choices choices;
    std::string_view data;
    if (!unpack(bytes, payload, choices, screen, dirs, &data, startup, shell, viewer, workspaces, editor, bookmarks, rules, snippets, launcher, catalogs, bindings, sets, regions, named, documents, calc)) return invalid;
    // Review validates the wire format independently of installed resources.
    // Retain the omitted wallpaper marker until the account snapshot is known.
    if (auto error = review ? out.decode_record(payload) : out.decode(payload))
        return error == SettingsPresets::invalid ? invalid : error;
    out.term.shell = local.term.shell;
    if (image) image->reset();
    if (!data.empty() && !Wallpaper::decode(data, image)) return invalid;
    if (!review && (out.look.wallpaper == "/-" || !data.empty())) out.look.wallpaper = local.look.wallpaper;
    if (mime) *mime = std::move(choices);
    return nullptr;
}

// A present, empty library is an undo point for the first import. Never
// accept a legacy (absent) section as an equivalent checkpoint.
inline std::string regional_checkpoint(const Draft &prior, const Regions::Library &library) {
    auto bytes = encode(prior, {}, {}, {}, {}, {}, false, {}, {}, {}, {}, {}, {}, {}, {}, {}, {}, library);
    Draft checked;
    Regions::Section restored;
    if (decode(bytes, prior, checked, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr,
               nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, nullptr, &restored) ||
        !restored || *restored != library) return {};
    return bytes;
}

inline void copy_desktop(SzpontUI::Appearance &to, const SzpontUI::Appearance &from) {
    to.taskbar_align = from.taskbar_align;
    to.panel_height = from.panel_height;
    to.has_pinned_apps = from.has_pinned_apps;
    to.pinned_apps = from.pinned_apps;
}
} // namespace SettingsTransfer
