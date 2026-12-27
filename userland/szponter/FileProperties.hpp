#pragma once

#include "FileOperations.hpp"

namespace Szponter {

using FileOperations::PropertyEntry;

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
