#pragma once

#include <SzpontTerminal/TerminalWidget.hpp>
#include "ClosedTabHistory.hpp"
#include "TerminalLocale.hpp"
#include <cstdio>
#include <map>
#include <optional>
#include <set>

namespace SzponTerm {

struct SessionDirectory {
    std::string path;
    file_version_t identity{};
    uint64_t id{};
    std::string name{};
    bool failed{};
    std::string launch_shell{}; // Runtime only; saved sets follow the account profile.
    PaneSlot slot{};
};

struct WindowLayout {
    std::vector<SessionDirectory> dirs;
    size_t active{};
    uint64_t id{}, order{};
};

class TerminalTabs;
class TerminalDialog;
struct ClosedTabQueue;
struct HistoryOperation;
struct ClosedProblem {
    std::string reason;
    size_t pane{};
    bool empty() const { return reason.empty(); }
    PromptText description() const;
};
struct RestoreOperation;
struct DocumentSetImport;
struct DocumentTarget;
enum class HistoryEdit;
struct LayoutIds {
    uint64_t next_id{};
    std::set<uint64_t> used_ids;
    uint64_t allocate_id(uint64_t requested = 0);
};

// Each open copy has its own ID namespace, including detached windows.
struct SessionSet : LayoutIds {
    std::string name, saved;
    std::vector<WindowLayout> baseline;
    bool incomplete{}, merged{};
};

struct Workspace {
    bool checked_documents{};
    SzpontUI::Size size;
    bool isolated{}; // Command and explicit-directory launches never own the account session.
    bool save_on_close{}, partial_restore{};
    file_version_t version{}, directory{};
    // Last local snapshot corresponding to version. Remote-only tabs need
    // not have live PTYs when the user stays open after a merged save.
    std::vector<WindowLayout> baseline, closed;
    bool needs_merge{}, unreadable{};
    uint64_t next_order{};
    LayoutIds ids;
    std::shared_ptr<RestoreOperation> restore;
    std::shared_ptr<ClosedTabQueue> history;
    struct NanoWriter {
        std::weak_ptr<SzpontTerminal::TerminalWidget> view;
        file_version_t version;
        std::string path;
    };
    std::vector<NanoWriter> nano_writers;
    bool editing_in_nano(const file_version_t &version, const std::string &path);
    std::map<TerminalTabs *, std::shared_ptr<SzpontUI::Window>> windows;
    TerminalTabs *create(const std::string &title = {});
    void retire(TerminalTabs *tabs, int status);
};

class TerminalTabs final : public SzpontUI::Widget {
public:
    TerminalTabs(SzpontUI::Window &window, Workspace &workspace);
    ~TerminalTabs() override;
    void add_tab(const std::vector<std::string> &command = {}, const std::string &title = {}, int completion = -1);
    void open_project(const std::string &path, std::string prefix, std::string base,
                      const std::string &title, file_version_t expected = {});
    void open_documents(const std::string &path, bool positions, const std::string &base,
                        const std::string &title = {}, file_version_t expected = {});
    void open_directories(const std::vector<std::string> &paths,
                          const std::vector<std::string> &command = {}, const std::string &title = {});
    void restore_session(const std::string &title = {}, const std::string &set = {}, bool startup = false,
                         const std::string &merge_payload = {});
    void finish_session_write();
    void language_changed();
    void launch_error(const PromptText &message);
    void close_window();
    void sync_attention();
    bool paste_paths(const std::vector<std::string> &paths);
    void arrange(SzpontUI::Rect bounds) override;

private:
    using Tab = std::shared_ptr<SzpontTerminal::TerminalWidget>;
    using HistoryEntry = std::shared_ptr<const ClosedTab>;
    std::optional<ClosedTabHistory> closed_tabs_; // menu snapshot only
    file_version_t history_version_{};
    std::map<const SzpontTerminal::TerminalWidget *, std::shared_ptr<HistoryOperation>> closing_history_;
    std::set<const SzpontTerminal::TerminalWidget *> checking_history_;
    void queue_history(std::shared_ptr<HistoryOperation> operation);
    static void pump_history(Workspace &workspace);
    void read_closed(HistoryEdit edit, std::function<void(TerminalTabs &, HistoryOperation &)> callback);
    void display_history(ClosedTabHistory history, int selected = 0);
    std::map<uint64_t, ClosedTab> marked_;
    std::map<uint64_t, ClosedProblem> availability_;
    std::vector<ClosedTab> reopening_;
    std::vector<std::pair<Tab, SessionDirectory>> staged_panes_;
    void reopen_pane(HistoryEntry entry);
    std::shared_ptr<SzpontUI::FilePicker> history_picker_;
    bool reviewing_history_{}, reopen_failed_{};
    void review_closed(HistoryEntry entry, const PromptText &problem, size_t index);
    void reopen_next();
    void finish_reopen(HistoryEntry entry, std::string failure);
    void finish_retire();
    bool waiting_history_{};
    void show_history();
    void select_history(int index);
    void reopen_tab();
    void forget_closed(const HistoryEntry &entry);
    void start_tab(const std::vector<std::string> &command, const std::string &title,
                   SessionDirectory directory, HistoryEntry reopening = {}, int completion = -1);
    void restore_next();
    void choose_documents(bool positions);
    void recover_documents(bool startup);
    void discard_documents(std::shared_ptr<DocumentSetImport> draft);
    DocumentTarget document_target();
    void load_documents(DocumentTarget target, const std::string &path, bool positions,
                        const std::string &base, const std::string &title, file_version_t expected);
    void insert_documents(const DocumentSetImport &draft);
    void scan_documents(std::shared_ptr<DocumentSetImport> draft);
    void recheck_document(std::shared_ptr<DocumentSetImport> original, size_t record, int index, std::string path);
    void review_conflict(int index);
    void select_conflict(int index);
    void open_editor_batch(DocumentSetImport &draft);
    void review_documents(int index = 0);
    void select_document(int index);
    void next_document();
    size_t document_capacity() const;
    std::shared_ptr<SzpontUI::FilePicker> document_picker_;
    std::shared_ptr<DocumentSetImport> preview_, launching_, document_report_;
    std::shared_ptr<DocumentSetImport> scanning_;
    SzpontUI::TimerId scan_timer_{};
    void retry_tab(Tab tab);
    void choose_directory(Tab retry = {});
    void launch_saved(Tab tab, std::string error = {});
    void clear_session();
    using Review = std::vector<SzpontTerminal::TerminalSession::Activity>;
    bool begin_session_commit(Review approved, uint64_t close_generation);
    struct SessionWrite;
    using Job = std::shared_ptr<SessionWrite>;
    void run_session_job(Job job);
    void session_result(Job job);
    void apply_restore(Job job);
    void recover_restore(Job job);
    void review_restore(Job job);
    void repair_restore(Job job);
    void start_restore(Job job);
    void resume_layout(WindowLayout layout, const std::string &title);
    void settle_restore();
    void restore_ended(const SzpontTerminal::TerminalWidget *view);
    void review_merge(Job job, bool initial);
    void retry_merge();
    void merge_next();
    Job merging_, merge_report_;
    bool merge_new_tab_{};
    void review_directories(Job job, int selected = 0);
    void prompt_prefix(Job job, bool destination);
    void select_repair(int index);
    Job repair_job_;
    std::vector<size_t> repair_rows_;
    std::shared_ptr<SzpontUI::ListBox> repairs_;
    void manage_sets();
    void show_sets(Job job);
    void select_set(int index);
    void prompt_transfer(Job job, bool exporting);
    void edit_import(Job job, int index);
    void import_set(Job job);
    void prompt_set(Job job, bool rename);
    void save_set(Job job);
    void set_result(Job job);
    WindowLayout snapshot(bool &incomplete);
    std::shared_ptr<SessionSet> set_;
    LayoutIds &ids() { return set_ ? static_cast<LayoutIds &>(*set_) : workspace_.ids; }
    bool partial_restore() const { return set_ ? set_->incomplete : workspace_.partial_restore; }
    Job menu_job_;
    std::function<void(std::string)> submit_input_;
    Job write_;
    bool stay_open_{}, close_after_spawn_{};
    SzpontUI::TimerId write_timer_{}, directory_timer_{};
    std::map<const SzpontTerminal::TerminalWidget *, SessionDirectory> shell_dirs_;
    void remember_directory(const Tab &tab);
    void session_notice(const PromptText &message);
    Workspace &workspace_;
    uint64_t window_id_{}, window_order_{};
    uint64_t restore_window_{};
    std::weak_ptr<RestoreOperation> restore_operation_;
    bool session_busy() const;
    enum class WindowAction { NewShell, DetachTab, DetachPane };
    void new_window(WindowAction action);
    void transfer_view(const Tab &view, TerminalTabs &dest);
    void adopt_tab(Tab tab, bool shell, bool background = false, std::optional<PaneSlot> detached = {},
                   int split_index = -1);
    void retire(int status);
    bool retired_{};
    struct LaunchOptions {
        std::vector<std::string> command;
        std::string title;
        std::string error{};
        bool restored{};
    };
    struct LaunchRequest {
        SessionDirectory directory;
        LaunchOptions options;
        Tab existing{};
    };
    std::vector<LaunchRequest> restore_dirs_;
    std::map<const SzpontTerminal::TerminalWidget *, LaunchOptions> retry_options_;
    size_t failed_spawns_{};
    size_t restore_index_{}, restore_active_{};
    std::weak_ptr<SzpontTerminal::TerminalWidget> restored_active_;
    void attach_tab(Tab tab, bool shell, bool background = false, int split_index = -1);
    Tab pending_;
    void request_close(Tab target, const Review &approved = {}, bool committed = false,
                       std::optional<uint64_t> close_generation = {}, bool entire_tab = false);
    void remove_tab(SzpontTerminal::TerminalWidget *view);
    bool unlink_pane(int index, SzpontTerminal::TerminalWidget *view);
    void switch_tab(int index);
    void move_active(int destination);
    void cancel_drag();
    int insertion_slot() const;
    void drag_scroll();
    void rename_tab(Tab tab);
    void apply_name(Tab tab, std::string name);
    PromptText tab_caption(const SzpontTerminal::TerminalWidget &tab) const;
    void layout_tabs(bool reveal_active);
    void scroll_tabs(int delta);
    void toggle_sessions();
    void show_actions(Tab tab);
    struct MenuAction {
        const char *message;
        std::function<void(TerminalTabs &)> invoke;
    };
    std::vector<MenuAction> actions_;
    void refresh_choices();
    struct Transcript;
    std::shared_ptr<Transcript> transcript_;
    void choose_transcript();
    void show_transcript(int selected);
    void select_transcript(int index);
    void refresh_sessions();
    bool viewing(const SzpontTerminal::TerminalWidget *tab) const;
    void set_window_attention(bool requested);
    void hide_sessions();
    void open_preferences();
    void shortcut(SzpontUI::KeyEvent &event, bool application);
    void sync_window_title();
    void update_hints();
    bool tab_bar_visible(bool adding = false) const;
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_mouse_up(SzpontUI::MouseEvent &event) override;
    void on_mouse_wheel(SzpontUI::MouseEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

    SzpontUI::Window &window_;
    SzpontUI::ConnectionId profile_connection_{};
    struct Pane { Tab view; PaneSlot slot; };
    struct TerminalTab {
        std::vector<Pane> panes;
        Tab selected;
        bool contains(const SzpontTerminal::TerminalWidget *view) const;
        void select(Tab view);
        void collapse(size_t preferred = 0);
    };
    std::vector<TerminalTab> tabs_;
    std::vector<Tab> all_panes() const;
    Tab current() const { return tabs_[active_tab_].selected; }
    void sync_pane_focus();
    void split_pane(bool columns);
    enum class FolderScope { Pane, ActiveTab, Selection, Project };
    struct FolderSource {
        std::weak_ptr<SzpontTerminal::TerminalWidget> view;
        pid_t leader;
        size_t tab, pane;
        PromptText title;
        PromptText label() const;
        SessionDirectory directory;
        bool selected{};
        std::string problem{};
    };
    std::vector<FolderSource> folder_sources_;
    bool exporting_folders_{};
    std::shared_ptr<SzpontUI::FilePicker> project_picker_;
    struct ProjectExport;
    std::shared_ptr<ProjectExport> failed_project_;
    void pick_project_target(std::shared_ptr<ProjectExport> job);
    void save_project(std::shared_ptr<ProjectExport> job);
    void recover_project();
    struct ProjectImport;
    uint64_t project_request_{};
    std::shared_ptr<ProjectImport> project_review_, project_launch_, project_retry_;
    void choose_project(bool clipboard);
    void map_project(std::shared_ptr<ProjectImport> project, std::optional<std::string> prefix = {});
    void review_project(std::shared_ptr<ProjectImport> project, int index = 0);
    void select_project(int index);
    void next_project_folder();
    void export_folders(std::vector<FolderSource> sources);
    bool current_folder(const FolderSource &source) const;
    void browse_folders(FolderScope scope, Tab origin = {});
    void show_folders(int index);
    void select_folder(int index);
    void open_folders(std::vector<FolderSource> sources);
    enum class PaneAction { NewTab, NewWindow, Columns, Rows };
    struct PaneTarget {
        PaneAction action;
        std::weak_ptr<SzpontTerminal::TerminalWidget> anchor;
        PromptText label;
    };
    std::vector<PaneTarget> pane_targets_;
    void choose_pane_target();
    void move_pane(PaneTarget target);
    void cycle_pane(int step);
    void arrange_panes();
    bool has_bell(const Tab &selected) const;
    struct Divider { SzpontUI::Rect box, area; std::string prefix; bool columns; };
    std::vector<Divider> dividers_;
    std::optional<Divider> resizing_;
    std::map<const SzpontTerminal::TerminalWidget *, std::string> names_;
    std::shared_ptr<SzpontUI::TextBox> name_input_{std::make_shared<SzpontUI::TextBox>()};
    PromptText input_hint_;
    void set_input_hint(PromptText hint) {
        input_hint_ = std::move(hint);
        name_input_->set_placeholder(input_hint_.text());
    }
    std::weak_ptr<SzpontTerminal::TerminalWidget> editing_, dragged_;
    SzpontUI::Point drag_pos_{};
    SzpontUI::TimerId drag_timer_{};
    std::set<SzpontTerminal::TerminalWidget *> unread_bells_;
    bool attention_requested_{};
    XID state_atom_{}, attention_atom_{};
    std::shared_ptr<TerminalDialog> dialog_;
    std::weak_ptr<SzpontTerminal::TerminalWidget> reviewed_tab_;
    std::weak_ptr<SzpontUI::Object> previous_focus_;
    bool closing_window_{};
    int active_tab_{};
    int first_tab_{};
    bool tabs_painted_{};
    std::shared_ptr<SzpontUI::ListBox> sessions_;
    SzpontUI::Rect tab_bar_rect_;
    struct TabHit {
        Tab tab;
        SzpontUI::Rect box;
        SzpontUI::Rect close_box;
    };
    std::vector<TabHit> tab_hits_;
    SzpontUI::Rect prev_btn_, next_btn_, sessions_btn_;
    SzpontUI::Rect new_tab_btn_;
    SzpontUI::Rect find_btn_;
    SzpontUI::Rect zoom_out_btn_;
    SzpontUI::Rect zoom_in_btn_;
    SzpontUI::Rect clear_btn_;
    SzpontUI::Rect prefs_btn_;

    // Standalone terminal preferences dialog
    std::shared_ptr<SzpontUI::Window> prefs_win_;
    std::function<void()> refresh_preferences_;
    using ResumeClose = std::function<void()>;
    std::function<bool(ResumeClose)> defer_exit_;
    bool waiting_preferences_{};
    int exit_status_{};
};

} // namespace SzponTerm
