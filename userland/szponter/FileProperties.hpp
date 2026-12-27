#pragma once

#include "FileOperations.hpp"
#include <cerrno>
#include <set>
#include <tuple>
#include <unistd.h>

namespace Szponter {

struct PropertyEntry {
    FileOperations::Properties item;
    std::string problem, outcome;
    bool editable{}, denied{};

    void read(bool protected_path) {
        // inspect may advance the revision, but never adopts a different object.
        auto result = FileOperations::inspect(item.source, item);
        editable = denied = false;
        problem.clear();
        const auto &st = item.metadata;
        if (!result.ok) {
            item.metadata = {};
            problem = result.detail;
            denied = result.error == EPERM || result.error == EACCES;
        } else if (S_ISLNK(st.st_mode)) problem = "Dowiązanie i jego cel pozostaną bez zmian.";
        else if (protected_path || (!S_ISREG(st.st_mode) && !S_ISDIR(st.st_mode)))
            problem = "Tylko podgląd: wpis chroniony lub specjalny.";
        else if (!item.source.version.filesystem) problem = "Tylko podgląd: brak weryfikacji wersji.";
        else if (geteuid() && geteuid() != st.st_uid) {
            denied = true;
            problem = "Odmowa dostępu: wpis ma innego właściciela.";
        } else editable = true;
    }
};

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

    template<class Protected>
    std::string apply(std::vector<PropertyEntry> &entries, Protected protected_path) const {
        size_t saved = 0, denied = 0, failed = 0, skipped = 0;
        std::set<std::tuple<unsigned long, unsigned long, unsigned long>> written;
        // Descendants precede parents so revoking traversal doesn't block their edits.
        for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
            auto &entry = *it;
            auto &item = entry.item;
            const auto &source = item.source;
            const auto &v = source.version;
            auto key = std::make_tuple(v.filesystem, v.inode, v.generation);
            mode_t old = item.metadata.st_mode & 0777;
            mode_t next = (old & ~mask) | (values & mask);
            if (entry.denied) { ++denied; entry.outcome = "Odmowa dostępu"; }
            else if (!item.metadata.st_mode) { ++failed; entry.outcome = entry.problem; }
            else if (!entry.editable || protected_path(source.path) || next == old) {
                ++skipped;
                entry.outcome = "Bez zmian";
            } else if (written.count(key)) {
                ++skipped;
                entry.outcome = "Wspólny i-węzeł — zapisano raz";
            } else {
                auto result = FileOperations::change_permissions(item, next);
                if (result.ok) {
                    written.insert(key);
                    ++saved;
                    entry.outcome = "Zapisano i sprawdzono prawa";
                } else {
                    if (result.error == EPERM || result.error == EACCES) ++denied;
                    else ++failed;
                    entry.outcome = result.detail;
                }
            }
        }
        for (auto &entry : entries) entry.read(protected_path(entry.item.source.path));
        return std::string(saved && (failed || denied) ? "Częściowe powodzenie. " : "") +
               "Zapisano: " + std::to_string(saved) + " · odmowy: " + std::to_string(denied) +
               " · błędy: " + std::to_string(failed) + " · pominięto: " + std::to_string(skipped);
    }
};

} // namespace Szponter
