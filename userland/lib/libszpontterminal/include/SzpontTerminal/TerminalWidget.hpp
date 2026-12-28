#pragma once

#include <SzpontTerminal/TerminalSession.hpp>
#include <SzpontTerminal/TerminalProfile.hpp>
#include <SzpontUI/SzpontUI.hpp>
#include <array>
#include <chrono>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace SzpontTerminal {

class TerminalWidget final : public SzpontUI::Widget {
public:
    enum class Mode { Interactive, Preview };
    explicit TerminalWidget(Mode mode = Mode::Interactive);
    ~TerminalWidget() override;

    bool start(const std::vector<std::string> &command = {}, const std::string &title = {},
               const std::string &directory = {});
    void start_async(const std::vector<std::string> &command, const std::string &title,
                     const std::string &directory, std::function<void(bool)> complete,
                     std::optional<file_version_t> approved = {});
    void set_start_notice(std::string message) { start_notice_ = std::move(message); update(); }
    const std::string &start_error() const { return start_error_; }
    std::string working_directory() const {
        return closing() ? std::string{} : state_.session->working_directory();
    }
    TerminalSession::Activity activity() const { return state_.session->activity(); }
    bool closing() const { return close_requested_; }
    bool finished() const { return state_.session->exit_status().has_value(); }
    std::string exit_label() const;
    void restart();
    void request_close(TerminalSession::Activity reviewed);
    void set_preview(const TerminalProfile &draft, std::string_view sample);
    const std::string &title() const { return state_.session->title(); }
    bool search_open() const { return search_open_; }
    SzpontUI::Signal<const std::string &> title_changed;
    SzpontUI::Signal<int> process_exited; // waitpid status, -1 if reaped by host
    SzpontUI::Signal<int> error;          // errno
    SzpontUI::Signal<const std::string &> start_failed;
    SzpontUI::Signal<> metrics_changed;
    SzpontUI::Signal<> bell;
    SzpontUI::Signal<SzpontUI::KeyEvent &, bool> shortcut; // application cursor/keypad mode
    void add_menu_action(std::string label, std::function<void()> action);

    void toggle_search();
    void restore_input_focus();
    void sync_input_focus();
    void zoom(int delta);
    void reset_zoom();
    void copy_selection();
    void export_text(TerminalSession::ExportRange range);
    bool transcript_source() const { return !closing() && !starting_ && state_.session->alive(); }
    const char *append_transcript(std::string &document, bool history) const;
    void export_transcript(std::string document);
    void notify_transcript_cancelled() { show_notice("Transcript export cancelled"); }
    bool export_pending() const {
        return search_review_ || exporting_ || export_needs_review() || (replace_dialog_ && replace_dialog_->is_visible()) ||
               (export_picker_ && export_picker_->is_visible());
    }
    void paste_clipboard();
    void paste_clipboard_paths();
    bool paste_paths(const std::vector<std::string> &paths);
    void cancel_paste();
    void clear_active();
    void arrange(SzpontUI::Rect bounds) override;

    int cell_width() const { return cell_w_; }
    int cell_height() const { return cell_h_; }
    SzpontUI::Size chrome_size() const;

    struct Palette {
        SzpontUI::Color bg;
        SzpontUI::Color fg;
        SzpontUI::Color cursor;
        SzpontUI::Color cursor_text;
        SzpontUI::Color chrome_bg;
        SzpontUI::Color chrome_border;
        SzpontUI::Color accent;
    };

    Palette current_palette() const;

protected:
    void on_paint(SzpontUI::Painter &painter) override;
    void on_mouse_down(SzpontUI::MouseEvent &event) override;
    void on_mouse_move(SzpontUI::MouseEvent &event) override;
    void on_mouse_leave(SzpontUI::MouseEvent &event) override;
    void on_mouse_up(SzpontUI::MouseEvent &event) override;
    void on_mouse_wheel(SzpontUI::MouseEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;
    void on_focus_in(SzpontUI::Event &event) override;
    void on_focus_out(SzpontUI::Event &event) override;

private:
    // Only UI identifiers are translated. Dynamic fields are appended verbatim.
    struct Message {
        enum class Kind { Identifier, Literal, ExportError };
        struct Part {
            Kind kind;
            std::string value;
            int code{};
        };
        std::vector<Part> parts;
        Message() = default;
        Message(const char *id);
        static Message literal(std::string text);
        std::string text() const;
        bool empty() const { return parts.empty(); }
        void clear() { parts.clear(); }
        Message &operator+=(const Message &part) {
            parts.insert(parts.end(), part.parts.begin(), part.parts.end());
            return *this;
        }
        friend Message operator+(Message left, const Message &part) { left += part; return left; }
        Message operator+(const std::string &data) const { return *this + literal(data); }
        Message operator+(const char *id) const { return *this + Message(id); }
    };
    static Message export_error(int code);
    void translate_controls();
    void present_dialog(Message title, Message detail, Message action, std::function<void()> accept,
                        Message alternative = {}, std::function<void()> other = {});
    std::function<void()> refresh_dialog_;
    Palette profile_palette() const;
    void sync_profile_defaults();
    void publish_selection(SzpontUI::X11Backend::Channel channel);
    struct ExportJob;
    struct BookmarkPanel;
    std::unique_ptr<BookmarkPanel> bookmarks_;
    void open_bookmarks();
    void bookmark_key(SzpontUI::KeyEvent &event);
    void paint_bookmarks(SzpontUI::Painter &p);
    struct SearchReview;
    std::unique_ptr<SearchReview> search_review_;
    void show_search_controls(bool visible);
    void paint_search_review(SzpontUI::Painter &p);
    void search_review_key(uint32_t key);
    void begin_export(std::optional<TerminalSession::ExportRange> range);
    void pick_export(std::optional<TerminalSession::ExportRange> range, std::string text);
    void pick_destination(std::shared_ptr<ExportJob> job, std::string suggestion = {});
    void review_append(std::shared_ptr<ExportJob> job);
    void choose_export_format(std::shared_ptr<ExportJob> job, bool endings = false);
    void cancel_export();
    void start_export(std::shared_ptr<ExportJob> job);
    void confirm_export();
    void review_export();
    enum class ExportRetry { SameName, Elsewhere };
    void retry_export(const std::shared_ptr<ExportJob> &job, ExportRetry choice);
    void find_export(bool startup);
    std::string export_cursor_;
    void focus_input();
    void show_notice(Message message);
    std::shared_ptr<SzpontUI::FilePicker> export_picker_;
    std::shared_ptr<SzpontUI::DialogPanel> replace_dialog_;
    std::shared_ptr<ExportJob> exporting_;
    std::shared_ptr<ExportJob> transcript_replace_;
    // Uncertain publication permits a separate copy, never a blind overwrite.
    std::shared_ptr<ExportJob> failed_export_;
    std::shared_ptr<ExportJob> unresolved_export_;
    bool export_needs_review() const { return failed_export_ || unresolved_export_; }
    std::shared_ptr<ExportJob> recent_menu_;
    void recent_exports();
    void present_recent(std::shared_ptr<ExportJob> job);
    void review_exports(const ExportJob &job);
    void export_selection(uint32_t key, const SzpontUI::FilePicker::OpenFile *located = nullptr);
    void select_recent(size_t row);
    void locate_export(std::shared_ptr<ExportJob> job);
    void show_menu(SzpontUI::Point anchor, int preferred_width);
    SzpontUI::TimerId export_timer_{};
    void request_paste(SzpontUI::X11Backend::Channel channel);
    struct DocumentJob;
    std::shared_ptr<SzpontUI::FilePicker> document_picker_;
    std::shared_ptr<DocumentJob> document_;
    enum class DocumentPaste { Contents, Paths };
    void pick_document(DocumentPaste kind);
    void read_document(std::shared_ptr<DocumentJob> job);
    void request_clipboard_paths(std::shared_ptr<DocumentJob> job, bool confirming);
    bool finish_path_paste(std::string text, uint64_t epoch, pid_t group,
                           std::shared_ptr<DocumentJob> document = {});
    bool prepare_paste(std::string text, uint64_t epoch, pid_t group,
                       std::shared_ptr<DocumentJob> document = {});
    void confirm_paste();
    void commit_paste();
    void switch_paste_encoding();
    void paint_paste(SzpontUI::Painter &painter);
    void page_paste(bool forward);
    struct PasteReview {
        uint64_t epoch{};
        pid_t foreground{};
        std::string text;
        Message summary;
        std::shared_ptr<DocumentJob> document;
        std::vector<size_t> pages{0};
        size_t next{};
        SzpontUI::Rect cancel, confirm, encoding{};
    };
    struct HistoryBrowse {
        bool marked{}, sticky{};
        int column{}, cols{};
        uint64_t revision{};
        std::optional<std::string> text;
    };
    struct ViewState {
        explicit ViewState(std::shared_ptr<TerminalSession> initial = std::make_shared<TerminalSession>())
            : session(std::move(initial)) {}
        std::shared_ptr<TerminalSession> session;
        std::optional<PasteReview> review;
        std::optional<HistoryBrowse> browse;
        bool requesting_paste{};
        bool opening_link{};
        uint64_t search_revision{};
        SzpontUI::TimerId search_timer{};
        bool search_pending{}, reveal_match{}, select_latest{};
        int search_steps{};
        std::string displayed_title;
        Message notice_message;
        SzpontUI::TimerId notice_timer{};
        std::optional<TerminalSession::SearchIndex> search;
        int active_match{-1};
        int mouse_buttons{};
        TermCoord last_mouse{-1, -1};
        bool alternate{};
    };

    bool launch(const std::vector<std::string> &command, const std::string &title,
                const std::string &directory, std::function<void(bool)> complete,
                std::optional<file_version_t> approved = {});
    bool commit_start(int code, const std::vector<std::string> &command, const std::string &title);
    std::shared_ptr<TerminalSession> starting_;
    SzpontUI::TimerId start_timer_{};
    std::string start_error_, start_notice_;
    Message start_failure_;
    void stop_events();
    bool cursor_focused() const;
    void sync_blink();
    void tick_cursor_blink();
    void apply_profile(const TerminalProfile &profile);
    void update_font_metrics();
    void update_layout_metrics();
    void run_search(int steps = 0, bool preserve_anchor = false);
    void refresh_search();
    void copy_match();
    std::shared_ptr<SzpontUI::GlyphBitmap> resolve_glyph(uint32_t codepoint);
    bool draw_special_glyph(SzpontUI::Painter &painter, uint32_t cp, SzpontUI::Rect cell,
                            SzpontUI::Color color);
    TermCoord hit_cell(SzpontUI::Point pos) const;
    Link link_at(SzpontUI::Point pos) const;
    using OpenResult = std::function<void(const char *)>;
    struct LinkJob;
    void start_open(std::shared_ptr<LinkJob> job, OpenResult complete);
    void open_selection(bool containing_folder);
    void open_link(const Hyperlink &link, bool containing_folder = false, bool exact_name = false,
                   OpenResult complete = {});
    struct DocumentReview;
    std::shared_ptr<DocumentReview> links_;
    void review_documents();
    void scan_documents();
    void paint_documents(SzpontUI::Painter &p);
    void document_key(uint32_t key);
    void open_next_document();
    void diagnostic_job(bool checking);
    void invalidate_diagnostics();
    SzpontUI::Point pointer_{-1, -1};
    Link pressed_link_, menu_link_;
    int link_rows() const { return !menu_link_ ? 0 : menu_link_->path.empty() ? 1 : 3; }
    size_t menu_rows() const;
    int menu_row_height_{1};
    void report_mouse(SzpontUI::MouseEvent &event, int code, bool release = false, size_t repeat = 1);
    bool send_special_key(uint32_t sym, SzpontUI::KeyModifiers mods, std::string_view text = {}, size_t repeat = 1);
    void reset_blink();
    void show_toast(Message text);
    void paint_terminal(SzpontUI::Painter &painter, const Palette &pal);
    void paint_scrollbar(SzpontUI::Painter &painter, const Palette &pal);
    void paint_status_bar(SzpontUI::Painter &painter, const Palette &pal);
    void paint_context_menu(SzpontUI::Painter &painter, const Palette &pal);

    Mode mode_;
    std::string preview_sample_;
    ViewState state_;
    bool close_requested_{};
    std::vector<std::string> command_;
    std::string custom_title_;
    SzpontUI::TimerId blink_timer_{}, child_timer_{}, bell_timer_{};
    TerminalProfile profile_;
    int font_size_override_{0};

    SzpontUI::Font mono_font_{"DejaVu Sans Mono", 14, SzpontUI::FontWeight::Regular};
    int cell_w_{8};
    int cell_h_{18};
    int baseline_{14};
    std::array<std::shared_ptr<SzpontUI::GlyphBitmap>, 128> ascii_cache_{};
    std::array<bool, 128> ascii_resolved_{};
    std::map<uint32_t, std::shared_ptr<SzpontUI::GlyphBitmap>> unicode_cache_;

    // Layout regions
    SzpontUI::Rect canvas_rect_;
    SzpontUI::Rect grid_rect_;
    SzpontUI::Rect scrollbar_rect_;
    SzpontUI::Rect status_rect_;
    SzpontUI::Rect search_bar_rect_;

    // Search overlay widgets
    bool search_open_{false};
    std::shared_ptr<SzpontUI::TextBox> search_box_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::CheckBox> search_case_{std::make_shared<SzpontUI::CheckBox>("Match case (Ctrl+I)")};
    std::shared_ptr<SzpontUI::CheckBox> search_words_{std::make_shared<SzpontUI::CheckBox>("Whole words (Ctrl+W)")};
    std::shared_ptr<SzpontUI::CheckBox> search_regex_{std::make_shared<SzpontUI::CheckBox>("Regex (Ctrl+R)")};
    std::shared_ptr<SzpontUI::Button> search_copy_{std::make_shared<SzpontUI::Button>("Copy match")};
    std::shared_ptr<SzpontUI::Button> search_export_{std::make_shared<SzpontUI::Button>("Export lines…")};
    std::shared_ptr<SzpontUI::Button> search_prev_{std::make_shared<SzpontUI::Button>("<")};
    std::shared_ptr<SzpontUI::Button> search_next_{std::make_shared<SzpontUI::Button>(">")};
    std::shared_ptr<SzpontUI::Button> search_close_{std::make_shared<SzpontUI::Button>("x")};

    // Context menu
    bool menu_open_{false};
    SzpontUI::Rect menu_rect_;
    int menu_hovered_{-1};
    std::vector<std::string> menu_items_{"Copy", "Paste", "Find", "Clear", "Zoom +", "Zoom -"};
    size_t builtin_menu_count_{};
    std::vector<std::function<void()>> menu_actions_;

    // Interaction state
    void stop_drag();
    void extend_drag();
    bool extend_keyboard(uint32_t sym);
    void toggle_history();
    void history_key(uint32_t sym, bool ctrl, bool shift);
    void reveal_history_cursor();
    bool history_selection_valid();
    SzpontUI::TimerId drag_timer_{};
    SzpontUI::Point drag_pos_{};
    bool dragging_scrollbar_{false};
    int sb_drag_y_{0};
    int sb_drag_offset_{0};
    int click_streak_{0};
    std::chrono::steady_clock::time_point last_click_time_{};
    SzpontUI::Point last_click_pos_{};
    bool cursor_blink_on_{true};
    bool bell_flash_{false};
    Message toast_text_;
    std::chrono::steady_clock::time_point toast_until_{};

    // Signal::emit copies its slots; disconnect cannot revoke an in-flight copy.
    std::shared_ptr<int> observer_lifetime_ = std::make_shared<int>(0);
    SzpontUI::ConnectionId theme_conn_{0};
    SzpontUI::ConnectionId region_conn_{0};
    SzpontUI::ConnectionId term_conn_{0};
};

} // namespace SzpontTerminal
