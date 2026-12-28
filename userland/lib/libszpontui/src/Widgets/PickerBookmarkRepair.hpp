#pragma once

#include <SzpontUI/DirectoryBookmarks.hpp>
#include "PickerLocations.hpp"

namespace SzpontUI::PickerBookmarkRepair {

using DirectoryBookmarks::Entry;
using DirectoryBookmarks::Bookmarks;
using DirectoryBookmarks::same;

// SZB1 is shared with the desktop and file manager and has no label field.
// Bind picker labels to the exact path AND object, never a mutable row index.
using Labels = ProfileIO::Entries;
inline std::string key(const Entry &entry) {
    const auto &v = entry.identity;
    return std::to_string(v.filesystem) + ":" + std::to_string(v.inode) + ":" +
           std::to_string(v.generation) + entry.path;
}

inline std::string label(const Labels &labels, const Entry &entry) {
    auto it = labels.find(key(entry));
    if (it != labels.end()) return it->second;
    return entry.path == "/" ? "/" : entry.path.substr(entry.path.rfind('/') + 1);
}

// NUL pairs preserve whitespace and punctuation in directory names.
inline bool read_labels(int fd, Labels &out) {
    struct stat st{};
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || st.st_size <= 0 ||
        size_t(st.st_size) > (DirectoryBookmarks::limit + 1) * 576) return false;
    std::string data(st.st_size, '\0');
    for (size_t pos = 0; pos < data.size();) {
        auto n = read(fd, data.data() + pos, data.size() - pos);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return false;
        pos += n;
    }
    for (size_t pos = 0; pos < data.size();) {
        auto sep = data.find('\0', pos);
        if (sep == data.npos || sep == pos || sep - pos > 319) return false;
        auto end = data.find('\0', sep + 1);
        if (end == data.npos || end - sep > 256 || end == sep + 1 ||
            !out.emplace(data.substr(pos, sep - pos), data.substr(sep + 1, end - sep - 1)).second) return false;
        pos = end + 1;
    }
    return true;
}

inline std::string profile(uid_t account) { return "picker-bookmark-names-" + std::to_string(account); }

struct Repair {
    Entry source, target;

    bool valid_target() const {
        return DirectoryBookmarks::valid_bookmark(target.path) &&
               PickerLocations::directory(target.path) == target.path &&
               DirectoryBookmarks::inspect(target.path, target.identity) == DirectoryBookmarks::State::Available;
    }

    // Called under the bookmark lock. Stage the new label while retaining all
    // live keys, including the old one if publication fails or is interrupted.
    bool stage_label(uid_t account, const Bookmarks &current, std::string &error) const {
        Labels staged;
        auto result = ProfileIO::update_profile(profile(account), staged, read_labels, [&](const Labels &disk) {
            for (const auto &entry : current) {
                auto it = disk.find(key(entry));
                if (it != disk.end()) staged.insert(*it);
            }
            staged[key(target)] = label(disk, source);
            return ProfileSave::Saved;
        }, [&](FILE *out) {
            for (auto &[id, name] : staged)
                if (!fwrite(id.c_str(), id.size() + 1, 1, out) || !fwrite(name.c_str(), name.size() + 1, 1, out))
                    return false;
            return true;
        }, error);
        return result == ProfileSave::Saved;
    }

    template<class Attached>
    void apply(DirectoryBookmarks::Job &job, Attached attached) const {
        auto &error = job.error;
        auto valid = [&] { return attached() && job.account == geteuid() && valid_target(); };
        auto result = ProfileIO::update_profile("bookmarks-" + std::to_string(job.account), job.entries,
            DirectoryBookmarks::load, [&](Bookmarks &current) {
                auto it = std::find(current.begin(), current.end(), source.path);
                if (it == current.end() || !same(it->identity, source.identity)) {
                    error = picker_text("Bookmark changed elsewhere. Review it again.");
                    return ProfileSave::Conflict;
                }
                if (target.path != source.path && std::find(current.begin(), current.end(), target.path) != current.end()) {
                    error = picker_text("Destination already bookmarked.");
                    return ProfileSave::Conflict;
                }
                if (!valid()) {
                    error = picker_text("Folder changed or unavailable. Choose again.");
                    return ProfileSave::Failed;
                }
                if (!stage_label(job.account, current, error)) return ProfileSave::Failed;
                *it = target;
                job.entries = std::move(current);
                return ProfileSave::Saved;
            }, [&](FILE *out) { return DirectoryBookmarks::write_profile(out, job.entries); }, error,
            [&](const std::string &, int) { return valid(); });
        job.loaded = result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced;
        if (!job.loaded && error.empty()) error = picker_text("Cannot verify bookmark update. Refresh and retry.");
        if (result == ProfileSave::PublishedUnsynced) error = picker_text("Bookmark updated; disk sync failed.");
        if (job.loaded) for (auto &entry : job.entries)
            entry.state = DirectoryBookmarks::inspect(entry.path, entry.identity);
    }
};

} // namespace SzpontUI::PickerBookmarkRepair
