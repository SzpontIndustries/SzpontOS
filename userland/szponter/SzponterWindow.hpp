#pragma once

#include "Locale.hpp"
#include "AccountCalendar.hpp"
#include "SearchFilters.hpp"

#include "FileOperations.hpp"
#include "SzponterSession.hpp"
#include <functional>
#include <map>
#include <optional>
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/DirectoryBookmarks.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <stdio.h>
#include <string>
#include <sys/types.h>
#include <vector>
#include <sys/stat.h>

namespace Szponter {

struct DocumentCriteria;

// Only bind presentation properties. Editable text, focus, checked state and
// command callbacks belong to the existing widget throughout a profile change.
template<class Control>
class LocalCaption : public Control {
    Message caption_;
    SzpontUI::ConnectionId connection_;
public:
    explicit LocalCaption(Message label = {}) : Control(label.text()), caption_(std::move(label)) {
        connection_ = SzpontUI::ThemeManager::instance().region_changed.connect(
            [this](auto) { Control::set_text(caption_.text()); });
    }
    ~LocalCaption() override { SzpontUI::ThemeManager::instance().region_changed.disconnect(connection_); }
    const Message &caption() const { return caption_; }
    void set_text(Message label) {
        caption_ = std::move(label);
        Control::set_text(caption_.text());
    }
};
using LocalButton = LocalCaption<SzpontUI::Button>;
using LocalSwitch = LocalCaption<SzpontUI::Switch>;

struct LocalRow {
    Message title, detail;
    std::string icon;
};

// Small secondary lists retain the rows that produced their current view.
// Refreshing them must not run selection callbacks (e.g. loading a draft).
class LocalList : public SzpontUI::ListBox {
    std::vector<LocalRow> rows_;
public:
    void set_entries(std::vector<LocalRow> rows, bool preserve = false) {
        rows_ = std::move(rows);
        refresh_language(preserve);
    }
    void refresh_language(bool preserve = true) {
        std::vector<SzpontUI::ListEntry> entries;
        entries.reserve(rows_.size());
        for (auto &row : rows_) entries.push_back({row.title, row.detail, row.icon});
        ListBox::set_entries(std::move(entries), preserve);
    }
};

class LocalInput : public SzpontUI::TextBox {
    Message hint_;
    SzpontUI::ConnectionId connection_ = SzpontUI::ThemeManager::instance().region_changed.connect(
        [this](auto) { TextBox::set_placeholder(hint_.text()); });
public:
    ~LocalInput() override { SzpontUI::ThemeManager::instance().region_changed.disconnect(connection_); }
    void set_placeholder(Message hint) {
        hint_ = std::move(hint);
        TextBox::set_placeholder(hint_.text());
    }
};

class LocalDialog : public SzpontUI::DialogPanel {
    Message title_, message_, action_, alternative_;
public:
    void present(Message title, Message message, Message action, std::function<void()> callback,
                 Message alternative = {}, std::function<void()> alternate = {}) {
        title_ = std::move(title);
        message_ = std::move(message);
        action_ = std::move(action);
        alternative_ = std::move(alternative);
        DialogPanel::present(title_, message_, action_, std::move(callback), alternative_, std::move(alternate));
        refresh_language();
    }
    void refresh_language() {
        if (is_visible()) set_labels(title_, message_, action_, alternative_, tr("Cancel", "Anuluj"));
    }
};

namespace UserDirectories { class Monitor; }

class AppChooser;
class ToolHint;
class ToolButton;
class ActionMenu;
class DocumentConflict;
class TrashReport;
class PropertyPanel;
class SessionPanel;
class UnavailableLocations;
class SavedSearchPanel;
class OccurrencePanel;
struct OccurrencePage;

class FileList : public SzpontUI::ListBox {
public:
    SzpontUI::KeyModifiers modifiers{};
    bool pointer{}, context{};
    std::function<void(SzpontUI::Point, bool)> popup;
    std::function<void(bool drag)> pending_click;
protected:
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_mouse_up(SzpontUI::MouseEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;
private:
    SzpontUI::Point press_{};
};

enum class FileType { Directory, Image, DesktopApp, Text, Executable, Other };

struct FileItem {
    std::string name;
    std::string full_path;
    FileType type{FileType::Other};
    mode_t mode{0};
    size_t size{0};
    bool is_hidden{false};
    bool is_symlink{false};
    bool broken_symlink{false};
    file_version_t version{};
    FileOperations::RestoreTarget restore{};
    dev_t target_device{};
    ino_t target_inode{};
    file_version_t target_version{};
    size_t match_line{}, match_column{};
    size_t nano_column{}; // One-based; zero for non-UTF-8 hits.
    std::string excerpt{};
    std::string match_encoding{};
    timespec modified{};
    file_version_t parent{};
    std::shared_ptr<const OccurrencePage> occurrences{};
    // Imported positions can repeat even the exact same path and coordinates.
    size_t record{};
    bool needs_review{};
    file_version_t position_expected{};
    bool automatic_position{};
    std::string position_encoding() const { return automatic_position ? std::string{} : match_encoding; }
    std::string row_key() const { return record ? std::to_string(record) : full_path; }
};

class SzponterWindow : public SzpontUI::Window {
public:
    explicit SzponterWindow(const Session::Profile &profile);
    void start(const std::string &path, const file_version_t *expected, const Session::Location *saved,
               std::map<std::string, file_version_t> selection = {},
               const SzpontUI::FilePicker::OpenFile *manifest = nullptr, bool review_publications = true);
    Session::Location location() const;
    enum class CloseAction { Request, Retry, Resume };
    std::function<void(CloseAction)> session_close;
    bool drained() const;
    void show_close_state(std::optional<SzpontUI::ProfileSave> failure = {});
    void show_session_review(const Session::Conflict &conflict, size_t number);
    void hide_session_review();
    std::function<void(Session::Choice)> resolve_session;
    std::function<void()> cancel_review, retry_review, retry_publication;
    std::function<bool()> review_paused;
    void resume_work();
    void finish_close();
    std::function<void()> navigated, activated, toggle_restore, selection_changed;
    std::function<void(const Session::Directory &, Session::View)> view_changed;
    std::function<bool(const Session::Publication &)> reserve_repair;
    std::function<void(const Session::Publication *, const Session::Workspace *)> finish_repair;
    void apply_repair(const Session::Location &before, const Session::Location &after);
    bool repair_ready() const { return !request_ && !closing_ && !editing_name() && !executor_.active(); }
    void refresh_language();
    void reload_places() { refresh_bookmarks(); }
    ~SzponterWindow() override;
    std::function<int(const std::string &, const file_version_t *)> open_window;
    void navigate_to(const std::string &path);
    void focus_files() { list_->set_focus(); }

protected:
    void on_focus_in(SzpontUI::Event &event) override;
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    struct PlaceItem {
        Message label;
        std::string path;
        std::string icon;
    };

    void setup_xdg_places();
    std::unique_ptr<UserDirectories::Monitor> user_dirs_;
    std::string templates_path_;
    std::vector<FileOperations::DocumentTemplate> templates_;
    void begin_document();
    void show_templates(FileOperations::Result result, bool activate = true);
    LocalButton save_template_{tr("Save as template…", "Zapisz jako szablon…")};
    void run_template_save(FileOperations::Request request);
    void run_project(FileOperations::Request request);
    std::vector<std::pair<size_t, std::string>> user_places_;
    enum class Route { Open, Bookmark, History, Refresh, Parent, Initial, Restore };
    struct BookmarkEdit;
    struct Repair;
    std::shared_ptr<Repair> repair_;
    LocalButton repair_action_{tr("Repair places and session…", "Napraw miejsca i sesję…")};
    void review_places(const std::string &preferred = {});
    void render_repair(size_t index);
    void repair_action(int action);
    std::unique_ptr<BookmarkEdit> bookmark_edit_;
    SzpontUI::TimerId bookmark_timer_{};
    SzpontUI::DirectoryBookmarks::Bookmarks bookmarks_;
    void start_bookmarks(std::unique_ptr<BookmarkEdit> edit);
    std::string selected_bookmark() const;
    void refresh_bookmarks();
    void rebuild_places(const std::string &selected);
    void open_place(int index);
    void bookmark_state();
    void edit_bookmark(bool remove);
    struct Navigation;
    std::unique_ptr<Navigation> request_;
    std::string resolve_path(const std::string &path) const;
    void load_directory(const std::string &path, Route route = Route::Open, int index = -1,
                        const std::string &select = {});
    void begin_navigation(int delay);
    void restore_window(Session::Location saved, bool startup = false);
    void remember_selection(Session::Entry &entry) const;
    void show_locations();
    void repair_location(bool replace);
    void forget_location();
    std::shared_ptr<UnavailableLocations> locations_panel_;
    LocalButton locations_action_{tr("Unavailable locations…", "Niedostępne lokalizacje…")};
    std::optional<Session::Location> detached_;
    void cancel_scan();
    void restore_location();
    void update_filter(const std::string &select_name = {}, bool preserve_view = false,
                       const std::string &top = {});
    SzpontUI::ListEntry file_row(const FileItem &entry, bool trash) const;
    void refresh_file_rows();
    void refresh_title();
    struct Scan;
    const Session::Profile &profile_;
    using SortBy = Session::SortBy;
    Session::View view_for(const Scan &scan) const;
    void remember_view(Session::Field field);
    void sync_view_controls();
    bool hidden_preference_{};
    struct SortOrder {
        SortBy by{SortBy::Name};
        bool descending{};
        unsigned long generation{};
    } order_;
    void change_order(bool reverse);
    struct SortJob;
    std::unique_ptr<SortJob> retired_sort_;
    bool sort_ready(Scan &scan);
    std::string replace_entries(std::vector<FileItem> &entries, bool preserve);
    struct Search;
    std::shared_ptr<OccurrencePanel> occurrences_;
    LocalButton occurrences_action_{tr("Show matches…  F6", "Pokaż trafienia…  F6")};
    std::unique_ptr<Search> page_job_;
    SzpontUI::TimerId page_timer_{};
    void show_occurrences();
    void close_occurrences();
    void change_page(bool back);
    void open_occurrence(bool choose, bool save = false);
    std::shared_ptr<SavedSearchPanel> searches_;
    LocalButton searches_action_{tr("Saved searches…", "Zapisane wyszukiwania…")};
    void show_searches();
    void run_saved_search();
    bool restore_search_hidden_{};
    std::unique_ptr<Search> job_;
    std::shared_ptr<Search> manifest_, review_;
    std::shared_ptr<SzpontUI::FilePicker> manifest_picker_;
    SzpontUI::TimerId manifest_timer_{};
    bool collection_{}, relative_collection_{};
    std::optional<SzpontUI::FilePicker::OpenFile> position_source_;
    std::optional<SzpontUI::FilePicker::OpenFile> collection_source_;
    LocalButton import_list_{tr("Import .files0 or .positions0…", "Importuj .files0 lub .positions0…")};
    LocalButton recover_list_{tr("Recover project export…", "Odzyskaj eksport projektu…")};
    LocalButton rebase_list_{tr("Change collection base…", "Zmień bazę kolekcji…")};
    LocalButton transfer_list_{tr("Copy or move collection…", "Kopiuj lub przenieś kolekcję…")};
    LocalButton collect_files_{tr("Collect documents from folders…", "Zbierz dokumenty z katalogów…")};
    LocalButton export_selection_{tr("Export selection (.files0)…", "Eksportuj zaznaczenie (.files0)…")};
    LocalButton export_results_{tr("Export all results (NUL)…", "Eksportuj wszystkie wyniki (NUL)…")};
    LocalButton export_positions_{tr("Export selected matches (SZPOS1)…", "Eksportuj zaznaczone trafienia (SZPOS1)…")};
    LocalButton export_all_positions_{tr("Export all matches (SZPOS1)…", "Eksportuj wszystkie trafienia (SZPOS1)…")};
    void pick_manifest(bool save, bool all, bool positions = false, const OccurrencePanel *panel = nullptr, bool transfer = false);
    void pick_manifest_root(std::shared_ptr<Search> job, bool destination);
    void review_manifest(const SzpontUI::FilePicker::OpenFile &source, bool choose_base = false);
    void recover_manifest();
    void show_manifest_recovery(std::shared_ptr<Search> job);
    void choose_project_paths(std::shared_ptr<Search> job);
    void review_project(std::shared_ptr<Search> job);
    void review_positions(std::shared_ptr<Search> job);
    void locate_position();
    void recheck_report(const std::shared_ptr<Search> &job);
    void open_positions(std::vector<FileItem> items, bool choose);
    void confirm_manifest(bool change_base = false);
    void show_manifest_picker(std::shared_ptr<Search> job, bool all = false);
    void export_transfer(std::shared_ptr<const FileOperations::PositionProject> project);
    void transfer_manifest(std::shared_ptr<Search> job);
    void start_manifest(std::shared_ptr<Search> job);
    void finish_manifest();
    void accept_collection(std::shared_ptr<Search> job);
    std::vector<FileItem> local_files_;
    SzpontUI::TimerId search_timer_{};
    unsigned long query_generation_{};
    bool recursive_{}, search_pending_{}, search_incomplete_{};
    bool resort_results_{}, refresh_results_{};
    bool search_contents_{}, match_case_{};
    SearchFilters filters_;
    AccountCalendar calendar_;
    std::shared_ptr<const DocumentCriteria> criteria_;
    SzpontUI::ConnectionId search_region_{};
    bool require_reselection_{};
    bool refresh_calendar();
    bool current_result(const FileItem &item, const file_version_t &version) const;
    Message search_status_;
    void toggle_search();
    void restart_search(bool preserve = false);
    void poll_search();
    void stop_search(bool keep_occurrences = false);
    void reveal_result();
    void finish_navigation(Scan &scan);
    std::unique_ptr<Scan> scan_;
    std::string pending_select_;
    file_version_t pending_created_{};
    std::map<std::string, file_version_t> pending_selection_;
    unsigned long created_open_id_{};
    void apply_scan(Scan &scan, bool preserve_view);
    void stop_monitor();
    void stop_watch();
    void start_monitor(int fd);
    void drain_events();
    void schedule_scan();
    void scan_slice();
    void unavailable();
    bool current_directory() const;
    int watch_fd_{-1};
    unsigned long monitor_epoch_{};
    unsigned long scan_generation_{};
    SzpontUI::TimerId poll_timer_{}, batch_timer_{}, slice_timer_{};
    file_version_t directory_{};
    unsigned checks_{};
    size_t search_check_{};
    bool unavailable_{false}, dirty_{false};
    void open_item(const FileItem &item);
    void pick_archive_folder(FileOperations::Request request);
    void run_archive(FileOperations::Request request);
    struct ViewProject {
        std::string folder;
        file_version_t directory{}, manifest{};
    };
    enum class ProjectAction { Browse, Open, Import };
    std::optional<ViewProject> inspect_project(const FileItem &item) const;
    void act_on_project(ProjectAction action);
    void open_windows(bool selected);
    void open_selection(bool choose, bool compare = false);
    struct OpenJob;
    std::shared_ptr<OpenJob> opening_, queued_open_, choosing_;
    std::shared_ptr<OpenJob> open_report_;
    void report_open(std::shared_ptr<OpenJob> job, Message preference = {});
    void retry_open(bool choose);
    void locate_open();
    unsigned long open_id_{};
    int open_event_{-1};
    void begin_open(std::vector<FileItem> items, bool choose, bool compare = false);
    void queue_open(std::shared_ptr<OpenJob> job);
    void finish_open();
    void cancel_open();
    bool valid_open(const OpenJob &job) const;
    void show_apps(std::shared_ptr<OpenJob> job);
    struct TerminalPlan;
    std::shared_ptr<TerminalPlan> terminal_plan_;
    void open_terminal(bool selection = false);
    void launch_terminal(std::shared_ptr<TerminalPlan> plan);
    void toggle_hidden();
    enum class NameEdit { Inactive, Folder, DirectoryTree, Document, SaveTemplate, Link, Rename, BatchRename, Paste };
    void locate_link(const FileItem &item, bool enter);
    void repair_link(const FileItem &item);
    void repair_links(bool selected);
    void map_links(FileOperations::Request scan);
    void choose_link_destination();
    void publish_links();
    void preview_link(FileOperations::Request request, unsigned long navigation);
    void apply_link(FileOperations::Request request, bool open);
    void update_link_preview();
    FileOperations::Request selection_edit_{};
    void run_rename_batch(FileOperations::Request batch);
    bool editing_name() const { return name_edit_ != NameEdit::Inactive; }
    void end_name_edit();
    void prompt_delete_selected();
    void confirm_trash_selection(bool restore, bool choose_base = false);
    void prompt_trash_action(bool empty);
    void run_trash_action(FileOperations::Request request);
    void undo_last();
    void load_history(bool present);
    void recover_operation(FileOperations::Operation action);
    void history_action(bool forget);
    void apply_history(FileOperations::HistoryEntry entry, bool forget);
    LocalButton history_action_{tr("Recovery and undo history", "Odzyskiwanie i historia cofania")};
    std::vector<FileOperations::HistoryEntry> undo_history_;
    FileOperations::Operation active_operation_{};
    void refresh_trashes(bool initial = false);
    std::string trash_for(const std::string &path) const;
    bool in_trash() const { return !trash_for(current_path_).empty(); }
    bool protected_path(const std::string &path) const;
    void copy_selected(bool cut);
    void duplicate_selected();
    LocalButton find_copies_{tr("Find duplicates in folder", "Znajdź duplikaty w katalogu")};
    LocalButton find_selected_{tr("Duplicates in selection", "Duplikaty w zaznaczeniu")};
    void find_duplicates(bool selection);
    LocalButton usage_folder_{tr("Folder usage…", "Zajętość katalogu…")}, usage_selection_{tr("Selection usage…", "Zajętość zaznaczenia…")};
    LocalButton purge_selected_{tr("Permanently delete selected…", "Usuń zaznaczone trwale…")};
    void scan_usage(bool selection);
    enum class UsageAction { Locate, Trash, Move };
    void usage_action(UsageAction action);
    void check_usage_files(std::vector<FileOperations::DiskUsage::Branch> files, FileOperations::Source root,
                           unsigned long navigation, FileOperations::Source destination = {});
    void prepare_purge();
    LocalButton compare_{tr("Compare folders…", "Porównaj katalogi…")};
    void choose_directory();
    void run_comparison(FileOperations::Request request);
    void confirm_duplicates();
    bool prepare_drag_selection(std::vector<FileOperations::Source> &sources, Message &error) const;
    bool receive_drop(const std::vector<std::string> &paths);
    void start_transfer_group(FileOperations::Request request);
    void resume_transfer(FileOperations::Request request);
    void redirect_transfer();
    void finish_transfer(FileOperations::Result result, bool current);
    void show_report(FileOperations::Result result, FileOperations::Request retry = {});
    LocalButton clipboard_document_{tr("Document from clipboard…  Ctrl+Shift+V", "Dokument ze schowka…  Ctrl+Shift+V")};
    void paste_clipboard(const std::string &name = {}, bool document_only = false);
    void begin_name_edit(NameEdit mode, const std::string &initial = {});
    void finish_name_edit();
    void run_directory_tree(FileOperations::Request request);
    bool selected_item(FileItem &item) const;
    void show_properties();
    void find_hard_links();
    void hard_link_action(bool split);
    void run_properties(bool apply);
    void measure_properties(unsigned long generation);
    void show_actions(SzpontUI::Point at, bool context, bool item = true);
    void selection_state();
    void dismiss_properties();
    void layout_controls();
    void go_up();
    void visit(int direction);
    void navigation_state();
    std::string expand_user_path(const std::string &raw) const;

    std::string home_dir_;
    std::string trash_root_;
    std::vector<std::string> volume_trashes_;
    std::string current_path_;
    Message error_;
    std::vector<Session::Entry> history_;
    int history_index_{-1};
    std::vector<PlaceItem> shortcuts_;
    std::vector<FileItem> files_;
    std::vector<size_t> visible_;
    std::map<std::string, file_version_t> selected_;
    std::string anchor_, cursor_, first_selected_;
    void select_row(int row, bool all = false, bool toggle = false);
    size_t hidden_count_{0};

    std::shared_ptr<LocalList> places_{std::make_shared<LocalList>()};
    std::shared_ptr<FileList> list_{std::make_shared<FileList>()};
    std::shared_ptr<LocalInput> path_{std::make_shared<LocalInput>()};
    std::shared_ptr<LocalInput> search_{std::make_shared<LocalInput>()};
    std::shared_ptr<LocalInput> new_folder_name_{std::make_shared<LocalInput>()};
    std::shared_ptr<ToolHint> hint_;
    std::shared_ptr<ActionMenu> menu_;
    std::map<std::string, file_version_t> menu_selection_;
    std::optional<ViewProject> menu_project_;
    std::shared_ptr<ToolButton> back_, forward_, up_, refresh_, recursive_btn_, contents_btn_, case_btn_, reveal_btn_,
        new_folder_btn_, new_document_btn_, rename_btn_, copy_btn_, cut_btn_, paste_btn_, trash_btn_, undo_btn_,
        restore_btn_, restore_to_btn_, empty_btn_, mode_, sort_btn_, direction_btn_, more_, pin_, unpin_;
    std::vector<LocalButton *> overflow_;
    std::vector<SzpontUI::Rect> dividers_;
    SzpontUI::Rect places_title_;
    LocalButton open_action_{tr("Open  Enter", "Otwórz  Enter")}, inspect_{tr("Properties  Alt+Enter", "Właściwości  Alt+Enter")};
    LocalButton browse_project_{tr("Browse folder", "Przeglądaj katalog")};
    LocalButton open_project_{tr("Open project in SzpontView", "Otwórz projekt w SzpontView")};
    LocalButton import_project_{tr("Import into SzpontView library", "Importuj do biblioteki SzpontView")};
    LocalButton create_link_{tr("Create symbolic link…", "Utwórz dowiązanie symboliczne…")}, locate_target_{tr("Show link target in folder", "Pokaż cel w katalogu")};
    LocalButton repair_selected_{tr("Repair selected links…", "Napraw zaznaczone dowiązania…")}, repair_tree_{tr("Repair links in folder…", "Napraw dowiązania w katalogu…")};
    std::shared_ptr<LocalButton> link_mode_{std::make_shared<LocalButton>(tr("Relative", "Względne"))};
    std::shared_ptr<LocalButton> folder_mode_{std::make_shared<LocalButton>(tr("Hierarchy", "Hierarchia"))};
    std::shared_ptr<SzpontUI::ListBox> link_preview_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<LocalList> template_list_{std::make_shared<LocalList>()};
    bool absolute_link_{};
    std::string link_text_;
    std::shared_ptr<LocalButton> home_btn_{std::make_shared<LocalButton>(tr("Home  Alt+Home", "Katalog domowy  Alt+Home"))};
    std::shared_ptr<LocalButton> new_window_{std::make_shared<LocalButton>(tr("New window  Ctrl+T", "Nowe okno  Ctrl+T"))};
    std::shared_ptr<LocalButton> open_folders_{std::make_shared<LocalButton>(tr("Open folders in windows  Ctrl+Shift+T", "Otwórz katalogi w oknach  Ctrl+Shift+T"))};
    std::shared_ptr<LocalButton> terminal_btn_{std::make_shared<LocalButton>("Terminal  F4")};
    LocalButton terminal_tabs_{tr("Open in terminal tabs…  Shift+F4", "Otwórz w kartach terminala…  Shift+F4")};
    std::shared_ptr<LocalButton> hidden_btn_{std::make_shared<LocalButton>(tr("Hidden files  Ctrl+H", "Ukryte pliki  Ctrl+H"))};
    LocalButton restore_windows_{tr("Restore windows on startup", "Przywracaj okna przy starcie")};
    LocalButton retry_review_{tr("Resume session merge…", "Wznów scalanie sesji…")};
    std::shared_ptr<LocalButton> duplicate_btn_{std::make_shared<LocalButton>(tr("Duplicate  Ctrl+D", "Powiel  Ctrl+D"))};
    std::shared_ptr<LocalButton> open_with_btn_{std::make_shared<LocalButton>(tr("Open with…  F3", "Otwórz za pomocą…  F3"))};
    LocalButton compare_action_{tr("Compare text or images  F7", "Porównaj tekst lub obrazy  F7")};
    std::shared_ptr<AppChooser> chooser_;
    std::shared_ptr<DocumentConflict> documents_;
    std::shared_ptr<TrashReport> report_;
    std::shared_ptr<PropertyPanel> properties_;
    std::shared_ptr<LocalButton> create_folder_btn_{std::make_shared<LocalButton>(tr("Create", "Utwórz"))};
    std::shared_ptr<LocalButton> cancel_folder_btn_{std::make_shared<LocalButton>(tr("Cancel", "Anuluj"))};
    std::shared_ptr<LocalDialog> dialog_{std::make_shared<LocalDialog>()};
    SzpontUI::Rect status_;
    bool grid_{true};
    bool show_hidden_{false};
    NameEdit name_edit_{NameEdit::Inactive};
    struct Selection {
        std::string path;
        unsigned long navigation{};
        file_version_t source{}, directory{};
    } edit_target_;
    bool capture_selection(const FileItem &item, Selection &target);
    void refresh_operation(Message message, const std::string &select = {}, file_version_t created = {});
    void reveal_name(const std::string &name);
    struct Paste {
        unsigned long navigation{}, owner{}, transaction{};
        file_version_t directory{}, source{};
        std::string path;
        bool cut{};
    } conflict_;
    void choose_clipboard_document(Paste request, SzpontUI::X11Backend::SelectionData data);
    using ClipboardSnapshot = std::shared_ptr<const SzpontUI::X11Backend::SelectionData>;
    void pick_clipboard_target(ClipboardSnapshot snapshot, std::string initial);
    void save_clipboard_document(ClipboardSnapshot snapshot, SzpontUI::FilePicker::SaveTarget target);
    void receive_paste(Paste request, const std::string &name, const SzpontUI::X11Backend::SelectionData &data);
    void paste_status(const Message &message);
    using Completion = std::function<void(FileOperations::Result, FileOperations::RemovePlan, bool)>;
    void start_operation(FileOperations::Request request, Completion completion);
    void launch_operation(FileOperations::Request request, Completion completion);
    void poll_operation();
    void release_cut(const FileOperations::Result &result);
    SzpontUI::X11Backend::FileOffer cut_offer_;
    std::vector<file_version_t> cut_parents_;
    bool conflict_dialog_{};
    void show_conflict(const Paste &offer, const std::string &name);
    FileOperations::Executor executor_;
    Completion completion_;
    SzpontUI::TimerId operation_timer_{};
    unsigned long operation_navigation_{}, operation_request_{}, request_serial_{}, cut_owner_{};
    Message operation_label_, progress_text_;
    bool closing_{};
    bool approved_{};
    std::shared_ptr<SessionPanel> session_panel_;
    std::shared_ptr<LocalButton> cancel_operation_{std::make_shared<LocalButton>(tr("Cancel", "Anuluj"))};
    unsigned long navigation_{};
    bool waiting_{};
};

} // namespace Szponter
