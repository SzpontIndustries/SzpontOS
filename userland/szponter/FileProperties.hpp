#pragma once

#include "FileOperations.hpp"
#include "AccountCalendar.hpp"

namespace Szponter {

using FileOperations::PropertyEntry;

inline Message deletion_label(const FileOperations::DeletionTime &deleted, const AccountCalendar &calendar) {
    if (deleted.epoch) return tr("Deleted: ", "Usunięto: ") + calendar.display(*deleted.epoch);
    if (!deleted.legacy_wall.empty())
        return tr("Deleted (original local time): ", "Usunięto (pierwotny czas lokalny): ") + deleted.legacy_wall;
    return {};
}

inline void property_dates(std::vector<Message> &lines, const PropertyEntry &entry, const AccountCalendar &calendar) {
    const auto &st = entry.item.metadata;
    lines.push_back(tr("Last access: ", "Ostatni dostęp: ") + calendar.display(st.st_atime));
    lines.push_back(tr("Modified: ", "Modyfikacja: ") + calendar.display(st.st_mtime));
    lines.push_back(tr("Metadata changed: ", "Zmiana metadanych: ") + calendar.display(st.st_ctime));
    auto deleted = deletion_label(entry.deleted, calendar);
    if (!deleted.empty()) lines.push_back(std::move(deleted));
}

struct PermissionEdit {
    mode_t common{}, mixed{}, mask{}, values{};
    size_t eligible{};

    void reset(const std::vector<PropertyEntry> &entries) {
        *this = {};
        for (const auto &entry : entries) {
            if (!entry.editable) continue;
            mode_t rights = entry.item.metadata.st_mode & 0777;
            if (!eligible++) common = rights;
            mixed |= common ^ rights;
        }
        values = common;
    }

    void cycle(mode_t bit) {
        // Mixed → grant → revoke → keep each original value.
        if (mixed & bit) {
            if (!(mask & bit)) { mask |= bit; values |= bit; }
            else if (values & bit) values &= ~bit;
            else mask &= ~bit;
        } else {
            mask ^= bit;
            values ^= bit;
        }
    }

    void freeze(FileOperations::Request &request) const {
        request.permission_mask = mask & 0777;
        request.permission_values = values & request.permission_mask;
    }
};

} // namespace Szponter
