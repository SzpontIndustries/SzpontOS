/* Account-local deleted drafts.
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#pragma once

#include "szpontcalc_portable.hpp"
#include <ctime>

namespace CalcDocument {

// The directory itself is the persistent index. Each deleted-TIME-ID-DRAFT
// entry owns the original snapshot inode. One guarded sibling rename commits
// both the index and the payload, even when there is no space for a copy.
class DraftArchive {
public:
    struct Entry {
        Target file;
        time_t removed;
        std::string original;
    };
    enum class Operation { Archive, Restore, Independent, Erase };

    std::string list(std::vector<Entry> &entries) {
        if (!Draft::directory(path_, parent_)) return "Cannot access the recovery folder.";
        lock_ = Descriptor(open(path_.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
        file_version_t id{};
        if (lock_.fd < 0 || flock(lock_.fd, LOCK_EX | LOCK_NB) || fversion(lock_.fd, &id) || !same(id, parent_))
            return "Draft archive busy or changed. Retry.";
        parent_ = id;
        auto dir = opendir(path_.c_str());
        if (!dir) return failure(errno);
        entries.clear();
        bytes_ = 0;
        std::string error;
        for (;;) {
            errno = 0;
            auto item = readdir(dir);
            if (!item) {
                if (errno) error = failure(errno);
                break;
            }
            std::string name = item->d_name;
            if (name.compare(0, 8, "deleted-")) continue;
            auto first = name.find('-', 8);
            auto last = name.rfind('-');
            if (first == name.npos || first <= 8 || first > 19 || last <= first + 1 || last + 1 == name.size() ||
                name.find_first_not_of("0123456789", 8) != first ||
                name.find_first_not_of("0123456789", first + 1) != last ||
                name.find_first_not_of("0123456789", last + 1) != name.npos) continue;
            Target file{path_ + "/" + name, parent_, std::nullopt};
            struct stat st{};
            file_version_t version{};
            if (entries.size() >= limit || lstat(file.path.c_str(), &st) || !S_ISREG(st.st_mode) ||
                st.st_size < 0 || static_cast<size_t>(st.st_size) > budget - bytes_ ||
                szpont_lversion(file.path.c_str(), &version)) {
                error = "Cannot verify the deleted draft index.";
                break;
            }
            file.version = version;
            bytes_ += st.st_size;
            entries.push_back({std::move(file), std::strtol(name.c_str() + 8, nullptr, 10),
                               path_ + "/draft-" + name.substr(last + 1)});
        }
        if (closedir(dir) || !stable()) return "Recovery folder changed. Retry.";
        std::sort(entries.begin(), entries.end(), [](const Entry &a, const Entry &b) {
            return a.removed > b.removed;
        });
        return error;
    }

    std::string change(const Target &file, Operation op, const Target &active) {
        std::vector<Entry> entries;
        auto error = list(entries);
        if (!error.empty()) return error;
        auto found = std::find_if(entries.begin(), entries.end(), [&](const Entry &entry) {
            return same_binding(file, entry.file);
        });
        Draft lease;
        Snapshot snapshot;
        std::string raw;
        if ((op == Operation::Archive ? !Draft::owns_path(file) : found == entries.end()) ||
            !lease.acquire(file, snapshot, &raw)) return "Draft changed or in use. Refresh Drafts.";
        if (op == Operation::Erase)
            return lease.discard() ? "" : "Deletion could not be confirmed. Refresh Drafts.";
        if (op == Operation::Independent) {
            Portable::detach(snapshot);
            Draft copy;
            return copy.store(snapshot) ? "" : "Could not confirm the new draft. Archived original kept.";
        }

        std::string destination;
        if (op == Operation::Archive) {
            if (entries.size() >= limit || raw.size() > budget - bytes_)
                return "Archive full (32 drafts / 32 MiB). Restore or permanently delete an entry first.";
            unsigned long nonce;
            auto now = std::time(nullptr);
            if (now < 0 || getentropy(&nonce, sizeof(nonce))) return "Cannot create archive entry.";
            destination = path_ + "/deleted-" + std::to_string(now) + "-" + std::to_string(nonce) +
                          file.path.substr(file.path.rfind('-'));
        } else {
            destination = found->original;
            if (snapshot.target.version) {
                auto conflicts = [&](const Target &other) {
                    return other.path == snapshot.target.path ||
                           (other.version && same(*other.version, *snapshot.target.version));
                };
                const char *conflict = "Worksheet already open or drafted. Use New draft for an independent copy.";
                if (conflicts(active)) return conflict;
                std::vector<Target> drafts;
                if (!Draft::scan(drafts)) return "Cannot check existing drafts.";
                // Include leased checkpoints in other instances, without taking ownership.
                for (auto &other : drafts) {
                    Snapshot candidate;
                    std::string bytes;
                    if (!read_sheet(other, bytes, max_snapshot_bytes).empty() || !candidate.decode(bytes))
                        return "Cannot verify another draft. Retry or use New draft.";
                    if (conflicts(candidate.target)) return conflict;
                }
            }
        }
        auto epoch = szpont_tree_epoch();
        if (!stable()) return "Recovery folder changed. Retry.";
        // Null expected destination means create only, never replace a newer draft.
        if (szpont_publish_sibling(file.path.c_str(), destination.c_str(), &*file.version, nullptr, &parent_, epoch))
            return failure(errno);
        return fsync(lock_.fd) ? "Draft moved but folder sync failed. Refresh Drafts." : "";
    }

private:
    static constexpr size_t limit = 32, budget = 32 * max_bytes;
    std::string path_;
    Descriptor lock_{-1};
    file_version_t parent_{};
    size_t bytes_{};

    bool stable() const {
        file_version_t id{};
        return !szpont_lversion(path_.c_str(), &id) && same(id, parent_) && id.changes == parent_.changes;
    }
};
} // namespace CalcDocument
