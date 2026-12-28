#pragma once

#include "settings_regional_transfer.hpp"
#include "settings_shell_transfer.hpp"

namespace SettingsTransfer::Named {
inline constexpr std::string_view marker = "ContainsSessionPresets/1\n";
inline constexpr auto changed = "Session presets changed or unavailable. Refresh the preview.";

// Keep the length-delimited native record intact, including binary preferences.
// Recovery must not require a connected display or probe executables named
// by an untrusted backup.
struct Policy {
    using Record = std::string;
    static constexpr auto bound = SettingsPresets::named_limit;
    static constexpr auto collection = SettingsPresets::Store::Collection::Session;
    static constexpr auto journal = "/.session-import";
    static constexpr uint64_t magic = 0x31534552505a53ULL;
    static constexpr auto stale = changed;
    static constexpr auto full = "Preset limit reached.";

    static const Record &encode(const Record &bytes) { return bytes; }
    static bool parse_record(const Record &bytes, Record &out) {
        SettingsPresets::Draft draft;
        if (draft.decode_record(bytes) || !SzpontUI::PinIntent::valid_id(draft.look.theme) ||
            draft.term.shell.empty() || draft.term.shell.front() != '/') return false;
        out = bytes;
        return true;
    }
    // A local undo may restore a custom shell even after it was uninstalled.
    // Portable input can only reference a recognized shell on this account.
    static unsigned unavailable(const Record &bytes, bool local) {
        if (local) return 0;
        SettingsPresets::Draft draft;
        if (draft.decode_record(bytes)) return 1;
        if (!Shell::id(draft.term.shell).empty()) return !SzpontTerminal::shell_available(draft.term.shell);
        auto allowed = SzpontTerminal::installed_shells();
        return std::find(allowed.begin(), allowed.end(), draft.term.shell) == allowed.end();
    }
    static constexpr auto decode = parse_record;
};

using Transfer = Regions::LibraryTransfer<Policy>;
using Section = Transfer::Section;
using Library = Transfer::Library;
using Snapshot = Transfer::Snapshot;
using Plan = Transfer::Plan;
inline constexpr auto open_store = Transfer::open_store;
inline constexpr auto append = Transfer::append;
inline constexpr auto consume = Transfer::consume;
inline constexpr size_t limit = marker.size() + Transfer::limit;

// Rebind a staged preference only through the current account's locked store.
// A renamed or replaced preset requires an explicit draft conflict decision.
inline bool preference_source(const std::string &name, const file_version_t &version, bool editor,
                              const std::string &desired, std::string &path) {
    SettingsPresets::Store store;
    SzpontSession::FileSnapshot file;
    SettingsPresets::Draft source;
    if (!open_store(store, false) || !store.read(name, file) || !file.matches(version) ||
        source.decode_record(file.data)) return false;
    if (editor ? (!source.editor || *source.editor != desired) :
                 (!source.viewer || Viewer::bytes(*source.viewer) != desired)) return false;
    path = file.path;
    return true;
}
} // namespace SettingsTransfer::Named
