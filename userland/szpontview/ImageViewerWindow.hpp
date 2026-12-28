#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include "PngExport.hpp"
#include "ViewerWidgets.hpp"
#include "ViewerPreferences.hpp"
#include <array>
#include <atomic>
#include <string>
#include <set>
#include <map>
#include <vector>
#include <memory>
#include <optional>
#include <cstdio>
#include <sys/stat.h>

namespace SzpontView {

struct CollectionInput;
class PortableCollection;

class ImageViewerWindow : public ViewerWindow {
public:
    ImageViewerWindow(int width = 920, int height = 620);
    ~ImageViewerWindow() override;

    bool open_files(const std::vector<std::string> &paths);
    using Collection = std::vector<SzpontUI::FilePicker::OpenFile>;
    bool open_approved(const Collection &files);
    bool open_comparison(const Collection &files);
    bool open_files0(CollectionInput input);
    enum class ProjectMode { Open, Import, Recover };
    void open_project(const std::string &directory, ProjectMode mode);
    // Explicit launches keep their document; create a recovery window only
    // when the worker actually finds an abandoned image.
    using RecoveryWindow = std::function<ImageViewerWindow *()>;
    void start_session(RecoveryWindow separate = {});
    void next_image();
    void prev_image();
    void zoom_in();
    void zoom_out();
    void zoom_fit();
    void zoom_actual();
    void rotate_90();

protected:
    void language_changed(bool pl) override;
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_mouse_wheel(SzpontUI::MouseEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_up(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    std::string current_file_;
    std::set<std::string> folder_images_;
    // Pointers into the ordered set, built off-thread and swapped with it.
    std::vector<const std::string *> folder_order_;
    std::string directory_, navigation_cursor_;
    struct Snapshot {
        struct stat info{};
        file_version_t version{};
        bool capture(int fd);
        bool lookup(const std::string &path, bool directory = false);
        bool same_object(const Snapshot &other) const;
        bool matches_token(const file_version_t &token) const;
        bool matches_identity(const SzpontUI::FilePicker::OpenFile &file) const;
        bool matches_choice(const SzpontUI::FilePicker::OpenFile &file) const;
        bool matches(const Snapshot &other) const;
        file_version_t token() const;
    } displayed_, observed_, folder_;
    struct SessionEdit;
    struct Entry : SzpontUI::FilePicker::OpenFile {
        Snapshot pinned{};
        std::shared_ptr<PortableCollection> base{};
        std::shared_ptr<const SessionEdit> edit{};
        bool accepts(const Snapshot &named) const;
        bool clipboard_image() const;
        enum State { Valid, Missing, Changed };
        State audit(Snapshot &named) const;
    };
    using Files = std::vector<Entry>;
    struct ListExport {
        std::shared_ptr<PortableCollection> base;
        Files files;
        std::vector<Entry::State> states;
        std::vector<bool> include;
        SzpontUI::FilePicker::SaveTarget target;
        uint64_t ticket{};
        enum Phase { Reviewing, Cancelled, Publishing, Published };
        std::atomic<Phase> phase{Reviewing};
        void cancel() {
            Phase expected = Reviewing;
            phase.compare_exchange_strong(expected, Cancelled);
        }
        int inspect(const std::atomic<uint64_t> &generation);
        int save(const std::atomic<uint64_t> &generation);
    };
    std::shared_ptr<ListExport> writing_list_;
    using Base = std::shared_ptr<PortableCollection>;
    void choose_list_mode(const std::string &initial, std::function<void(Base)> proceed);
    void choose_list_import();
    size_t collect_originals(Files &files);
    struct FileCopy;
    bool publish_file_copy(const FileCopy &copy, const Message &message);
    void choose_file_copy();
    void choose_list_export(Base base);
    void write_list(const std::shared_ptr<ListExport> &job);
    struct Import;
    struct ClipboardReview;
    struct ProjectReview;
    void paste_files();
    void review_files(const std::shared_ptr<Import> &list);
    void append_files(const std::shared_ptr<Import> &list);
    bool receiving_files_{};
    void review_import(const std::shared_ptr<Import> &input);
    bool check_import(std::shared_ptr<Import> list);
    struct Audit;
    std::unique_ptr<Audit> completed_;
    std::map<int, std::string> watches_;
    using Slots = std::multimap<std::string, size_t>;
    Slots watched_slots_;
    std::set<size_t> dirty_slots_;
    std::map<uint32_t, std::string> departures_;
    std::map<std::string, std::string> moves_;
    std::set<size_t> problems_;
    bool auditing_{}, audit_again_{}, full_audit_{};
    unsigned recovery_tick_{};
    void check_collection(bool notified);
    void apply_audit();
    bool refresh_blocked(bool allow_comparison = false) const;
    int watch_fd_{-1};
    SzpontUI::TimerId poll_timer_{}, refresh_timer_{};
    bool missing_{false};

    enum class OpenMode { Exact, Compare, Slide, Reapprove, Rebase, Paths, Selection, Next, Previous, Inspect, Resume, Recover, Merge };
    struct Presentation {
        bool fit{true};
        float zoom{1};
        double pan_x{}, pan_y{};
        bool local{}; // Travel with the render revision, including cancellation.
    };
    struct SlotView {
        std::string path;
        file_version_t version;
        Presentation presentation;
    };
    std::map<size_t, SlotView> slot_views_;
    struct NamedList {
        int slot{-1};
        std::string name;
        file_version_t version{};
        size_t count{}, position{};
        uint64_t deletion{};
        int64_t deleted_at{};
        bool source_present{};
    };
    struct Recovery;
    struct Draft {
        std::shared_ptr<Recovery> record;
        std::set<size_t> pending, exported;
        // Original positions of rows left for a later recovery, including duplicates.
        std::shared_ptr<const std::map<size_t, Entry>> deferred;
    } draft_;
    struct ProfileVersion;
    struct Session {
        // Historical opens are detached. Only an explicit restore carries a destination.
        std::optional<NamedList> restore_target;
        std::shared_ptr<const ProfileVersion> resume_target;
        bool historical{};
        Draft draft;
        NamedList named;
        Presentation view;
        Files files;
        size_t active{}, repaired{};
        std::set<size_t> missing, skipped;
        std::set<size_t> kept; // Unapproved slots retained in the live list, never the initial image.
        struct Match {
            size_t index;
            Entry candidate;
            bool replaced;
        };
        std::vector<Match> changes;
        uint64_t ticket{}, lease{}, profile_generation{}, edit_generation{};
        bool inspected{}, damaged_edits{};
        bool encode(std::string &data, const Files *selection = nullptr,
                    const std::vector<uint32_t> *originals = nullptr) const;
        bool decode(const std::string &data, bool full = false, std::vector<uint32_t> *originals = nullptr);
        void inspect(const std::atomic<uint64_t> &generation);
        bool probe(size_t index, const std::string &path, const file_version_t *folder = nullptr);
        int locate_folder(const SzpontUI::FilePicker::OpenFile &choice);
        Message report() const;
    };
    struct ProfileVersion {
        std::string bytes;
        file_version_t token{};
        bool operator==(const ProfileVersion &other) const;
    };
    enum class Library { Legacy, Browse, Create, Open, Rename, Update, Remove, Trash, Restore, Purge };
    struct CollectionJournal;
    struct ProfileReview {
        std::vector<file_version_t> versions;
        std::shared_ptr<ProfileVersion> legacy;
        std::shared_ptr<Session> disk;
        int slot{-1};
        std::string name;
        bool damaged{}, closing{};
    };
    struct ConflictWindow;
    struct ProfileTask {
        Library operation{Library::Legacy};
        std::vector<NamedList> catalog;
        NamedList archived;
        unsigned unreadable{};
        bool conflict{}, folder_selection{}, saves_canvas{};
        std::shared_ptr<ProfileReview> review;
        std::shared_ptr<const ProfileTask> original;
        std::shared_ptr<Recovery> recovery;
        int recovery_error{};
        bool restored{};
        int persist(bool publishing);
        int restore(const std::shared_ptr<Recovery> &record);
        int execute();
        int check_sources();
        bool open_disk{};
        int scan();
        enum class Action { Read, Save, Clear, Verify, Sync } action{Action::Read};
        uint64_t generation{}, ticket{}, revision{};
        bool resume{}, startup{}, clear{}, repair{};
        std::function<bool(const Session &)> validate_tree;
        std::function<bool()> verify_originals;
        std::shared_ptr<const Files> selection;
        std::shared_ptr<Session> session = std::make_shared<Session>();
        std::shared_ptr<const ProfileVersion> base;
        std::shared_ptr<ProfileVersion> candidate = std::make_shared<ProfileVersion>();
        Message message;
        int run();
    };
    std::shared_ptr<const ProfileVersion> profile_base_;
    std::shared_ptr<ProfileTask> pending_profile_;
    uint64_t profile_generation_{};
    Message profile_error_;
    void submit_profile(const std::shared_ptr<ProfileTask> &task);
    void finish_profile(const std::shared_ptr<ProfileTask> &task, int error);
    void resolve_profile(bool closing);
    void discard_profile(bool closing);
    void review_profile(bool closing);
    void read_profile(bool resume, bool startup = false);
    void resume_collection(bool startup = false);
    void review_recovery(bool startup, unsigned first = 0, RecoveryWindow separate = {});
    bool worker_available() const;
    uint64_t worker_ticket() const;
    uint64_t worker_revision() const;
    struct LibraryWindow;
    struct TrashSelection;
    struct Reconciliation;
    struct SourceRename;
    struct RenameWindow;
    std::shared_ptr<ViewButton> rename_button_;
    void rename_sources();
    void review_rename(bool startup = false, RecoveryWindow separate = {});
    bool capture_rename(Session &session);
    static bool rename_parent(const std::string &path, Snapshot &parent);
    void follow_rename(const Session &before, const Session &after);
    void inspect_trash(const NamedList &row);
    bool check_trash_source(const Entry &entry, uint64_t ticket, PngSize *decoded = nullptr);
    void preview_trash_merge(const NamedList &archive, std::shared_ptr<Session> incoming);
    struct Versions;
    struct Project;
    std::shared_ptr<Project> project_;
    void cancel_project();
    void choose_project(ProjectMode mode);
    void review_project(const std::shared_ptr<Project> &job, const Message &hint = {});
    void export_project(const NamedList &row);
    void run_project(const std::shared_ptr<Project> &job);
    struct MergePlan;
    struct MergeWindow;
    struct MergeLayout {
        unsigned long selection_owner{};
        Message notice;
        std::string retire_png;
        std::function<void()> proceed;
        std::shared_ptr<const Files> files;
        std::shared_ptr<MergeLayout> undo;
        size_t active{}, cursor{};
        std::set<size_t> pending, exported, problems;
        bool dirty{};
    };
    std::shared_ptr<MergeLayout> merge_undo_;
    std::weak_ptr<const Files> merged_files_;
    bool can_undo_merge() const;
    void preview_merge(const NamedList &row);
    void run_merge(std::shared_ptr<MergePlan> plan, bool apply);
    void apply_layout(std::shared_ptr<MergeLayout> layout);
    void finish_layout(MergeLayout &layout);
    NamedList opened_list_;
    std::shared_ptr<SzpontUI::Window> library_window_;
    void browse_collections(bool trash = false);
    void show_collections(std::vector<NamedList> catalog, unsigned unreadable, bool trash);
    void save_collection(bool clear) { save_collection(clear, Library::Legacy, NamedList{}); }
    void save_collection(bool clear, Library operation, NamedList named);
    void review_collection(const std::shared_ptr<Session> &session);
    struct Relocation;
    void choose_tree(std::shared_ptr<Session> saved = {});
    void run_tree(const std::shared_ptr<Relocation> &job, bool publish);
    bool relocating_{};
    void open_reviewed(const std::shared_ptr<Session> &session);
    bool session_current(uint64_t ticket) const;
    struct Resize {
        PngSize size; // EXIF-normalized axes; manual transforms are applied afterwards.
        bool nearest{};
        SourceWindow source;
        bool operator==(const Resize &other) const {
            return size == other.size && nearest == other.nearest && source == other.source;
        }
    };
    struct Frame {
        static constexpr size_t encoded_size = 1 + 8 + 32 + 16;
        // Source window -> sampled grid -> exact grid crop -> manual orientation.
        // A subsequent resize folds the crop into the source window once.
        Resize resize;
        Orientation transform;
        std::optional<PngRegion> crop;
        static Frame original(PngSize size) { return {{size, false, SourceWindow::full(size)}, {}, {}}; }
        template<class Codec> bool transfer(Codec &io);
        bool valid(PngSize original) const {
            return resize.source.fits(original) && resize.size.valid() && (!crop || crop->fits(resize.size));
        }
        bool restorable(PngSize original) const {
            if (!valid(original)) return false;
            // History stores geometry, not pixels. Budget the immutable source
            // and one RGBA sampling grid, regardless of the branch length.
            const auto grid = resize.size;
            return 4ull * (original.width * original.height + grid.width * grid.height) <= (128u << 20);
        }
        PngRegion region() const {
            return crop.value_or(PngRegion{0, 0, resize.size}).oriented(resize.size, transform);
        }
        bool cropped(PngSize original) const { return crop || !(resize.source == SourceWindow::full(original)); }
        bool operator==(const Frame &other) const {
            return resize == other.resize && transform == other.transform && crop == other.crop;
        }
    };
    struct Preset {
        PngSize reference;
        Frame frame;
        // SVW2: core checksum, slot, normalized size, frame flags, grid,
        // fixed-point source window, crop and independent record checksum.
        static constexpr size_t record_size = 4 + 4 + 8 + Frame::encoded_size + 4;
        bool record(std::string &bytes, bool reading, uint32_t core, uint32_t &slot);
        Frame resolve(PngSize source) const;
        Message description() const;
        template<class Codec> bool transfer(Codec &io) {
            return io.scalar(reference.width) && io.scalar(reference.height) &&
                   frame.transfer(io) && frame.valid(reference);
        }
    };
    struct PresetWindow;
    void choose_presets();
    struct View;
    struct Document {
        std::shared_ptr<MergeLayout> layout;
        Draft resumed_draft;
        std::string path;
        NamedList resumed_list;
        unsigned long clipboard_owner{};
        std::string png;
        std::shared_ptr<const Files> collection;
        // A single picker choice still uses ordinary folder navigation.
        std::shared_ptr<const Files> single_choice;
        size_t position{};
        OpenMode mode{OpenMode::Exact};
        bool detached() const { return clipboard_owner || mode == OpenMode::Recover; }
        size_t remaining{};
        size_t skipped{};
        std::shared_ptr<Session> inspection;
        std::shared_ptr<Import> importing;
        Message report;
        Snapshot expected;
        file_version_t source_parent{};
        std::shared_ptr<Recovery> recovery;
        std::shared_ptr<View> restored;
        bool recovered_unsaved{};
        uint64_t restored_generation{};
        std::optional<Entry> recovered_source;
        bool require_version{};
        bool matches_path() const;
        ImagePixels original;
        Frame saved_frame;
        std::shared_ptr<const ImagePixels> resized;
    };
    enum class Edit { Left, Right, Horizontal, Vertical, Reset, Undo, Redo, Crop };
    void edit_orientation(Edit edit);
    // Snapshot the cursor and redo branch together with every render. Only
    // the winning revision commits them; cancelling restores painted_ intact.
    struct History {
        std::array<Frame, 129> states{};
        size_t cursor{}, last{};
        void push(const Frame &frame);
        bool operator!=(const History &other) const {
            return cursor != other.cursor || last != other.last || states != other.states;
        }
    };
    // Only populated slots own frames. Keep the full live branch during
    // navigation, but persist a bounded window around the painted cursor.
    struct SessionEdit {
        PngSize reference;
        std::vector<Frame> frames;
        size_t cursor{};
        static constexpr size_t limit = 17;
        static constexpr size_t full_limit = 129;
        const Frame *selected() const {
            return cursor < frames.size() && frames[cursor].restorable(reference) ? &frames[cursor] : nullptr;
        }
        static std::shared_ptr<const SessionEdit> snapshot(PngSize size, const Frame &frame) {
            auto edit = std::make_shared<SessionEdit>();
            edit->reference = size;
            edit->frames.push_back(frame);
            return edit;
        }
        static constexpr size_t record_size(size_t count) {
            return 2 + 4 + 4 + 8 + count * Frame::encoded_size + 4;
        }
        bool record(std::string &bytes, bool reading, uint32_t core, uint32_t &slot, size_t bound = limit);
        bool restore(PngSize size, History &history) const;
        bool rebase(PngSize size, History &history) const;
    };
    struct View : Presentation {
        History history;
        Frame frame() const { return history.states[history.cursor]; }
        Orientation transform() const { return frame().transform; }
    } view_, painted_;
    struct Recovery {
        Recovery() = default;
        Recovery(const Recovery &) = delete;
        Recovery &operator=(const Recovery &) = delete;
        int directory{-1}, lock{-1};
        std::string root, leaf;
        file_version_t parent{}, guard{};
        uint64_t lease{};
        struct Artifact {
            file_version_t version{};
            uint64_t generation{}; // zero: absent or not verified
            uint32_t width{}, height{}, pixels_crc{};
        } files[3];
        static constexpr int none = 3;
        int newest{none}, from{none}, to{none};
        bool dirty{}, sync_file{};
        std::string name(int index) const;
        bool attached() const;
        bool observe(Artifact *actual) const;
        int commit(int source, int destination = none);
        int settle();
        int scan(Message &label);
        ~Recovery();
        bool acquire(unsigned slot, bool create, bool collection = false, bool conflict = false);
        int store(const std::string &metadata, uint64_t generation, const unsigned char *pixels = nullptr,
                  size_t pixel_length = 0);
        int scan_collection(Session &session);
        int remove();
        bool read(Document &doc, bool pixels);
    };
    struct RecoverySearch {
        unsigned slot{};
        std::shared_ptr<ProfileTask> conflict;
        bool unverified{};
        std::shared_ptr<Recovery> record;
        std::shared_ptr<Session> collection;
        int run();
    };
    bool recovery_only_{};
    void inspect_recovery(const std::shared_ptr<RecoverySearch> &search, bool startup);
    struct Checkpoint {
        std::unique_ptr<Checkpoint> next;
        std::shared_ptr<Recovery> record;
        std::shared_ptr<const Document> document;
        std::shared_ptr<const Files> selection;
        bool collection{};
        int encode_collection(std::string &bytes);
        int encode_image(std::string &metadata, size_t &pixel_length);
        Session source;
        View view;
        Frame saved_frame;
        uint64_t generation{};
        std::function<int()> work;
        std::function<void(int)> finish;
        int error{};
        int run();
    };
    void enqueue(std::unique_ptr<Checkpoint> task);
    void dispatch(std::function<int()> work, std::function<void(int)> finish);
    void retry_recovery();
    std::unique_ptr<Checkpoint> failed_;
    unsigned outstanding_{};
    bool closing_{}, abandon_{}, profile_busy_{};
    void checkpoint(bool remove = false);
    void checkpoint_collection(bool retire = false);
    void review_draft(const std::shared_ptr<Session> &session, size_t first = 0);
    Message recovery_error_;
    struct Worker;
    struct Export;
    struct Transfer;
    struct TransferWindow;
    std::shared_ptr<SzpontUI::Window> transfer_window_;
    bool transfer_busy_{};
    void choose_transfer(bool folder);
    bool transfer_current(const Transfer &request) const;
    void send_transfer(std::shared_ptr<Transfer> request, std::string app = {});
    void pin_sources(std::shared_ptr<Files> files, uint64_t ticket, SzpontUI::Window &window,
                     std::function<void(int)> ready);
    std::shared_ptr<ViewButton> recovery_button_;
    bool checking_png_{};
    unsigned png_count_{};
    void scan_png();
    void review_png(unsigned first = 0);
    void review_backup(std::shared_ptr<Export> job, int error);
    void relink_png(std::shared_ptr<Export> job, std::string folder, file_version_t parent, bool apply);
    void use_png(std::shared_ptr<Export> job, bool reveal);
    void restore_backup(std::shared_ptr<Export> job, std::optional<SzpontUI::FilePicker::SaveTarget> copy = {});
    void recover_png(std::shared_ptr<Export> job, std::optional<SzpontUI::FilePicker::SaveTarget> copy = {});
    struct SheetWindow;
    std::shared_ptr<SzpontUI::Window> sheet_window_;
    void choose_sheet();
    void save_sheet(std::shared_ptr<const Files> files, PngSheet layout, uint64_t ticket);
    struct BatchWindow;
    std::shared_ptr<SzpontUI::Window> batch_window_;
    std::vector<std::shared_ptr<ImageViewerWindow>> result_windows_;
    void choose_batch(std::optional<Preset> preset = {}, bool originals = false);
    std::shared_ptr<Export> exporting_;
    std::shared_ptr<Export> pending_sync_;
    uint64_t edit_generation_{};
    std::unique_ptr<Worker> worker_;
    struct Comparison;
    struct ExportPair;
    void step_export_pair(int direction);
    std::unique_ptr<Comparison> comparison_;
    size_t compare_button_{};
    void choose_reference();
    void begin_comparison(bool disk, const SzpontUI::FilePicker::OpenFile *choice = nullptr);
    void show_comparison(std::unique_ptr<Comparison> pair);
    void confirm_rebase(bool keep);
    void review_change();
    void end_comparison(bool redraw = true);
    void switch_comparison(bool split);
    void compose_comparison(PngComparison::Mode mode);
    void move_divider(int x);
    void check_reference();
    void paint_comparison(SzpontUI::Painter &painter);
    void zoom_comparison(double factor);
    std::unique_ptr<Worker> thumbnails_;
    struct Thumbnail {
        std::string path;
        Snapshot version;
        SzpontUI::BitmapSurface surface;
        bool ready{}, checked{};
    };
    std::vector<Thumbnail> strip_;
    SzpontUI::Rect strip_rect_{};
    size_t first_tile_{}, active_tile_{};
    int tile_width_{};
    bool tile_pending_{};
    size_t pending_tile_{};
    void invalidate_tile(size_t position);
    size_t image_count() const;
    size_t image_cursor() const;
    const std::string &image_path(size_t position) const;
    void layout_strip(bool reveal);
    void invalidate_strip();
    void request_tile();
    void receive_tile();
    void paint_strip(SzpontUI::Painter &painter);
    void select_tile(size_t position);
    std::shared_ptr<Document> current_, loading_;
    bool unsaved_{}, pasting_{}, collection_dirty_{};
    std::shared_ptr<const SessionEdit> collection_edit(const History &history) const;
    void collection_saved();
    size_t collection_cursor_{};
    bool deferred_sync_{false};
    bool index_pending_{false};
    bool restart_index_{false};
    bool navigation_pending_{false};
    bool navigation_forward_{true};

    enum class Playback { Stopped, Playing, Paused } playback_{Playback::Stopped};
    SzpontUI::TimerId slide_timer_{};
    std::shared_ptr<ViewButton> play_button_, delay_button_, loop_button_;
    std::shared_ptr<ViewButton> direction_button_, defaults_button_;
    ViewerProfile defaults_;
    SzpontUI::TimerId defaults_timer_{};
    bool local_delay_{}, local_loop_{}, local_direction_{};
    bool defaults_deferred_{}, defaults_review_{}, defaults_retry_{};
    std::optional<DefaultsPending> pending_defaults_;
    Message defaults_error_;
    bool defaults_busy_{}, defer_defaults_close_{}, playback_forward_{true};
    void read_defaults();
    void observe_defaults(bool opening = false);
    bool defaults_blocked() const;
    void update_defaults_button();
    ViewerPreferences current_preferences() const;
    void manage_defaults();
    void show_defaults();
    void save_defaults(DefaultsAction action, ViewerPreferences desired = {});
    void finish_defaults(const class ViewerPreferencesJournal &task, DefaultsAction action);
    void apply_defaults();
    int slide_seconds_{5};
    size_t slide_errors_{};
    bool loop_slides_{}, slide_forward_{true}, awaiting_paint_{}, slide_manual_{};
    Message skipped_slides_;
    bool slides_blocked() const;
    void cancel_slide_timer();
    void stop_slides();
    void toggle_slides();
    void change_delay();
    void toggle_loop();
    void step_slide(bool forward, bool manual);
    void load_slide(size_t position, size_t remaining);

    // Drag state
    bool cropping_{}, selecting_{};
    SzpontUI::Rect rendered_bounds_{};
    SzpontUI::Point crop_anchor_{};
    PngRegion selection_{};
    void toggle_crop();
    void update_crop(SzpontUI::Point point);
    bool is_dragging_{false};
    SzpontUI::Point drag_start_mouse_;
    double drag_start_pan_x_{0};
    double drag_start_pan_y_{0};

    // Cached scaled surface for current view
    SzpontUI::BitmapSurface rendered_surface_;
    SzpontUI::Point rendered_offset_{};

    // UI Regions
    SzpontUI::Rect toolbar_rect_;
    SzpontUI::Rect canvas_rect_;

    std::vector<std::shared_ptr<ViewButton>> controls_;
    std::shared_ptr<SzpontUI::FilePicker> picker_;
    std::shared_ptr<SzpontUI::Window> resize_options_;
    bool previewing_{};
    bool transforming() const;
    void cancel_transform();
    void choose_resize();
    void update_title();
    std::shared_ptr<ViewDialog> confirm_;
    // Different offers can have identical captions. Only the transaction that
    // owns the current notice may replace it on X11 selection loss.
    struct Notice {
        Message text;
        unsigned long offer{};
        void operator=(Message next) { text = std::move(next); offer = 0; }
        void operator+=(const Message &suffix) { text += suffix; offer = 0; }
        bool empty() const { return text.empty(); }
        void clear() { text.clear(); offer = 0; }
    } notice_;
    Message status_;
    void choose_export(std::function<void()> proceed = {}, std::shared_ptr<Transfer> transfer = {});
    void export_failed(Export &job, const Message &reason);
    void review_export_space(const std::shared_ptr<Export> &job);
    void pick_prepared_png(const std::shared_ptr<Export> &job,
                           std::function<void(const SzpontUI::FilePicker::SaveTarget &)> accept);
    void resolve_sync(std::function<void()> proceed);
    void retry_sync(std::function<void()> proceed);
    bool needs_resolution() const { return unsaved_ || pending_sync_; }
    void cancel_export();
    void submit_export(const std::shared_ptr<Export> &job);
    void copy_image(std::shared_ptr<const Files> sheet = {}, PngSheet layout = {});
    void submit_copy(const std::shared_ptr<Export> &job);
    bool finish_copy(const std::shared_ptr<Export> &job);
    void choose_wallpaper();
    void paste_image(bool append = false);
    void append_png(unsigned long owner = 0, std::string bytes = {});
    void remove_image();
    void replace_png(const std::shared_ptr<Export> &output);
    void retire_png(const std::string &path);
    std::shared_ptr<MergeLayout> capture_layout() const;
    void cancel_paste();
    void confirm_discard(std::function<void()> proceed);
    bool open_selection(std::shared_ptr<const Files> files, OpenMode mode);
    void cancel_open();
    void choose_file();
    bool open_image(const std::string &path);
    bool start_open(const std::string &path, std::shared_ptr<const Files> collection,
                    size_t position, OpenMode mode = OpenMode::Exact, size_t remaining = 0,
                    unsigned long owner = 0, std::string png = {}, const Snapshot *required = nullptr,
                    bool approved = false, std::shared_ptr<Session> session = {},
                    std::shared_ptr<Recovery> recovery = {});
    void navigate(bool forward);
    void resolve_conflict(const Document &doc);
    void request_index();
    void stop_monitor();
    void drop_watch();
    void drain_events();
    void synchronize(bool notified);
    bool fail(const Message &context, const Message &reason);
    Message current_label() const;
    bool fail(const std::string &path, const Message &reason) { return fail(Message(filename_only(path)), reason); }
    bool request_render();
    void receive_render();
    void stop_worker();
    std::string filename_only(const std::string &path) const;
};

} // namespace SzpontView
