#pragma once

#include "FileOperations.hpp"
#include <functional>
#include <map>
#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <stdio.h>
#include <string>
#include <sys/types.h>
#include <vector>
#include <sys/stat.h>

namespace Szponter {

class AppChooser;
class DocumentConflict;
class TrashReport;
class PropertyPanel;

class FileList : public SzpontUI::ListBox {
public:
    SzpontUI::KeyModifiers modifiers{};
    bool pointer{};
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
    size_t match_line{}, match_column{};
    std::string excerpt{};
    timespec modified{};
    file_version_t parent{};
};

class SzponterWindow : public SzpontUI::Window {
public:
    SzponterWindow(int width = 880, int height = 560, const std::string &initial_path = "",
                   const file_version_t *expected = nullptr);
    ~SzponterWindow() override;
    std::function<int(const std::string &, const file_version_t *)> open_window;
    void navigate_to(const std::string &path);
    void focus_files() { list_->set_focus(); }

protected:
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    struct PlaceItem {
        std::string label;
        std::string path;
        std::string icon;
    };

    void setup_xdg_places();
    enum class Route { Open, Bookmark, History, Refresh, Parent, Initial };
    struct BookmarkEdit;
    std::unique_ptr<BookmarkEdit> bookmark_edit_;
    SzpontUI::TimerId bookmark_timer_{};
    std::vector<std::string> bookmarks_;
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
    void cancel_scan();
    void restore_location();
    void update_filter(const std::string &select_name = {}, bool preserve_view = false,
                       const std::string &top = {});
    struct Scan;
    enum class SortBy { Name, Size, Modified, Type };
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
    std::unique_ptr<Search> job_;
    std::vector<FileItem> local_files_;
    SzpontUI::TimerId search_timer_{};
    unsigned long query_generation_{};
    bool recursive_{}, search_pending_{};
    bool resort_results_{}, refresh_results_{};
    bool search_contents_{}, match_case_{};
    std::string search_status_;
    void toggle_search();
    void restart_search(bool preserve = false);
    void poll_search();
    void stop_search();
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
    bool unavailable_{false}, dirty_{false};
    void open_item(const FileItem &item);
    void open_windows(bool selected);
    void open_selection(bool choose);
    struct OpenJob;
    std::shared_ptr<OpenJob> opening_, queued_open_, choosing_;
    unsigned long open_id_{};
    int open_event_{-1};
    void begin_open(std::vector<FileItem> items, bool choose);
    void queue_open(std::shared_ptr<OpenJob> job);
    void finish_open();
    void cancel_open();
    bool valid_open(const OpenJob &job) const;
    void show_apps(std::shared_ptr<OpenJob> job);
    void open_terminal();
    void toggle_hidden();
    enum class NameEdit { Inactive, Folder, Document, Rename, BatchRename, Paste };
    FileOperations::Request rename_batch_{};
    void run_rename_batch(FileOperations::Request batch);
    bool editing_name() const { return name_edit_ != NameEdit::Inactive; }
    void end_name_edit();
    void prompt_delete_selected();
    void confirm_trash_selection(bool restore);
    void prompt_trash_action(bool empty);
    void run_trash_action(FileOperations::Request request);
    void undo_last();
    struct UndoGroup {
        std::vector<FileOperations::TrashItem> trash;
        FileOperations::Receipts transfers;
    };
    std::vector<UndoGroup> undo_history_;
    FileOperations::Operation active_operation_{};
    void refresh_trashes(bool initial = false);
    std::string trash_for(const std::string &path) const;
    bool in_trash() const { return !trash_for(current_path_).empty(); }
    bool protected_path(const std::string &path) const;
    void copy_selected(bool cut);
    void duplicate_selected();
    bool prepare_drag_selection(std::vector<FileOperations::Source> &sources, std::string &error) const;
    bool receive_drop(const std::vector<std::string> &paths);
    void start_transfer_group(FileOperations::Request request);
    void finish_transfer(FileOperations::Result result, bool current);
    void show_report(FileOperations::Result result, FileOperations::Request retry = {});
    void paste_clipboard(const std::string &name = {});
    void begin_name_edit(NameEdit mode, const std::string &initial = {});
    void finish_name_edit();
    bool selected_item(FileItem &item) const;
    void show_properties(bool menu);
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
    std::string error_;
    std::vector<std::string> history_;
    int history_index_{-1};
    std::vector<PlaceItem> shortcuts_;
    std::vector<FileItem> files_;
    std::vector<size_t> visible_;
    std::map<std::string, file_version_t> selected_;
    std::string anchor_, cursor_;
    void select_row(int row, bool all = false, bool toggle = false);
    size_t hidden_count_{0};

    std::shared_ptr<SzpontUI::ListBox> places_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::Button> pin_{std::make_shared<SzpontUI::Button>("Pin  Ctrl+⇧D")};
    std::shared_ptr<SzpontUI::Button> unpin_{std::make_shared<SzpontUI::Button>("Unpin")};
    std::shared_ptr<FileList> list_{std::make_shared<FileList>()};
    std::shared_ptr<SzpontUI::TextBox> path_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::TextBox> search_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::Button> recursive_btn_{std::make_shared<SzpontUI::Button>("Subfolders")};
    std::shared_ptr<SzpontUI::Button> contents_btn_{std::make_shared<SzpontUI::Button>("Contents")};
    std::shared_ptr<SzpontUI::Button> case_btn_{std::make_shared<SzpontUI::Button>("Match case")};
    std::shared_ptr<SzpontUI::Button> reveal_btn_{std::make_shared<SzpontUI::Button>("Show in folder")};
    std::shared_ptr<SzpontUI::TextBox> new_folder_name_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::Button> back_{std::make_shared<SzpontUI::Button>("Back")};
    std::shared_ptr<SzpontUI::Button> forward_{std::make_shared<SzpontUI::Button>("Next")};
    std::shared_ptr<SzpontUI::Button> up_{std::make_shared<SzpontUI::Button>("Up")};
    std::shared_ptr<SzpontUI::Button> home_btn_{std::make_shared<SzpontUI::Button>("Home")};
    std::shared_ptr<SzpontUI::Button> refresh_{std::make_shared<SzpontUI::Button>("Refresh")};
    std::shared_ptr<SzpontUI::Button> new_window_{std::make_shared<SzpontUI::Button>("New window  Ctrl+T")};
    std::shared_ptr<SzpontUI::Button> open_folders_{std::make_shared<SzpontUI::Button>("Open folders in windows  Ctrl+Shift+T")};
    std::shared_ptr<SzpontUI::Button> new_folder_btn_{std::make_shared<SzpontUI::Button>("New folder")};
    std::shared_ptr<SzpontUI::Button> new_document_btn_{std::make_shared<SzpontUI::Button>("New document")};
    std::shared_ptr<SzpontUI::Button> terminal_btn_{std::make_shared<SzpontUI::Button>("Terminal")};
    std::shared_ptr<SzpontUI::Button> hidden_btn_{std::make_shared<SzpontUI::Button>("Hidden")};
    std::shared_ptr<SzpontUI::Button> mode_{std::make_shared<SzpontUI::Button>("List view")};
    std::shared_ptr<SzpontUI::Button> sort_btn_{std::make_shared<SzpontUI::Button>("Sort: Name")};
    std::shared_ptr<SzpontUI::Button> direction_btn_{std::make_shared<SzpontUI::Button>("Ascending")};
    std::shared_ptr<SzpontUI::Button> rename_btn_{std::make_shared<SzpontUI::Button>("Rename")};
    std::shared_ptr<SzpontUI::Button> copy_btn_{std::make_shared<SzpontUI::Button>("Copy")};
    std::shared_ptr<SzpontUI::Button> duplicate_btn_{std::make_shared<SzpontUI::Button>("Duplikuj  Ctrl+D")};
    std::shared_ptr<SzpontUI::Button> cut_btn_{std::make_shared<SzpontUI::Button>("Cut")};
    std::shared_ptr<SzpontUI::Button> paste_btn_{std::make_shared<SzpontUI::Button>("Paste")};
    std::shared_ptr<SzpontUI::Button> trash_btn_{std::make_shared<SzpontUI::Button>("Trash")};
    std::shared_ptr<SzpontUI::Button> undo_btn_{std::make_shared<SzpontUI::Button>("Cofnij  Ctrl+Z")};
    std::shared_ptr<SzpontUI::Button> restore_btn_{std::make_shared<SzpontUI::Button>("Restore")};
    std::shared_ptr<SzpontUI::Button> empty_btn_{std::make_shared<SzpontUI::Button>("Empty Trash")};
    std::shared_ptr<SzpontUI::Button> open_with_btn_{std::make_shared<SzpontUI::Button>("Open with…  F3")};
    std::shared_ptr<AppChooser> chooser_;
    std::shared_ptr<DocumentConflict> documents_;
    std::shared_ptr<TrashReport> report_;
    std::shared_ptr<SzpontUI::Button> file_menu_{std::make_shared<SzpontUI::Button>("Plik ▾")};
    std::shared_ptr<PropertyPanel> properties_;
    std::shared_ptr<SzpontUI::Button> create_folder_btn_{std::make_shared<SzpontUI::Button>("Create")};
    std::shared_ptr<SzpontUI::Button> cancel_folder_btn_{std::make_shared<SzpontUI::Button>("Cancel")};
    std::shared_ptr<SzpontUI::DialogPanel> dialog_{std::make_shared<SzpontUI::DialogPanel>()};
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
    void refresh_operation(std::string message, const std::string &select = {}, file_version_t created = {});
    void reveal_name(const std::string &name);
    struct Paste {
        unsigned long navigation{}, owner{}, transaction{};
        file_version_t directory{}, source{};
        std::string path;
        bool cut{};
    } conflict_;
    void receive_paste(Paste request, const std::string &name, const SzpontUI::X11Backend::SelectionData &data);
    void paste_status(const std::string &message);
    using Completion = std::function<void(FileOperations::Result, FileOperations::RemovePlan, bool)>;
    void start_operation(FileOperations::Request request, Completion completion);
    void poll_operation();
    void release_cut(const FileOperations::Result &result);
    SzpontUI::X11Backend::FileOffer cut_offer_;
    bool conflict_dialog_{};
    void show_conflict(const Paste &offer, const std::string &name);
    FileOperations::Executor executor_;
    Completion completion_;
    SzpontUI::TimerId operation_timer_{};
    unsigned long operation_navigation_{}, operation_request_{}, request_serial_{}, cut_owner_{};
    std::string operation_label_, progress_text_;
    bool closing_{};
    std::shared_ptr<SzpontUI::Button> cancel_operation_{std::make_shared<SzpontUI::Button>("Cancel")};
    unsigned long navigation_{};
    bool waiting_{};
};

} // namespace Szponter
