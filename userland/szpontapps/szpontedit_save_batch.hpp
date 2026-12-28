#pragma once

#include "szpontedit_document.hpp"

namespace SzpontEdit {

// Only the I/O thread touches the lease and manifest. The GUI owns the
// snapshots during startup review, then transfers them to individual tabs.
struct SaveBatch {
    static constexpr size_t budget = 32 * 1024 * 1024;
    static constexpr size_t manifest_limit = budget + session_limit * 10240;
    static size_t recovery_cost(const Document &doc, const Buffer &buffer);
    struct Allowance {
        size_t remaining{budget}, count{};
        bool take(size_t cost) {
            if (cost > remaining || count >= session_limit) return false;
            remaining -= cost;
            ++count;
            return true;
        }
    };
    struct Results {
        size_t saved{}, copies{}, skipped{}, resolved{};
        void published(bool copy) {
            if (copy) ++copies;
            else ++saved;
        }
        std::string summary() const;
    };
    enum class State { Pending, Saved, Changed, Unavailable, Skipped };
    enum class Choice { Skip, Resume, Recreate, Split, Copy, Review, Keep, Recheck };
    struct Record {
        SessionBase target{};
        unsigned long inode{}, revision{}, text{}, metadata{}, encoding{}, ending{}, length{};
        unsigned long saved{}, skipped{}, copy{};
        char session[14]{};
    };
    struct Entry {
        Record record{};
        size_t cost{}; // In memory only; recomputed on recovery.
        std::optional<uint64_t> output_bytes; // Serialized size of the pinned draft, not its journal image.
        std::string path;
        // The two rolling recovery slots can both advance while another
        // tab is being saved. Keep the accepted revision independently.
        std::string image, destination;
        file_version_t parent{}, staged{};
        bool uncertain{}, fork_draft{};
        bool recreation{}; // Journal intent, never permission to resume.
        bool can_recreate{};
        bool splitting{}, can_split{}; // Only Choice::Split authorizes publication in this run.
        bool recheck{}; // Another name was split, even if this is now the last link.
        // Picker tokens are valid only for this run. Recovery must ask again.
        std::optional<SzpontUI::FilePicker::SaveTarget> selection;
        std::string problem;
        State state{State::Pending};
        Choice choice{Choice::Skip};
        std::shared_ptr<RecoveryStore> store;
        std::shared_ptr<const Document> base;
        std::unique_ptr<Recovery> draft;
        std::string copy_name, copy_problem;
        bool included{};
    };
    std::vector<Entry> entries;
    bool needs_review{};
    bool committed{}, failed{};
    int lock{-1};
    std::shared_ptr<Directory> directory;
    file_version_t lease{}, expected{};
    ProfileWrite pending;
    SaveIssue issue;
    bool acquired{};
    std::string rescue_folder, capacity;
    file_version_t rescue_parent{};
    bool ready_to_copy{}, rescue_only{}, portable{};
    void rescue(FileJob &job);
    bool confirm_creation(Entry &entry, const Buffer &buffer, std::string &error);

    SaveBatch() = default;
    SaveBatch(const SaveBatch &) = delete;
    ~SaveBatch();
    bool acquire(bool loading, std::string &error);
    bool write(std::string &error, bool clear = false);
    void inspect();
    void prepare(std::string &error);
    void preflight();
    void select(std::string &error);
    bool bind_revision(FileJob &job);
    void recheck_aliases(const Entry &published);
    void complete(FileJob &job);
    bool stage_creation(FileJob &job, const Publication &attempt, std::string &error);
};

} // namespace SzpontEdit
