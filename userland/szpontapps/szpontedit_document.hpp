#pragma once

#include <string>
#include <stdio.h>
#include <sys/stat.h>

namespace SzpontEdit {

enum class FileResult { Ok, Missing, Unavailable, TooLarge, Changed };
enum class StoreResult { Rejected, Conflict, SyncPending, Saved };
enum class DiskChange { Unchanged, Contents, Replaced, Deleted, Unavailable, Metadata };

struct Inspection {
    DiskChange change{DiskChange::Unchanged};
    file_version_t version {};

    bool operator==(const Inspection &other) const;
};

bool same_file(const struct stat &a, const struct stat &b);
bool same_ownership(const struct stat &a, const struct stat &b);
FileResult load_file(const std::string &path, std::string &data, struct stat &status, file_version_t &version);

// Snapshot taken before asking the user to confirm replacement.
struct Destination {
    std::string path, before;
    struct stat expected {};
    file_version_t version {};
    FileResult state;

    explicit Destination(const std::string &name);
};

struct Document {
    std::string path, saved;
    struct stat identity {};
    file_version_t version {};
    bool sync_pending{false};

    bool dirty(const std::string &text) const;
    Inspection inspect() const;
    StoreResult save(const Destination &target, const std::string &text, std::string &error);
};

} // namespace SzpontEdit
