#pragma once

#include "settings_backup_snapshot.hpp"
#include "settings_draft_recovery.hpp"

namespace SettingsBackup {
using SettingsPresets::Draft;
enum class Difference { Same, Changed, Absent, Remap, Conflict };
inline constexpr const char *states[] = {"Identical", "Changed", "Unavailable", "Reassign resource", "Draft conflict"};
inline constexpr size_t desktop = SettingsPresets::Count;
inline constexpr size_t shell = desktop + 1;

// Use the same stable field identifiers as draft recovery. Appearance and
// desktop share a file; the shell is independent of terminal preferences.
inline size_t group(const SettingsPresets::Field &field) {
    std::string_view key = field.label;
    if (key == "Shell (new tabs)") return shell;
    if (key == "Taskbar alignment" || key == "Panel height" || key == "Custom pins" || key == "Pinned applications")
        return desktop;
    return field.section;
}

struct Comparison {
    static Difference format(const SettingsTransfer::Calc::Snapshot &base,
                             const SettingsTransfer::Calc::Section &incoming, size_t i) {
        if (!incoming.contains(i)) return Difference::Absent;
        if (base.values[i] == incoming.values[i]) return Difference::Same;
        return base.values[i] ? Difference::Conflict : Difference::Changed;
    }

    static Difference pin(const SettingsTransfer::DocumentPins::Plan::Row &row) {
        if (!row.target || row.verify) return Difference::Remap;
        if (row.position_conflict || (row.previous && row.previous->label != row.target->label)) return Difference::Conflict;
        return row.previous ? Difference::Same : Difference::Changed;
    }
    Revisions revisions;
    Draft account, source;
    SettingsTransfer::Mime::Registry::Choices associations;
    std::vector<SzpontUI::DisplayMode> saved_modes;
    bool display_readable{};
    bool identical_image{};

    // Imported images get random private names. Compare content before
    // deciding whether to propose another copy of the current wallpaper.
    void compare_image(const SettingsTransfer::Wallpaper::Snapshot &image) {
        const auto &path = account.look.wallpaper;
        if (!image || path.empty() || path.front() != '/') return;
        int fd = open(path.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        if (fd < 0) return;
        file_version_t version{};
        struct stat st{};
        const auto &bytes = image->bytes;
        bool same = !fversion(fd, &version) && !fstat(fd, &st) && S_ISREG(st.st_mode) && st.st_size == off_t(bytes.size());
        char block[8192];
        for (size_t offset = 0; same && offset < bytes.size();) {
            auto count = read(fd, block, std::min(sizeof(block), bytes.size() - offset));
            if (count < 0 && errno == EINTR) continue;
            if (count <= 0 || memcmp(block, bytes.data() + offset, count)) same = false;
            else offset += count;
        }
        close(fd);
        if (same && settings_matches(path.c_str(), &version)) {
            revisions.versions.emplace(path, version);
            identical_image = true;
        }
    }

    // Refresh only untouched fields. Divergent edits must go through the
    // ordinary Apply conflict resolver before changing their baseline.
    bool rebase(const Draft &base, Draft &pending) const {
        auto old = base.fields(), local = pending.fields(), disk = account.fields();
        for (size_t i = 0; i < disk.size(); ++i) {
            if (old[i].value == disk[i].value) continue;
            if (local[i].value != old[i].value && local[i].value != disk[i].value) return false;
            local[i].value = disk[i].value;
        }
        return !pending.decode_record(SettingsDraft::preset(local));
    }

    std::array<Difference, shell + 1> classify(const Draft &pending, const Draft &target) const {
        std::array<Difference, shell + 1> result{};
        auto disk = account.fields(), local = pending.fields(), incoming = target.fields();
        for (size_t i = 0; i < disk.size(); ++i) {
            if (disk[i].value == incoming[i].value) continue;
            auto &state = result[group(disk[i])];
            if (local[i].value != disk[i].value && local[i].value != incoming[i].value) state = Difference::Conflict;
            else if (state == Difference::Same) state = Difference::Changed;
        }
        return result;
    }

    // A selected section can also contain unrelated edits. Never revert a
    // field that the backup leaves identical to the reviewed account.
    bool preserve(const Draft &pending, Draft &target) const {
        auto disk = account.fields(), local = pending.fields(), incoming = target.fields();
        bool pins_changed = account.look.has_pinned_apps != target.look.has_pinned_apps ||
                            account.look.pinned_apps != target.look.pinned_apps;
        for (size_t i = 0; i < disk.size(); ++i) {
            std::string_view key = disk[i].label;
            if (pins_changed && (key == "Custom pins" || key == "Pinned applications")) continue;
            if (disk[i].value == incoming[i].value) incoming[i].value = local[i].value;
        }
        return !target.decode_record(SettingsDraft::preset(incoming));
    }
};
} // namespace SettingsBackup
