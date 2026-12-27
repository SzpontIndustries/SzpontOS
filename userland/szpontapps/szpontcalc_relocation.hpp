/* SzpontCalc worksheet relocation
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_recovery.hpp"
#include "szpontcalc_watch.hpp"

namespace CalcDocument {

struct Locations {
    std::vector<Target> matches;
    std::string status;
};

// Only inspect metadata in the original directory. Multiple hard links are
// separate choices; a partial search must never imply a unique match.
inline Locations locate(const Target &source) {
    Locations result;
    auto path = folder(source.path);
    file_version_t parent{};
    if (!source.version || szpont_lversion(path.c_str(), &parent) || !same(parent, source.parent))
        return {{}, "Original folder missing or replaced"};
    auto dir = opendir(path.c_str());
    if (!dir) return {{}, "Cannot search original folder"};
    if (path != "/") path += '/';
    result.status = "Search limit reached · use Locate for other files";
    for (size_t i = 0; i < 512 && result.matches.size() < 16; ++i) {
        errno = 0;
        auto entry = readdir(dir);
        if (!entry) {
            result.status = errno ? "Folder search incomplete" : result.matches.empty() ?
                "Original not found in this folder" : "Select the new name";
            break;
        }
        std::string name = entry->d_name;
        if (name == "." || name == ".." || !SzpontUI::Utf8::valid(name)) continue;
        auto candidate = path + name;
        file_version_t version{};
        if (candidate == source.path || szpont_lversion(candidate.c_str(), &version) ||
            !same(version, *source.version)) continue;
        result.matches.push_back({std::move(candidate), parent, version});
    }
    closedir(dir);
    return result;
}

enum class Relation { Original, Modified, Copy, Unrelated };

inline Relation classify(const Snapshot &local, const Snapshot &disk, bool corrected) {
    if (same(*local.target.version, *disk.target.version))
        return local.target.version->changes == disk.target.version->changes &&
               (!local.base || local.base == disk.base) ? Relation::Original : Relation::Modified;
    // A matching name or a few common calculations do not establish identity.
    if (local.base && local.base == disk.base && !corrected) return Relation::Copy;
    return Relation::Unrelated;
}
} // namespace CalcDocument
