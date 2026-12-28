#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include <array>
#include <cstdint>
#include <deque>
#include <optional>
#include "XdgApp.hpp"
#include "SearchTransfer.hpp"
#include <map>
#include "PinnedDocumentRelocation.hpp"
#include "PinnedDocumentClipboard.hpp"
#include "SearchFailureJournal.hpp"

namespace SzpontDesktop {
struct PinnedDocumentImport;
struct PinnedDocumentExport;
enum class PinProjectAction;

class WindowManager;
class ClipboardManager;
struct SearchCollectionExport;
struct ClientWindow;
enum class RecoveryAction;
struct DesktopConfig;
using AppCatalog = std::shared_ptr<const std::vector<XdgApp>>;
using LaunchAction = std::function<void(std::string, std::string)>; // desktop ID, action ID

// UI thread only. Catalog workers resolve localized desktop entries separately.
bool set_shell_language(const char *locale);
const char *shell_text(const char *english, const char *polish);

class RecoveryWindow final : public SzpontUI::Window {
public:
    explicit RecoveryWindow(WindowManager &wm);
    void review();
    void translate();

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    void resolve(RecoveryAction action);
    WindowManager &wm_;
    uint64_t serial_{};
    bool confirming_{};
    std::string title_;
    bool supports_close_{}, pinged_{};
    std::shared_ptr<SzpontUI::Button> wait_, cancel_, force_;
};

class PanelWindow final : public SzpontUI::Window {
public:
    explicit PanelWindow(WindowManager &wm);
    void refresh(SzpontUI::Size screen, const DesktopConfig &config, AppCatalog apps, bool catalog_ready);
    void update_time();
    void report(std::string english, std::string polish);
    void report_document_error(const std::string &path, bool stale);
    void translate();
    int launcher_anchor_x() const;
    int panel_right_x() const;
    void set_launcher_active(bool active);
    void set_session_active(bool active);

    std::function<void()> on_launcher;
    std::function<void()> on_session;
    std::function<void(const XdgApp &)> on_launch;
    LaunchAction on_action;
    std::function<void(const std::string &, bool, const std::string &)> on_pin;
    std::function<void()> on_rescan;

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_mouse_leave(SzpontUI::MouseEvent &event) override;
    void on_mouse_wheel(SzpontUI::MouseEvent &event) override;

private:
    struct WindowId {
        unsigned long client{}, frame{};
        bool operator==(const WindowId &other) const {
            return client == other.client && frame == other.frame;
        }
    };

    struct Item {
        std::string id, name, icon;
        bool pinned{false};
        std::vector<WindowId> windows;
        bool attention{false};
        bool unavailable{false};
    };

    class WorkspaceMenu final : public SzpontUI::Window {
    public:
        explicit WorkspaceMenu(PanelWindow &panel);
        void open(unsigned index);
    private:
        void choose();
        void save();
        void dismiss();
        void on_key_down(SzpontUI::KeyEvent &event) override;
        void on_focus_out(SzpontUI::Event &event) override;
        void on_paint(SzpontUI::Painter &painter) override;
        PanelWindow &panel_;
        std::shared_ptr<SzpontUI::TextBox> field_;
        std::shared_ptr<SzpontUI::Button> start_, reset_, cancel_, save_;
        unsigned index_{}, startup_{};
        std::string heading_;
    };

    class GroupMenu final : public SzpontUI::Window {
    public:
        explicit GroupMenu(PanelWindow &panel);
        void open(const Item &item, int anchor);
        void refresh();
        void translate();

    protected:
        void on_resize(SzpontUI::ResizeEvent &event) override;
        void on_paint(SzpontUI::Painter &painter) override;
        void on_mouse_down(SzpontUI::MouseEvent &event) override;
        void on_key_down(SzpontUI::KeyEvent &event) override;
        void on_focus_out(SzpontUI::Event &event) override;

    private:
        enum class Action { Show, Minimize, Close };
        void populate(const Item &item, bool opening);
        void dismiss();
        void perform(Action action);
        void move_to(std::optional<unsigned> desktop);
        void edit_rule(bool remember);
        void activate();
        void launch();
        WindowId selection() const;
        std::string selected_action() const;
        std::string selected_replacement() const;
        void update_actions();
        PanelWindow &panel_;
        std::string id_, heading_;
        int anchor_{};
        std::vector<WindowId> rows_;
        std::vector<std::string> action_ids_;
        std::vector<std::string> replacements_;
        int pin_row_{-1}, retry_row_{-1};
        bool pinned_{};
        std::shared_ptr<SzpontUI::ListBox> list_;
        std::shared_ptr<SzpontUI::Button> activate_, minimize_, close_, launch_, all_desktops_;
        std::shared_ptr<SzpontUI::Button> remember_desktop_, forget_desktop_;
        std::vector<std::shared_ptr<SzpontUI::Button>> desktops_;
    };

    ClientWindow *resolve(WindowId id) const;
    ClientWindow *action_target(WindowId id) const;
    void update_layout();
    void shape();

    AppCatalog apps_;
    bool catalog_ready_{};
    WindowManager &wm_;
    RecoveryWindow recovery_;
    GroupMenu group_;
    WorkspaceMenu workspace_menu_;
    std::vector<Item> items_;
    std::vector<SzpontUI::Rect> item_rects_;
    std::vector<SzpontUI::Rect> workspace_rects_;
    unsigned workspace_{};
    SzpontUI::Rect start_rect_;
    SzpontUI::Rect message_rect_;
    SzpontUI::Rect clock_rect_;
    SzpontUI::Rect session_rect_;
    std::string align_{"center"};
    std::string clock_time_, clock_date_, message_, polish_message_;
    time_t message_until_{0};
    std::deque<std::pair<std::string, bool>> document_errors_;
    int cell_w_{44};
    int first_{0};
    int hovered_item_{-1};
    bool hovered_start_{false};
    bool hovered_session_{false};
    bool launcher_active_{false};
    bool session_active_{false};
};

class LauncherWindow final : public SzpontUI::Window {
public:
    explicit LauncherWindow(AppCatalog apps);
    ~LauncherWindow() override;
    std::function<void()> on_pick_documents;
    std::function<void()> on_collection_reports;
    using SearchCriteria = SavedDocumentSearches::Entry;
    std::function<void(DocumentSearch::Selection, bool, std::optional<SearchCriteria>)> on_documents;
    void report_hits(DocumentSearch::Selection selection, SearchCriteria search);
    std::function<void(const DocumentLaunch::File &, bool)> on_directory;
    std::function<void()> on_stale_document;
    std::function<void()> on_recent;
    std::function<void(bool)> on_history_enabled;
    std::function<void(std::string)> on_remove_recent, on_launch_recent;
    enum class HistoryStatus { Loading, Ready, Saving, Retrying, Unavailable };
    void set_recent(const std::vector<std::string> &ids, bool enabled, HistoryStatus status);
    void recover_searches(bool discard = false);
    bool pin_export_pending() const;
    bool pin_export_busy() const;
    bool pin_export_durable() const;
    void recover_pin_export();
    void resume_pin_export();
    bool searches_pending() const { return searches_busy() || saved_->pending() || deferred_save_; }
    bool launcher_pending() const { return searches_pending() || pin_export_pending(); }
    bool searches_busy() const { return saved_job_ || export_job_ || pin_job_ || failure_job_; }
    const char *search_status() const;
    std::function<void()> on_search_status;
    void set_apps(AppCatalog apps);
    void open(SzpontUI::Rect area, int anchor_center_x = -1);
    void dismiss();
    bool back();
    std::function<void(const XdgApp &)> on_launch;
    LaunchAction on_action;

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    // Fields in descending match priority, parallel to the immutable catalog.
    using SearchFields = std::array<std::u32string, 5>;
    std::vector<SearchFields> search_index_;
    std::vector<size_t> name_order_;
    std::string index_collation_;
    void rebuild_index();
    void toggle_files();
    void cycle_scope(bool reset = false);
    void cycle_kind();
    void toggle_content();
    void toggle_locations();
    void toggle_saved();
    void show_saved(const char *message = nullptr);
    void start_transfer(bool importing);
    void show_transfer(int index);
    void select_transfer(int index);
    void rename_transfer();
    void choose_transfer_folder();
    void finish_transfer();
    struct TransferDraft : SearchTransfer {
        bool restoring{};
        int comparing{-1};
        std::vector<unsigned long> replace;
        DocumentSearch::AccountRoots roots;
        std::map<std::string, file_version_t> folders;
        void prepare_history(const SavedDocumentSearches &profile);
    };
    std::shared_ptr<TransferDraft> transfer_;
    std::shared_ptr<SzpontUI::Button> revisions_button_;
    void browse_revisions();
    void replace_transfer();
    std::vector<std::string> transfer_folders_;
    int mapping_row_{-1};
    std::shared_ptr<SzpontUI::TextBox> transfer_path_;
    std::shared_ptr<SzpontUI::Button> import_searches_, export_searches_;
    void edit_saved(SavedDocumentSearches::Edit edit);
    void restore_saved(int index);
    void update_saved();
    void clear_location_choice();
    SavedDocumentSearches::Entry criteria() const;
    bool check_location();
    struct SavedJob;
    using Save = SzpontUI::ProfileSave;
    struct PinJob;
    PinnedDocuments pins_;
    std::shared_ptr<PinJob> pin_job_;
    SzpontUI::TimerId pin_timer_{};
    std::optional<PinnedDocuments::Entry> pin_preview_;
    std::optional<PinnedDocumentRelocation> relocation_;
    std::shared_ptr<PinnedDocumentImport> pin_batch_;
    std::shared_ptr<PinnedDocumentExport> pin_export_;
    std::shared_ptr<SzpontUI::Button> export_pins_;
    void start_pin_export();
    void show_pin_export(int index);
    void mark_export(bool all);
    void pick_pin_project(bool save);
    std::shared_ptr<SzpontUI::Button> paste_pins_;
    bool reading_pins_{};
    void read_pin_batch(bool apply);
    void show_pin_batch(int index);
    void cancel_pin_batch();
    std::shared_ptr<SzpontUI::Button> repair_pins_;
    void toggle_relocation();
    void invalidate_relocation();
    void preview_relocation(bool apply = false);
    void show_relocation(int index);
    void mark_relocation(bool confirm);
    bool browsing_pins_{};
    std::string pin_status_;
    std::shared_ptr<SzpontUI::Button> pins_button_, pin_open_, pin_up_, pin_down_, unpin_, pin_rename_, pin_bind_;
    std::shared_ptr<SzpontUI::TextBox> pin_label_, pin_path_;
    void toggle_pins();
    void select_pin(int index);
    void check_pin(bool launch);
    enum class PinEdit { Rename, Remove, Up, Down, Bind };
    void edit_pin(PinEdit edit);
    using ProjectAction = PinProjectAction;
    void run_pins(int index, std::optional<PinnedDocuments::List> next = {},
                  std::optional<PinnedDocuments::Entry> add = {}, bool apply = false,
                  SzpontUI::FilePicker::SaveTarget target = {}, ProjectAction action = {});
    void poll_pins();
    void run_saved(std::function<Save(SavedDocumentSearches &)> work, std::function<void(Save)> finish = {},
                   bool defer_on_failure = true);
    void poll_saved();
    void apply_saved(const SavedDocumentSearches::Entry &entry);
    void load_criteria(const SearchCriteria &entry);
    using Journal = SearchFailureJournal;
    using ReviewAction = Journal::Action;
    struct FailureJob;
    Journal failures_;
    std::shared_ptr<FailureJob> failure_job_;
    std::deque<std::shared_ptr<FailureJob>> queued_hits_;
    SzpontUI::TimerId failure_timer_{};
    uint64_t failure_generation_{};
    const char *failure_status_{};
    int duplicate_row_{-1};
    std::shared_ptr<SzpontUI::Button> forget_, relocate_, duplicate_;
    std::shared_ptr<SzpontUI::TextBox> new_path_;
    void run_review(ReviewAction action, Journal::List incoming = {});
    void start_review(std::shared_ptr<FailureJob> job);
    void poll_review();
    void dispatch_hits(DocumentSearch::Selection selection);
    std::shared_ptr<SzpontUI::Button> review_button_, reports_button_, project_button_;
    class ProjectPreview;
    std::shared_ptr<ProjectPreview> project_;
    std::shared_ptr<SzpontUI::FilePicker> project_picker_;
    SzpontUI::TimerId project_timer_{};
    bool suspend_launcher();
    void open_project();
    void poll_project();
    void close_project();
    bool reviewing_{};
    void toggle_review();
    void retry_search(int index);
    std::shared_ptr<SavedDocumentSearches> saved_{std::make_shared<SavedDocumentSearches>()};
    std::shared_ptr<SavedJob> saved_job_;
    std::function<void(Save)> saved_finish_;
    SzpontUI::TimerId saved_timer_{};
    uint64_t saved_view_{}, job_view_{};
    Save saved_result_{Save::Saved};
    std::function<Save(SavedDocumentSearches &)> deferred_save_;
    std::optional<SavedDocumentSearches::Entry> editing_;
    std::optional<SavedDocumentSearches::Entry> copy_draft_;
    std::vector<file_version_t> location_choices_;
    DocumentScope picker_scope_{};
    int candidate_{-1};
    unsigned long retry_revision_{};
    const char *edit_status_{};
    std::shared_ptr<SzpontUI::Button> update_button_;
    bool browsing_saved_{};
    const char *saved_status_{};
    std::shared_ptr<SzpontUI::Button> saved_button_, save_button_, rename_button_, delete_button_;
    std::shared_ptr<SzpontUI::TextBox> saved_name_;
    void layout_controls();
    void toggle_recent();
    void remove_recent(bool all);
    bool recent_{};
    bool history_enabled_{};
    HistoryStatus history_status_{HistoryStatus::Loading};
    std::vector<std::string> recent_ids_;
    std::shared_ptr<SzpontUI::Button> history_, remove_, remember_, pick_;
    void cancel_search();
    struct ActiveSearch {
        SearchCriteria expression;
        SavedDocumentSearches::Calendar calendar;
        DocumentFilters filters;
    };
    std::optional<ActiveSearch> active_search_;
    SzpontUI::TimerId calendar_timer_{};
    std::optional<DocumentLaunch::File> restore_row_;
    std::vector<DocumentLaunch::File> restore_marks_;
    bool calendar_current();
    void find_documents(SearchCriteria expression);
    void change_page(bool backward);
    void watch_search(std::shared_ptr<DocumentSearch> job);
    void finish_search();
    class ResultsList;
    void show_results(bool preserve_view);
    void toggle_document(int index);
    std::vector<DocumentLaunch::File> marked_;
    bool can_export(bool clipboard = false) const;
    std::vector<DocumentLaunch::File> export_snapshot() const;
    void export_collection(bool clipboard = false);
    class ExportPreview;
    void show_export_dialog(SzpontUI::Window &dialog);
    void poll_export();
    std::shared_ptr<SzpontUI::Button> export_button_, copy_files_;
    std::shared_ptr<ExportPreview> export_preview_;
    std::shared_ptr<SzpontUI::FilePicker> export_picker_;
    std::shared_ptr<SearchCollectionExport> export_job_;
    SzpontUI::TimerId export_timer_{};
    const char *export_status_{};
    void open_document(int index, bool open_parent);
    bool files_{}, search_failed_{};
    SzpontUI::TimerId debounce_{};
    std::shared_ptr<DocumentSearch> documents_, pending_search_;
    uint64_t search_generation_{};
    std::shared_ptr<SzpontUI::Button> mode_, scope_button_, kind_button_, location_button_, clear_filters_;
    std::shared_ptr<SzpontUI::Button> previous_page_, next_page_, mark_, content_button_;
    std::shared_ptr<SzpontUI::TextBox> date_from_, date_to_, min_size_, max_size_;
    const char *range_error_{};
    void reset_ranges();
    DocumentScope scope_{};
    DocumentKind kind_{};
    std::string location_;
    file_version_t location_version_{};
    bool choosing_location_{};
    bool scope_unsaved_{};
    void filter(const std::string *restore_id = nullptr);
    void toggle_actions();
    void show_actions(const XdgApp &app, const std::string *restore_id = nullptr);
    void update_button();
    void launch(int index);
    AppCatalog apps_;
    std::string action_app_;
    std::vector<std::string> action_ids_;
    std::shared_ptr<SzpontUI::Button> actions_;
    std::vector<size_t> visible_apps_;
    std::shared_ptr<SzpontUI::TextBox> search_;
    std::shared_ptr<SzpontUI::ListBox> list_;
};

class LogoutWindow final : public SzpontUI::Window {
public:
    explicit LogoutWindow(WindowManager &wm);
    void present(SzpontUI::Rect area, bool focus);
    std::function<void()> on_wait, on_cancel, on_force;

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    WindowManager &wm_;
    uint64_t list_revision_{};
    std::vector<unsigned long> roots_;
    std::shared_ptr<SzpontUI::ListBox> list_;
    std::shared_ptr<SzpontUI::Button> wait_, cancel_, force_;
};

class SessionMenu final : public SzpontUI::Window {
public:
    struct ClipboardFiles {
        enum class Issue { Changed, Unavailable, Unsupported, InvalidUri, Missing, Denied };
        struct Item {
            DocumentLaunch::File file;
            std::string mime;
            bool selected{true};
        };
        std::vector<Item> ready;
        std::vector<std::pair<std::string, Issue>> skipped;
        std::vector<DocumentLaunch::File> sources;
        size_t duplicates{};
        bool cut{};
    };
    std::function<void()> on_read_files, on_cancel_files;
    std::function<void(ClipboardFiles)> on_confirm_files;
    void preview_files(ClipboardFiles files);
    void files_error(const char *message);
    enum class Action { Logout, Restart, PowerOff };
    explicit SessionMenu(ClipboardManager &clipboard);
    bool back();
    void refresh_history();
    std::function<void(size_t)> on_copy;
    std::function<void(std::string)> on_save_document;
    std::function<void(size_t)> on_save_image;
    enum class SaveAction { Cancel, Retry, Choose, Discard };
    struct PendingSave {
        size_t id{};
        std::string detail;
        bool running{}, conflict{}, unsynced{};
    };
    std::function<void(size_t, SaveAction)> on_save_action;
    enum class PublicationAction { Open, Reveal, CopyPath };
    struct Publication {
        DocumentLaunch::File file;
        bool png{}, unsynced{};
    };
    std::function<void(Publication, PublicationAction)> on_publication;
    void document_status(PendingSave pending, Publication published);
    void clear_publications();
    void open(SzpontUI::Rect area, int right_x = -1);
    void dismiss();
    std::function<void()> on_settings;
    std::function<void(Action)> on_logout;

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    ClipboardManager &clipboard_;
    class HistoryList;
    size_t viewing_image_{};
    void save_image(size_t id);
    int files_row_{-1};
    bool reviewing_files_{}, checking_files_{};
    ClipboardFiles files_;
    std::string files_error_;
    void activate_files(int index);
    void reset_files();
    void append_files(std::vector<SzpontUI::ListEntry> &rows) const;
    PendingSave pending_;
    bool confirm_discard_{};
    Publication document_, image_;
    int save_row_{-1}, document_row_{-1}, image_row_{-1};
    SzpontUI::Rect area_{};
    int right_x_{};
    bool browsing_{}, removing_{}, combining_{};
    bool managing_pins_{}, confirm_clear_{}, reviewing_pins_{}, discard_pins_{};
    size_t editing_pin_{};
    std::string saved_query_;
    void edit_pin(size_t id);
    int first_history_entry_{}, retry_row_{-1};
    std::vector<size_t> visible_ids_;
    size_t focused_entry() const;
    void reset_history_panel();
    void layout_history();
    void activate_history(int index);
    std::shared_ptr<SzpontUI::TextBox> filter_;
    std::shared_ptr<SzpontUI::ListBox> choices_;
};

void focus_popup(SzpontUI::Window &window);

} // namespace SzpontDesktop
