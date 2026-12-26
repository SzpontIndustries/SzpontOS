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
    bool recovered{false};

    bool dirty(const std::string &text) const;
    Inspection inspect() const;
    StoreResult save(const Destination &target, const std::string &text, std::string &error);
};

struct Recovery {
    Document document;
    std::string text;
};

class RecoveryStore {
public:
    RecoveryStore() = default;
    RecoveryStore(const RecoveryStore &) = delete;
    RecoveryStore &operator=(const RecoveryStore &) = delete;
    ~RecoveryStore();
    bool publish(const Document &document, const std::string &text, std::string &error);
    bool remove(std::string &error);
    bool claim(Recovery &recovery, std::string &error);
private:
    bool prepare(std::string &error);
    std::string directory_, file_;
    int fd_{-1};
    unsigned long sequence_{0};
};

} // namespace SzpontEdit
