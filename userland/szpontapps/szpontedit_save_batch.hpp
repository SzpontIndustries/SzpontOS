#pragma once

#include "szpontedit_document.hpp"

namespace SzpontEdit {

// Only the I/O thread touches the lease and manifest. The GUI owns the
// snapshots during startup review, then transfers them to individual tabs.
struct SaveBatch {
    static constexpr size_t budget = 32 * 1024 * 1024;
    enum class State { Pending, Saved, Changed, Unavailable, Skipped };
    enum class Choice { Skip, Resume, Copy, Review };
    struct Record {
        SessionBase target{};
        unsigned long inode{}, revision{}, text{}, metadata{}, encoding{}, ending{}, length{};
        unsigned long saved{}, skipped{}, copy{};
        char session[14]{};
    };
    struct Entry {
        Record record{};
        std::string path;
        // Picker tokens are valid only for this run. Recovery must ask again.
        std::optional<SzpontUI::FilePicker::SaveTarget> selection;
        std::string problem;
        State state{State::Pending};
        Choice choice{Choice::Skip};
        std::shared_ptr<RecoveryStore> store;
        std::shared_ptr<const Document> base;
        std::unique_ptr<Recovery> draft;
    };
    std::vector<Entry> entries;
    bool needs_review{};
    int lock{-1};
    std::shared_ptr<Directory> directory;
    file_version_t lease{}, expected{};
    ProfileWrite pending;

    SaveBatch() = default;
    SaveBatch(const SaveBatch &) = delete;
    ~SaveBatch();
    bool acquire(bool loading, std::string &error);
    bool write(std::string &error, bool clear = false);
    void inspect();
    void prepare(std::string &error);
    void preflight();
    void select(std::string &error);
    void complete(FileJob &job);
};

} // namespace SzpontEdit
