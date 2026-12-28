#pragma once
#include "Locale.hpp"

#include <string>
#include <vector>
#include <stdio.h>
#include <memory>
#include <optional>
#include <atomic>
#include <map>
#include <pthread.h>
#include <sys/stat.h>

namespace Szponter::FileOperations {

struct Source {
    std::string path;
    file_version_t version{};
};

struct PositionHit {
    size_t document{}, line{}, column{};
    std::string encoding{};
    file_version_t expected{}; // Approved source until promotion, then the published receipt.
    size_t ordinal{}; // Original report record, including gaps left by exclusions.
};

struct PositionProject {
    struct Document { Source file; file_version_t parent; };
    std::vector<Document> documents;
    std::vector<PositionHit> hits;
};

struct ManifestTransfer {
    Source base, destination, list;
    // Preview only: re-open the same list and revisit just the approved rows.
    file_version_t list_parent{};
    struct Approval {
        file_version_t version{}, parent{};
        std::string encoding, path;
    };
    std::map<size_t, Approval> reviewed;
    bool flatten{};
    // Missing directories have zero identity until created and synced.
    std::map<std::string, file_version_t> folders;
    Source staging;
    std::string publishing;
    std::map<std::string, std::string> targets;
    std::vector<bool> skipped;
    std::vector<PositionHit> hits; // Indices in the original, unfiltered batch.
};

struct DiskUsage {
    static constexpr size_t selection_limit = 4096;
    struct Branch {
        Source source;
        size_t logical{}, allocated{}, errors{};
        bool folder{}, marked{};
        file_version_t parent{};
        size_t links{};
    };
    struct Ranking {
        static constexpr size_t limit = 128;
        std::vector<Branch> rows;
        size_t count{};
        static bool larger(const Branch &a, const Branch &b, bool logical) {
            if (logical && a.logical != b.logical) return a.logical > b.logical;
            if (a.allocated != b.allocated) return a.allocated > b.allocated;
            if (a.logical != b.logical) return a.logical > b.logical;
            return a.source.path < b.source.path;
        }
    };
    Ranking largest, files;
    std::vector<Source> trashes;
    size_t logical{}, allocated{}, errors{}, mounts{}, aliases{};
    size_t available{}, total{}, before{};
    bool known{}, measured_before{};
};

struct DirectoryLevel {
    std::string name;
    file_version_t identity{}; // Empty until a missing component is published.
    bool created{}, needs_sync{};
};

struct DuplicateFile {
    Source file;
    file_version_t parent{};
    size_t size{};
    size_t reclaimable{};
    bool keep{};
};
using DuplicateGroup = std::vector<DuplicateFile>;
using DuplicateKeepers = std::shared_ptr<std::vector<Source>>;

struct Comparison {
    enum class State : unsigned { Pending, Active, Done, Skipped, Existing, Missing, Creating, NeedsSync, Created };
    struct Side {
        file_version_t version{};
        mode_t mode{};
        off_t size{};
    };
    struct Row {
        Side sides[2];
        Message status;
        bool selectable{}, selected{};
        unsigned from{}; // Source side, also for a missing directory's creation.
        bool skip{}, marked{}; // Explicit omission and transient group membership.
        State state{};
        Source publication{};
        bool reconsidered{};
    };
    Source roots[2];
    std::map<std::string, Row> rows;
    file_version_t checkpoint{};
    unsigned long boot_cookie{};
};

struct Properties {
    Source source;
    struct stat metadata{};
    std::string target;
};

enum class PropertyState { Success, Denied, Changed, Skipped, Cancelled, Failed };
struct DeletionTime {
    std::optional<time_t> epoch{};
    std::string legacy_wall{}; // Old Trash records carry no offset or zone.
};

struct PropertyEntry {
    Properties item;
    file_version_t parent{};
    Message problem, outcome;
    PropertyState state{PropertyState::Skipped};
    bool editable{};
    DeletionTime deleted{};
};

struct Document {
    Source file;
    unsigned long size{};
    time_t modified{};
};

struct TransferPlan;
struct ArchiveExtraction;
struct DocumentTemplate {
    Source file;
    file_version_t directory{};
    size_t size{};
    std::shared_ptr<const TransferPlan> project{};
    size_t files{};
};

enum class Content { Unknown, Identical, Different, Representation };

struct Conflict {
    Document incoming, existing;
    bool changed{};
    bool folders{};
    Content content{};
    std::string encoding{};
    std::vector<Message> preview{};
    bool keep_only{};
    bool reversible_move{};
};

struct RestoreTarget {
    std::string original;
    file_version_t metadata{};
    Source ancestor{};
    std::string mapped{};
    DeletionTime deleted{};
};

struct TrashItem {
    Source source;
    RestoreTarget target{};
    // Undo receipts and permanent removal plans pin both private directories.
    file_version_t files{}, info{};
    // Per-item location for recursive selections, never part of an undo receipt.
    file_version_t source_parent{};
    DuplicateKeepers keepers{};
};

std::string restore_prefix(const std::vector<TrashItem> &items);

struct Receipt;
using Receipts = std::vector<std::shared_ptr<Receipt>>;
struct Request;
struct TransferLog;

enum class TransferState { Unprocessed, FailedBeforePublication, Skipped, Published, PartialMerge };
struct TransferOutcome {
    Source source;
    std::string destination;
    TransferState state{TransferState::Unprocessed};
    int error{};
    // Independent: a move can both retain its source and fail to sync.
    bool source_retained{}, sync_failed{}, cleanup_failed{};
    std::shared_ptr<TransferPlan> pending{};
};

enum class SpaceState { None, Unavailable, Estimate, Shortage };
struct Capacity {
    SpaceState state{};
    size_t required{}, available{}, nodes{}, free_nodes{};
    size_t blocks{}, free_blocks{}, unit{};
    bool blocks_known{}, nodes_known{}, node_shortage{};
};

struct HistoryEntry {
    unsigned long id{}, revision{};
    size_t count{};
    Message label{};
    std::string rename_directory{};
    std::shared_ptr<const PositionProject> positions{};
    time_t recorded{-1};
};

enum class RecoveryAction { Resume, Sync, Clean, KeepBoth };

struct PendingTransfer {
    Source source; // Version observed at review, never inferred from a name on retry.
    std::string target;
    Message issue;
    bool selected{}, changed{}, redirectable{};
    bool split_merge{};
    std::shared_ptr<TransferPlan> replacement{};
    std::vector<Source> changed_leaves{};
    std::vector<Source> observed{};
    bool sync{}, clean{}, conflict{}, blocked{};
};

struct LinkProposal {
    Source link, target;
    file_version_t parent{}, target_parent{};
    std::string before, after;
};

struct Result {
    bool ok{false};
    int error{0};
    Message detail;
    bool conflict{false};
    bool published{false};
    bool partial{false};
    bool source_retained{false};
    bool cleanup_failed{false};
    std::vector<std::string> published_paths{};
    file_version_t emptied{};
    std::vector<Message> report{};
    file_version_t created{};
    std::string published_name{};
    bool sync_failed{};
    bool skipped{};
    bool merged{};
    Receipts receipts{};
    bool irreversible{};
    std::vector<Source> selection{};
    std::vector<std::string> rename_targets{};
    Capacity capacity{};
    Capacity second_capacity{}; // Separate destination volume (B) in a mixed sync.
    std::shared_ptr<Request> remaining{};
    std::shared_ptr<Request> review{}; // Read-only collection preview; no durable intent yet.
    std::vector<TransferOutcome> transfers{};
    unsigned long pending_move{};
    std::vector<Source> retained_folders{}; // Predicted versions after partial local moves.
    bool history_loaded{};
    std::vector<HistoryEntry> history{};
    HistoryEntry recovery{};
    std::shared_ptr<const PositionProject> positions{};
    Message session_pending{};
    bool rename_recovery{}, trash_recovery{};
    size_t removal_objects{}, reclaimable_bytes{};
    bool recovery_review{}; // Resume requires a fresh destination decision.
    bool project_recovery{};
    std::vector<PropertyEntry> properties{};
    std::vector<DocumentTemplate> templates{};
    std::shared_ptr<const TransferPlan> template_plan{};
    std::vector<DuplicateGroup> duplicates{};
    std::vector<Source> completed_duplicates{};
    std::vector<file_version_t> selection_parents{};
    std::shared_ptr<Comparison> comparison{};
    std::vector<DirectoryLevel> levels{};
    std::vector<LinkProposal> repairs{};
    std::vector<PendingTransfer> pending_transfers{};
    size_t deferred{};
    std::shared_ptr<DiskUsage> usage{};
    bool position_conflict{};
};

struct Transfer {
    file_version_t source, directory;
    bool moving;
    file_version_t replace{};
    file_version_t source_parent{};
};
struct Removal;
using RemovePlan = std::shared_ptr<Removal>;

Result inspect(Source source, Properties &out);

enum class Operation { Copy, Duplicate, Move, Rename, PreviewRename, BatchRename, Undo, CreateDirectory, DirectoryTree, CreateDocument, CreateLink, LocateLink, OpenTrash, Trash, Restore, PrepareEmpty, Empty, Measure, History, Forget, Inspect, Permissions, Resume, Rollback, Discard, ResumeRename, RollbackRename, ScanTemplates, FindDuplicates, ResumeTrash, StopTrash, Compare, Synchronize, Recompare, DiscardComparison, EstimateSync, RepairLink, FindLinks, SplitLink, ClipboardDocument, PreviewProject, PreviewLinks, RepairLinks, PreparePurge, Purge, Usage, SaveTemplate, PreviewArchive, ExtractArchive, RecoverArchive };

std::string relative_link(const std::string &link, const std::string &target);
std::string encode_path(const std::string &path);
bool decode_path(const std::string &encoded, std::string &path);
std::string trash_volume(const std::string &root);
std::vector<std::string> volume_trashes();
bool reserved_trash_path(const std::string &path);
Result validate_trash(const std::string &root, const file_version_t &files);
RestoreTarget restore_target(const std::string &root, const std::string &name, unsigned long filesystem);
enum class Phase { Scanning, Copying, Verifying, ComparingConflict, ComparingStage, Publishing, Syncing, ComparingPublished, Removing, Cleanup, Finished };
enum class Gate { Open, Cancelled, Committed };
enum class Decision { Waiting, Skip, KeepBoth, Replace, Merge, SkipIdentical };

struct Progress {
    std::atomic<Phase> phase{Phase::Scanning};
    std::atomic<Gate> gate{Gate::Open};
    std::atomic<size_t> entries{}, bytes{}, total_entries{}, total_bytes{};
    std::atomic<size_t> verified_entries{}, verified_bytes{}, verify_entries{}, verify_bytes{};
    std::atomic<size_t> item{}, conflict_item{};
    std::atomic<SpaceState> space{};
    std::atomic<size_t> required{}, available{};
    std::atomic<size_t> nodes{}, free_nodes{};
    std::atomic<bool> nodes_known{}, blocks_known{};
    Capacity capacity{}; // Worker snapshot for the final report.
    // Worker-only, reset for each staging tree. Byte progress stays logical.
    size_t sparse_block{};
    bool staged_holes{};
    std::atomic<size_t> count{}; // Recovery discovers the batch on the worker.
    std::atomic<bool> stop{};
    std::atomic<Decision> decision{Decision::Waiting};
    // Published by conflict_item; immutable until the UI answers via decision.
    Conflict conflict{};
    bool skip_identical{}; // Worker only; never persisted as consent on resume.
    // Worker-only journal, independent of per-item result aggregation.
    Receipts journal{};
    TransferLog *log{}; // Worker only, owned by the locked journal.
    bool irreversible{};

    bool cancelled() const { return gate == Gate::Cancelled; }
    bool commit() {
        Gate expected = Gate::Open;
        return gate.compare_exchange_strong(expected, Gate::Committed) || expected == Gate::Committed;
    }
};

struct Request {
    Operation operation;
    std::string source, destination;
    file_version_t version{}, directory{};
    RemovePlan plan{};
    std::vector<Source> sources{};
    std::vector<TrashItem> items{};
    std::string name{}; // Single component except for DirectoryTree.
    bool snapshot_sources{}; // URI-only copies: pin all versions before the first transfer.
    std::vector<std::string> rename_targets{}; // Frozen, ordered paths from PreviewRename.
    std::string trash_root{};
    std::string link_text{}; // Exact text shown in the preview.
    std::string previous_link{}; // RepairLink: unmodified readlink bytes.
    file_version_t target_parent{};
    // One slot per remaining source, including unstarted items without a plan.
    std::vector<std::shared_ptr<TransferPlan>> resume{};
    std::vector<std::string> protected_sources{};
    bool can_redirect{}, redirected{};
    bool preserve_conflicts{};
    HistoryEntry history_entry{};
    std::vector<PropertyEntry> properties{};
    mode_t permission_mask{}, permission_values{};
    DocumentTemplate document_template{}; // Empty path selects a blank document.
    std::shared_ptr<const TransferPlan> template_plan{}; // Confirmation of the reviewed selection.
    Source keeper{}; // Other name when splitting a hard link.
    DuplicateKeepers keepers{}; // Checked inside the epoch of each Trash publication.
    // Ordered with sources on admission. Recovery uses the journal's pinned parents.
    std::vector<file_version_t> source_parents{};
    std::vector<DirectoryLevel> levels{}; // DirectoryTree: empty for preview, frozen plan for execution.
    std::shared_ptr<Comparison> comparison{};
    file_version_t compared_parent{}; // Source parent for comparison-bound copies.
    file_version_t target_version{}; // Zero means absent at comparison time.
    bool skip_active{}; // Explicit confirmation to retire just the interrupted copy.
    unsigned long clipboard_owner{};
    std::shared_ptr<const std::string> clipboard_bytes{};
    bool clipboard_png{};
    std::string old_prefix{};
    std::vector<LinkProposal> repairs{};
    std::vector<std::shared_ptr<TransferPlan>> planned{}; // Ordered, approved source snapshots.
    std::vector<bool> held{}; // Whole roots retained for a later admission.
    struct BranchRow { std::string suffix; bool disclosure{}, selected{}; };
    std::vector<BranchRow> branch_rows{};
    std::map<std::string, bool> expanded{}, included{};
    size_t review_focus{};
    std::shared_ptr<ManifestTransfer> manifest{};
    std::vector<PendingTransfer> pending_transfers{};
    RecoveryAction recovery_action{RecoveryAction::Resume};
    Source restore_base{};
    std::shared_ptr<ArchiveExtraction> archive{};
    bool preview_restore{};
    std::shared_ptr<DiskUsage> usage{};
    bool creating() const { return operation == Operation::CreateDirectory || operation == Operation::DirectoryTree ||
                                  operation == Operation::CreateDocument || operation == Operation::CreateLink ||
                                  operation == Operation::ClipboardDocument; }
};

// Reopen a completed plan for navigation. Caller owns the returned descriptor.
int open_directory_tree(const Request &request);

// One joinable job per window. Request data and results change hands at start/join.
class Executor {
public:
    Executor() = default;
    ~Executor();
    Executor(const Executor &) = delete;
    Executor &operator=(const Executor &) = delete;
    int start(Request request);
    bool active() const { return active_; }
    bool creating() const { return active_ && request_.creating(); }
    const Progress &progress() const { return progress_; }
    void cancel();
    void resolve(Decision decision) { progress_.decision = decision; }
    std::string conflict_name(size_t item) const;
    Result join(RemovePlan &plan);

private:
    static void *run(void *self);
    pthread_t worker_{};
    bool active_{};
    Request request_{};
    Progress progress_;
    Result result_;
};

} // namespace Szponter::FileOperations
