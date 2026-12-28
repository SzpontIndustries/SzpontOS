#pragma once

#include <SzpontUI/Widgets/TextArea.hpp>
#include <SzpontUI/Widgets/Controls.hpp>
#include <string>
#include <array>
#include <atomic>
#include <memory>
#include <map>
#include <optional>
#include <utility>
#include <deque>
#include <list>
#include <vector>
#include <pthread.h>
#include <stdio.h>
#include <sys/stat.h>

namespace SzpontEdit {
inline constexpr size_t session_limit = 512;

enum class FileResult { Ok, Missing, Unavailable, TooLarge, Changed };
enum class StoreResult { Rejected, Unrepresentable, NotPublished, Conflict, MultipleLinks, InspectPending, SyncPending, SyncedEarlier, Saved };
enum class SavePhase { Stage, FileSync, Recovery, Archive, Batch, PrepareSync, Publish, FolderSync };
// Independent of the failing I/O: the queue journal may fail after a durable save.
enum class PublicationState { Unpublished, Prepared, Uncertain, SyncPending, Durable };
struct SaveIssue {
    int cause{};
    SavePhase phase{SavePhase::Stage};
    std::string directory;
    file_version_t volume{}; // Directory token includes the filesystem and mount generation.
    size_t needed{};
    PublicationState publication{PublicationState::Unpublished};
    bool exhausted() const;
    bool protected_destination() const;
    bool recoverable() const { return exhausted() || protected_destination() || publication == PublicationState::SyncPending; }
    bool attached_folder() const;
    void account(SavePhase step, int code, size_t bytes);
    std::string capacity() const;
};
enum class DiskChange { Unchanged, Contents, Replaced, Deleted, Unavailable, Metadata, Folder };

struct Inspection {
    DiskChange change{DiskChange::Unchanged};
    file_version_t version {};

    bool operator==(const Inspection &other) const;
};

bool same_file(const struct stat &a, const struct stat &b);
bool same_ownership(const struct stat &a, const struct stat &b);
struct Directory;
struct ParentInfo {
    struct stat identity{};
    unsigned long type{}, volume{};
    void capture(int fd);
};
FileResult load_file(const std::string &path, std::string &data, struct stat &status, file_version_t &version,
                     file_version_t &parent, const SzpontUI::FilePicker::OpenFile *picked = nullptr,
                     ParentInfo *parent_info = nullptr);

// Snapshot taken before asking the user to confirm replacement.
struct Destination {
    std::string path, before;
    struct stat expected {};
    file_version_t parent {};
    file_version_t version {};
    FileResult state{FileResult::Unavailable};
    int read_error{};

    Destination() = default;
    explicit Destination(const std::string &name);
};

enum class Encoding { Utf8, Utf8Bom, Utf16LE, Utf16BE, Windows1250, Iso88592, Utf16RawLE, Utf16RawBE };
inline bool raw_utf16(Encoding kind) {
    return kind == Encoding::Utf16RawLE || kind == Encoding::Utf16RawBE;
}
inline bool little_utf16(Encoding kind) {
    return kind == Encoding::Utf16LE || kind == Encoding::Utf16RawLE;
}
const char *encoding_name(Encoding encoding);
inline bool single_byte(Encoding encoding) {
    return encoding == Encoding::Windows1250 || encoding == Encoding::Iso88592;
}

struct Indentation {
    // TextArea's display stops are independent of the inferred nesting step.
    static constexpr size_t stop = 4;
    size_t spaces{}, tabs{}, mixed{}, step{stop};
    size_t to_spaces{}, to_tabs{};
    std::string description() const;
};

struct LayoutEdit {
    std::vector<SzpontUI::TextArea::Match> ranges;
    SzpontUI::TextArea::Replacement replacement;
};

struct CleanupOptions {
    bool selection{}, trim{true}, blanks{true}, final_break{true};
};

struct CleanupPreview {
    struct Trim { uint32_t line, spaces, tabs; };
    std::vector<Trim> trims;
    size_t removed_lines{};
    char added_break{};
    std::string error;
    size_t count() const { return trims.size() + removed_lines + (added_break != 0); }
    LayoutEdit edit;
};

struct Buffer {
    // One tag per logical newline, independent of UTF-8 byte offsets.
    static constexpr char lf = 'L', crlf = 'W', cr = 'C';
    std::string text, endings;
    char preferred{lf};
    Encoding encoding{Encoding::Utf8};
    bool converted{false}; // Explicit conversion since the last disk baseline.

    bool decode(std::string_view bytes, Encoding interpretation = Encoding::Utf8);
    bool valid_edit(std::string &error) const;
    bool serialize(std::string &bytes, std::string &error, bool *unrepresentable = nullptr,
                   bool continuation = false, bool report_all = false) const;
    void convert_format(Encoding target, char ending);
    std::optional<uint64_t> serialized_size(std::string &error, bool *unrepresentable = nullptr,
                                            bool continuation = false) const;
    std::string format() const;
    std::string metadata() const;
    void restore_metadata(std::string_view data);
    void edit(const SzpontUI::TextArea::Change &change);
    Indentation indentation(const SzpontUI::TextArea::ViewState &view) const;
    bool reindent(const SzpontUI::TextArea::ViewState &view, bool tabs, LayoutEdit &edit, std::string &error) const;
    CleanupPreview cleanup(const SzpontUI::TextArea::ViewState &view, CleanupOptions options) const;
};

struct EditorPreferences {
    bool wrap{}, numbers{};
    Encoding encoding{Encoding::Utf8}; // UTF-16 always carries its byte order mark.
    char ending{Buffer::lf};
    // Stable profile indices; older four-field profiles default to Off.
    static constexpr int delays[] = {0, 5, 15, 30, 60, 120};
    unsigned autosave{};
    int idle_seconds() const { return delays[autosave]; }
};

enum class RecoveryState { Ready, Unpublished, InspectPending, SyncPending, Conflict };

struct ProfileWrite {
    RecoveryState state{RecoveryState::Ready};
    file_version_t folder{}, previous{}, staged{}, published{}, owner{}, journal{};
    std::string temporary, bytes;
    bool attempted{}, sync_file{};
};

struct Publication {
    Destination target;
    std::string temporary, contents;
    struct stat written{};
    file_version_t staged{};
    Buffer submitted;
    std::optional<ProfileWrite> archive{};
    unsigned long boot{};
    Encoding previous{Encoding::Utf8};
    bool archived{};
    // A guarded missing target is a recreation; an existing one is a link split.
    std::optional<struct stat> guarded_parent{};
    bool splits_link() const { return guarded_parent && target.state == FileResult::Ok; }
    bool recreates() const { return guarded_parent && target.state == FileResult::Missing; }
};

struct PageMark {
    size_t offset{}, line{}, column{}, logical{}, number{};
};

using PreviewPosition = std::pair<size_t, size_t>; // Zero-based line and display column.
struct ExportProgress {
    enum State { Running, Cancelled, Publishing };
    std::atomic<State> state{Running};
};

struct RangeExport : ExportProgress {
    PreviewPosition first, end; // Half-open, like a TextArea selection.
    bool utf8{};
    std::atomic<size_t> bytes{};
    std::atomic<size_t> scanned{};
    std::atomic_bool verifying{};
};

struct Preview {
    PageMark first, next;
    // Sparse checkpoints, independent of the currently displayed page.
    std::vector<PageMark> index{{}};
    size_t stride{1};
};

class RecoveryStore;
struct FileJob;
struct DraftOrigin;
struct Document {
    std::optional<Preview> preview;
    // saved is always the exact disk snapshot used for conflict checks.
    std::string path, saved;
    Buffer baseline;
    struct stat identity {};
    ParentInfo parent_info{};
    file_version_t parent {};
    file_version_t version {};
    bool sync_pending{false};
    // After a failed rename, even a newer revision must wait for an
    // independent directory barrier before another replacement is allowed.
    bool publication_barrier{false};
    bool recovered{false};
    std::shared_ptr<const Publication> unresolved;
    std::shared_ptr<const DraftOrigin> draft_origin{};

    bool dirty(const Buffer &buffer) const;
    bool can_autosave() const;
    bool can_split(const Destination &disk) const;
    bool can_recreate(const Inspection &disk) const {
        return disk.change == DiskChange::Deleted && !path.empty() && !preview && !unresolved && !sync_pending;
    }
    bool same_identity(const Document &other) const;
    Inspection inspect() const;
    Inspection follow_move(const Document &source, const file_version_t &destination_parent,
                           const SzpontUI::FilePicker::OpenFile *picked, std::string &error);
    StoreResult save(const Destination &target, const Buffer &buffer, std::string &error,
                     RecoveryStore &store, bool rescue, bool split_link, FileJob &job,
                     bool recreate = false);
};

struct SessionBase {
    file_version_t version{}, parent{};
    unsigned long device{}, inode{}, mode{}, uid{}, gid{}, links{}, hash{};
    // Everything before boot is the SZEDTAB2 record prefix.
    unsigned long boot{}, folder_inode{}, folder_mode{}, folder_uid{}, folder_gid{};
    timespec modified{}, changed{};
    unsigned long type{}, volume{};

    static SessionBase capture(const Document &document);
    bool same_object(const SessionBase &other) const;
    DiskChange compare(const Document &document) const;
    bool matches_snapshot(const Document &document) const;
};

struct DraftOrigin {
    std::string path;
    SessionBase base;
};

enum class Resolution : unsigned char { Automatic, Pending, Local, Disk, Both };

struct ConflictReview {
    static constexpr size_t limit = 2048;
    struct Versions {
        file_version_t base{}, disk{};
        unsigned long path{}, original{}, local{}, external{};
    } versions;
    struct Part {
        unsigned long content{};
        uint32_t first[3]{}, last[3]{};
        Resolution choice{};
        // Former RA padding. Zero means a legacy, exact-snapshot-only key.
        std::array<unsigned char, 7> context{};
    };
    std::vector<Part> parts;
    size_t active{};
};

struct Recovery {
    bool nano{};
    size_t line{}, column{};
    std::shared_ptr<const ConflictReview> review;
    Document document;
    Buffer buffer;
    // Only present for a divergent version of the original file in its
    // original directory. Never advance the snapshot baseline on claim.
    std::unique_ptr<Document> disk;
    std::string detached_path;
    StoreResult publication{StoreResult::InspectPending};

    void detach();
};

struct SavedVersion {
    std::string path, format;
    time_t archived{};
    size_t bytes{}, chain{}, record{};
    unsigned long identity{};
    bool restorable{};
};

struct FileJob;
class RecoveryStore {
public:
    static bool stage_version(const Destination &target, const Document &successor, Encoding previous, ProfileWrite &write);
    static bool versions(FileJob &job);
    RecoveryStore() = default;
    RecoveryStore(const RecoveryStore &) = delete;
    RecoveryStore &operator=(const RecoveryStore &) = delete;
    ~RecoveryStore();
    bool publish(const Document &document, const Buffer &buffer, std::string &error);
    bool checkpoint(const Document &document, const Buffer &buffer, std::string &error);
    bool stage_nano(FileJob &job);
    bool read_nano(Buffer &buffer, size_t &line, size_t &column, std::string &error);
    bool nano_current() const;
    bool nano_emergency() const { return emergency_.filesystem != 0; }
    void set_review(std::shared_ptr<const ConflictReview> review) { review_ = std::move(review); }
    void moved(const std::shared_ptr<const Document> &before, const std::shared_ptr<Document> &after);
    bool current_intent() const;
    bool remove(std::string &error);
    RecoveryState state() const { return state_; }
    bool claim(Recovery &recovery, std::string &error, const Document *requested = nullptr,
               bool require_identity = false, const SessionBase *session = nullptr,
               const std::string &only = {}, unsigned long inode = 0);
    std::string session_name() const { return file_.substr(file_.rfind('/') + 1); }
    unsigned long session_inode() const { return lease_.inode; }
private:
    enum class Mutation { Publish, DropSlot, DropLease };
    struct Pending {
        Mutation action;
        unsigned slot;
        unsigned long sequence, checksum;
        file_version_t directory, lease, previous, staged;
        bool applied{}, synced{}, needs_file_sync{};
    };
    std::optional<Pending> pending_;
    // Worker-side submission survives snapshots queued before the GUI has
    // received the Save completion (including a display disconnect).
    std::shared_ptr<const Publication> submission_;
    std::shared_ptr<const ConflictReview> review_;
    std::weak_ptr<const Document> before_move_;
    std::shared_ptr<const Document> after_move_;
    RecoveryState state_{RecoveryState::Ready};
    enum class LeaseBarrier { File, Folder, Ready };
    LeaseBarrier barrier_{LeaseBarrier::Ready};
    bool sync_lease(std::string &error);
    bool reconcile(std::string &error);
    bool retiring_{};
    bool prepare(std::string &error);
    std::shared_ptr<Directory> directory_;
    std::string file_;
    file_version_t lease_{}, slots_[2]{};
    file_version_t nano_file_{}, emergency_{};
    bool remove_nano(std::string &error);
    int fd_{-1};
    unsigned long sequence_{0};
};

struct ChangeFragment {
    bool selected{};
    std::string title;
    std::vector<std::string> rows;
    Resolution resolution{Resolution::Automatic};
    // Half-open line ranges into the three immutable snapshots.
    size_t first[3]{}, last[3]{};
    size_t source{0}; // zero for the format summary
    std::optional<char> ending; // independent separator edit; zero means EOF
    std::optional<std::string> merged_line; // disjoint UTF-8 edits within one line
    bool mismatch{};
};

// Ranges are identities only within this exact pair of immutable snapshots.
struct PatchSelection {
    struct Part {
        size_t start, end, local, inserted;
        bool selected;
    };
    unsigned long revision, original, modified;
    file_version_t version;
    std::vector<Part> parts;
};

// Raw patches address expanded LF records. Decoded patches address logical
// UTF-8 lines and splice the target's separator map alongside the text.
struct UnifiedPatch {
    struct Hunk {
        size_t begin{}, end{}, line{}, ending_end{};
        std::string replacement, endings;
    };
    bool logical_lines{}, reverse{}, preserve_eof{};
    std::string target;
    std::vector<Hunk> hunks;

    bool parse(FileJob &job, std::string_view section = {});
    bool apply(FileJob &job, bool preview = false) const;
};

struct ProjectPatch {
    struct File {
        std::string relative, section;
        unsigned long id{}, generation{}, revision{}, watch{};
        std::shared_ptr<const Document> base;
        Buffer before, after;
        UnifiedPatch patch;
        size_t first{}, selected{};
    };
    std::vector<File> files;
    std::string root;
    file_version_t directory{};
    bool attached_to_root() const;
    bool prepare(FileJob &job);
    bool apply(FileJob &job);
};

struct SessionTab;
struct RecentEntry {
    std::string path;
    file_version_t version{}, parent{};
    unsigned long fingerprint{};
    size_t line{}, column{}; // Logical TextArea coordinates, zero-based.
    bool matches(const Document &document) const;
    DiskChange compare_location(const Document &document) const;
    bool matches_view(const SessionTab &view) const;
};

struct Bookmark {
    static constexpr size_t radius = 40;
    size_t offset{}, left{};
    std::string context;
    static Bookmark capture(std::string_view text, size_t offset);
    std::optional<size_t> locate(std::string_view text, bool exact) const;
};

class Bookmarks {
public:
    static constexpr size_t limit = 32;
    bool toggle(size_t offset);
    std::vector<size_t> positions() const;
    void edit(const SzpontUI::TextArea::Change &change, std::string_view result);
    void prepare(std::string_view before, std::string_view after, const Bookmarks &current, const Bookmarks &other);
    void exchange(Bookmarks &other, Bookmarks &prepared) noexcept;
    void save(SessionTab &view, std::string_view text) const;
    void restore(const SessionTab &view, const Document &doc, std::string_view text);
private:
    struct Anchor { size_t id, offset; };
    using Snapshot = std::vector<Anchor>;
    Snapshot anchors_;
    std::deque<Snapshot> undo_, redo_;
    size_t serial_{};
};

struct SessionTab {
    std::string path;
    size_t line{}, column{};
    bool active{}, wrap{}, numbers{};
    SessionBase base{}; // Zero filesystem denotes an unverified legacy view.
    std::shared_ptr<const Document> pending{}; // Hash immutable saved bytes on the I/O thread.
    std::optional<SzpontUI::TextArea::ViewState> selection{};
    Encoding interpretation{Encoding::Utf8};
    std::vector<Bookmark> bookmarks{};
    unsigned long text_hash{};
    bool bookmarks_only{};
    std::shared_ptr<const DraftOrigin> draft_origin{};
    SessionTab relocated(const std::string &destination, const SessionBase &image, bool verified) const;
};

struct Relocation {
    size_t slot{};
    SessionTab original;
    std::string path, status;
    std::optional<SessionBase> preview;
    std::string root;
    file_version_t root_id{};
    bool moved{}, selected{};
    // Live tabs keep their immutable disk baseline, even on conflict.
    unsigned long generation{};
    Inspection change{};
    std::shared_ptr<Document> rebound;
    void follow_folder(const std::string &from, const std::string &to, const file_version_t &picked);
    void inspect(const std::string &from, const std::string &to, const file_version_t &directory);
    void inspect_candidate(const SzpontUI::FilePicker::OpenFile *picked = nullptr);
    bool current(Inspection *concurrent = nullptr) const;
    bool matches(const Document &doc) const;
};

struct ClosedTab {
    unsigned long id{};
    SessionTab view;

    ClosedTab() = default;
    ClosedTab(const Document &document, SzpontUI::TextArea &text, bool discarded);
    bool matches(const Document &document) const;
};

class SessionStore {
public:
    SessionStore() = default;
    SessionStore(const SessionStore &) = delete;
    ~SessionStore();
    bool load(std::vector<SessionTab> &tabs);
    bool save(const std::vector<SessionTab> &tabs, const std::vector<Relocation> *moves = nullptr);
    RecoveryState state() const { return pending_.state; }
    bool initialized() const { return initialized_; }
    bool resolve();
    void stop_tracking() { initialized_ = false; }
private:
    bool acquire();
    ProfileWrite pending_;
    bool initialized_{};
    std::shared_ptr<Directory> directory_;
    std::string name_;
    int lock_{-1};
    file_version_t lease_{}, expected_{};
};

struct SearchTask {
    virtual ~SearchTask() = default;
    virtual void run() = 0;
};

struct WorkspaceTask final : SearchTask {
    enum class Action { List, Create, Update, Rename, Erase, Preview, Locate, Append, Replace };
    struct Row {
        SessionTab view;
        std::optional<Buffer> draft;
        std::optional<SessionBase> observed;
        std::optional<Relocation> location;
        std::string status;
        bool selected{}, conflict{}, copy{}, disk_only{}, live{};
        std::unique_ptr<Document> prepared;
    };
    Action action{Action::List};
    std::string name, target, error;
    std::vector<std::string> names;
    std::vector<Row> rows;
    file_version_t version{};
    size_t slot{};
    std::optional<SzpontUI::FilePicker::OpenFile> picked;
    void run() override;
};

struct CollectionEntry {
    unsigned long owner, generation, revision;
    std::shared_ptr<const Document> document;
    bool unsaved;
    std::string record{}, problem{};
    std::vector<std::string> coordinates{};
    std::string metadata{};
};

struct CollectionExport {
    struct Positions {
        unsigned long revision;
        std::shared_ptr<const Document> base;
        std::vector<size_t> offsets;
    };
    std::map<unsigned long, Positions> positions;
    bool versioned{};
    std::vector<CollectionEntry> tabs;
    std::vector<unsigned long> order;
    std::string folder;
    file_version_t parent{};
    std::shared_ptr<ExportProgress> progress;
};

struct RevealRequest {
    struct Entry {
        unsigned long owner;
        std::shared_ptr<const Document> document;
        const char *problem{};
    };
    std::vector<Entry> entries;
    int input{-1};
    size_t ready{};
    ~RevealRequest();
    void prepare(std::string &error);
};

struct SaveBatch;
enum class MoveResult { Ready, Conflict, Cancelled, Failed, Partial, SyncPending, Moved, Kept };
struct MoveRequest {
    std::string from, to;
    file_version_t journal{};
    MoveResult result{MoveResult::Ready};
    bool keep{};
    std::shared_ptr<Document> rebound;
};
enum class Operation { MeasureSave, CheckSpace, RetryManifest, StageNano, ReadNano, CheckMove, Move, PrepareBatch, LoadBatch, SelectBatch, SkipBatch, EndBatch, MeasureRescue, CheckRescue, PublishRescue,
                       Page, EditRange, Export, Collection, Reveal, SearchTabs, RecoverProfile, LoadPreferences, SavePreferences, ResetPreferences,
                       ListVersions, ListArchive, ReadVersion, RestoreVersion, ClearVersions,
                       CompareDocument, ApplyDocument, InsertDocument, PreviewPatch, ExportPatch,
                       LoadSession, PreviewRelocation, CommitRelocation, ResolveSession, SaveSession, ClearSession, Open, Reload, Inspect, FollowRename, Compare, Merge, Save, Publish, Claim, Remove,
                       ListRecent, RefreshRecent, SetHistory, Forget, ClearRecent, Remember, RenameRecent, UpdateVersion, UpdatePosition,
                       RememberClosed, ConsumeClosed, RepairClosed };

// Ownership passes GUI -> worker -> GUI. The live buffer and widgets never
// cross the thread boundary. Only the worker operates on a session lease.
enum class ClipboardScope { Disabled, Document, Selection };

struct FileJob {
    FileJob(Operation op, unsigned long generation, unsigned long revision);
    Operation op;
    std::shared_ptr<SearchTask> search;
    bool workspace_open{}; // Named drafts never claim a live session lease.
    unsigned long generation, revision;
    unsigned long watch_serial{};
    file_version_t destination_parent{};
    std::shared_ptr<const Document> base;
    std::shared_ptr<RecoveryStore> store;
    std::shared_ptr<RecoveryStore> nano_store;
    std::shared_ptr<const Buffer> nano_base; // launch revision, independent of the disk baseline
    std::string path, error;
    std::string source_label; // Presentation only; never use a message as a filesystem path.
    ClipboardScope clipboard_scope{ClipboardScope::Disabled};
    std::unique_ptr<Buffer> selection_target; // Full target while the diff operates on a slice.
    Buffer buffer;
    unsigned long owner{}; // Zero denotes an unassigned workspace request.
    unsigned long source_tab{}, source_revision{}; // Zero tab: independent picker snapshot.
    std::shared_ptr<const Document> source_base;
    size_t start_line{}, start_column{}; // Optional one-based command-line position.
    bool backwards{};
    size_t anchor{}, cursor{};
    SzpontUI::TextArea::MatchIndex find;
    std::shared_ptr<std::atomic_bool> cancelled;
    std::shared_ptr<RangeExport> range;
    size_t output_bytes{}, workspace_bytes{};
    // Picker approval belongs to one revision, including a zero-byte document.
    std::optional<uint64_t> approved_bytes;
    std::shared_ptr<std::atomic_bool> obsolete;
    bool superseded() const { return obsolete && obsolete->load(); }
    bool different_prepared{};
    MoveRequest move;
    std::unique_ptr<CollectionExport> collection;
    std::unique_ptr<RevealRequest> reveal;
    std::shared_ptr<SaveBatch> batch;
    size_t batch_index{};
    std::string batch_error;
    bool copy{false}, confirm{false}, automatic{false}, rescue{false};
    bool recreate{false};
    bool confirm_prepared_split{}; // One live prompt, never restored from a journal.
    bool nano{}; // Bound save, reload or three-way comparison for the handoff.
    bool calc{}; // Only the originating save may continue into import.
    std::unique_ptr<Destination> target;
    std::optional<SzpontUI::FilePicker::SaveTarget> selection;
    std::optional<SzpontUI::FilePicker::OpenFile> picked;
    // Bound to this Open, including any encoding-preview resubmission.
    std::optional<SzpontUI::FilePicker::OpenFile> compare_source;
    Document document;
    std::optional<Encoding> interpretation;
    bool verified_position{};
    bool preview_encoding{};
    std::string windows_preview, iso_preview;
    std::string insert_preview;
    LayoutEdit insertion;
    std::unique_ptr<Document> previewed;
    std::unique_ptr<Document> reviewed;
    std::vector<ChangeFragment> fragments;
    size_t restored_choices{};
    std::shared_ptr<const ConflictReview> review;
    bool closing_review{};
    std::optional<UnifiedPatch> patch;
    std::unique_ptr<ProjectPatch> project_patch;
    std::optional<PatchSelection> patch_selection;
    std::shared_ptr<const std::string> patch_bytes;
    std::string overwrite_blocked;
    bool offer_split{}, split_link{};
    Inspection inspection;
    std::optional<Inspection> external; // Exact observation approved in the disk changes panel.
    bool merge_requested{};
    StoreResult result{StoreResult::Rejected};
    SaveIssue issue;
    bool resuming{}, detached_intent{};
    std::shared_ptr<Publication> copy_intent;
    const Buffer &paused_submission() const {
        // An independent copy may coexist with an unrelated original intent.
        if (copy_intent) return copy_intent->submitted;
        if (!rescue && base->unresolved) return base->unresolved->submitted;
        return buffer;
    }
    std::unique_ptr<Recovery> snapshot;
    std::string recovery_error;
    RecoveryState recovery_state{RecoveryState::Ready};
    RecentEntry entry;
    std::optional<RecentEntry> recent_source; // Panel snapshot, retained through Open and RenameRecent.
    std::optional<Encoding> recent_encoding;
    unsigned long requested_at{};
    bool history_enabled{true}, requested_history{}, recent_unchanged{};
    file_version_t recent_version{};
    std::vector<RecentEntry> recent;
    std::vector<ClosedTab> closed;
    bool closed_mode{};
    unsigned long closed_id{}; // Zero selects the newest entry on lookup.
    std::optional<std::vector<RecentEntry>> clear_selection;
    std::vector<SavedVersion> versions;
    SavedVersion selected_version;
    file_version_t archive{};
    bool damaged_archive{}, version_preview{}, delete_one{};
    EditorPreferences previous_preferences, preferences;
    ProfileWrite profile;
    bool profile_job{}, discard_profile{};
    EditorPreferences merged_preferences;
    std::shared_ptr<SessionStore> session;
    std::vector<SessionTab> layout;
    std::vector<Relocation> relocations;
    std::string new_folder;
    std::optional<SessionTab> view;
    std::optional<ClosedTab> reopen;
    bool skip_position{false};

    void run();
};

class DocumentIO {
public:
    DocumentIO();
    ~DocumentIO();
    DocumentIO(const DocumentIO &) = delete;
    DocumentIO &operator=(const DocumentIO &) = delete;
    int fd() const { return fd_; }
    void submit(std::unique_ptr<FileJob> job);
    using Jobs = std::list<std::unique_ptr<FileJob>>;
    void submit(Jobs &jobs);
    Jobs take();
    void stop();
private:
    void work();
    void enqueue(Jobs &jobs);
    int fd_{-1};
    pthread_t thread_{};
    pthread_mutex_t mutex_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake_ = PTHREAD_COND_INITIALIZER;
    bool stopping_{false};
    Jobs pending_, done_;
};

} // namespace SzpontEdit
