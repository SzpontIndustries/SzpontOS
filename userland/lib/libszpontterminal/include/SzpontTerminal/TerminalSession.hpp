#pragma once
#include <optional>

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <vector>

namespace SzpontUI { struct RegionalSettings; }

namespace SzpontTerminal {

constexpr uint32_t DEFAULT_BG_COLOR = 0x00000000u;
constexpr uint32_t DEFAULT_FG_COLOR = 0x00000001u;
// Cell colors are default tokens, palette references, or opaque ARGB.
constexpr uint32_t INDEXED_COLOR_BASE = 0x100u;

enum CellAttr : uint16_t {
    AttrBold      = 1 << 0,
    AttrReverse   = 1 << 2,
    AttrDim       = 1 << 3,
    AttrItalic    = 1 << 4,
    AttrStrike    = 1 << 5,
    AttrBlink     = 1 << 6,
};

enum class CursorShape { Block, Underline, Beam };
enum class UnderlineStyle : uint8_t { Off, Single, Double, Wavy, Dotted, Dashed };

struct Underline {
    uint32_t color{DEFAULT_FG_COLOR}; // Inherit the rendered foreground, including reverse video.
    UnderlineStyle style{};
};

struct TermCoord {
    int line{0}; // Unified index: history followed by the active grid.
    int col{0};

    bool operator==(const TermCoord &o) const { return line == o.line && col == o.col; }
    bool operator!=(const TermCoord &o) const { return !(*this == o); }
    bool operator<(const TermCoord &o) const { return line != o.line ? line < o.line : col < o.col; }
};

struct Hyperlink {
    std::string address, id;
    std::string path; // Absolute, decoded once; empty for copy-only addresses.
    TermCoord first{-1, 0}, last{}; // Only inferred links span coordinates.
    size_t line{}, column{}; // One-based document position; zero for plain opens.
    file_version_t version{}, parent{}; // Snapshot for inferred local links.
};
using Link = std::shared_ptr<const Hyperlink>;
using Directory = std::shared_ptr<const std::string>;

struct Cell {
    uint32_t codepoint{' '};
    uint32_t fg{DEFAULT_FG_COLOR};
    uint32_t bg{DEFAULT_BG_COLOR};
    uint16_t attrs{0};
    bool printed{}; // A typed space occupies a position; grid padding does not.
    uint8_t width{1}; // 0 is the trailing column of a width-2 graphic.
    Underline underline{};
    // Immutable suffix shared by history, REP and frozen DEC 2026 frames.
    static constexpr size_t max_suffix = 16;
    std::shared_ptr<const std::u32string> suffix{};
    Link link{};
    Directory directory{};
    std::string utf8() const;
};

struct SearchMatch {
    TermCoord first, last; // Inclusive, including the final graphic's full width.
    // Half-open columns on one physical row, excluding any soft-wrap gap.
    std::pair<int, int> columns(int line, int extent) const;
};

struct Selection {
    TermCoord anchor, end;
    bool active{};
    // Keep both edges of the initial unit when a drag reverses direction.
    std::optional<std::pair<TermCoord, TermCoord>> origin{};
    bool rectangular{};
    // Half-open physical span, expanded only on rows intersecting a wide graphic.
    std::pair<int, int> columns(int line, const std::vector<Cell> &cells) const;
    void extend(std::pair<TermCoord, TermCoord> base, std::pair<TermCoord, TermCoord> target);
    void invalidate(TermCoord first, TermCoord last);
    void drop_front(int count);
};

class TerminalSession : public std::enable_shared_from_this<TerminalSession> {
public:
    TerminalSession();
    ~TerminalSession();

    bool spawn(int cols, int rows, const std::string &shell_path,
               const std::vector<std::string> &exec_args = {},
               const std::string &custom_title = {}, int cell_width = 0, int cell_height = 0,
               const std::string &directory = {});
    std::string working_directory() const;
    struct Activity {
        pid_t leader{-1}, foreground{-1};
        bool command{}, uncertain{}, alternate{};
        std::vector<pid_t> jobs;
        bool at_risk() const {
            return command || uncertain || alternate || foreground != leader || !jobs.empty();
        }
        bool operator==(const Activity &other) const {
            return leader == other.leader && foreground == other.foreground &&
                   command == other.command && uncertain == other.uncertain &&
                   alternate == other.alternate && jobs == other.jobs;
        }
    };
    Activity activity() const;
    // Continue dispatching read_pty/check_exited until on_closed.
    void close_session();
    bool closing() const { return bool(shutdown_); }

    TerminalSession(const TerminalSession &) = delete;
    TerminalSession &operator=(const TerminalSession &) = delete;
    void feed(std::string_view bytes);
    bool read_pty();
    bool check_exited();
    void write_input(std::string_view data);
    void set_input_focus(bool focused);
    void paste(std::string_view text);
    void send_mouse(int button_code, int col, int row, bool pressed, size_t repeat = 1);
    void resize(int cols, int rows, int cell_width = 0, int cell_height = 0);
    void cancel_resize();
    void clear_scrollback_and_screen();

    void set_scrollback_limit(int limit);
    void scroll_by(int delta);
    void scroll_to(int offset);
    std::optional<int> navigate_command(bool previous); // Exit status at destination.
    std::optional<std::string> command_output() const;

    int master_fd() const { return master_fd_; }
    pid_t child_pid() const { return child_pid_; }
    bool alive() const { return alive_; }
    // Raw wait status; -1 if the host reaped the child first.
    std::optional<int> exit_status() const { return exit_status_; }
    int cols() const { return cols_; }
    int rows() const { return rows_; }
    int cursor_x() const { return frame_ ? frame_->x : screen_.cursor.x; }
    int cursor_y() const { return frame_ ? frame_->y : screen_.cursor.y; }
    bool cursor_visible() const { return frame_ ? frame_->cursor_visible : screen_.appearance.visible; }
    CursorShape cursor_shape() const { return frame_ ? frame_->shape : live_shape(); }
    bool cursor_blink() const { return frame_ ? frame_->blink : live_blink(); }
    bool alt_screen() const { return alt_screen_; }
    bool alt_scroll() const { return alt_scroll_; }
    bool app_keypad() const { return app_keypad_; }
    bool app_cursor() const { return app_cursor_; }
    bool bracketed_paste() const { return bracketed_paste_; }
    int modify_other_keys() const { return modify_other_keys_; }
    int mouse_tracking() const { return mouse_tracking_; }
    bool sgr_mouse() const { return sgr_mouse_; }
    const std::string &title() const { return frame_ ? frame_->title : title_; }

    int scrollback_count() const { return alt_screen_ ? 0 : static_cast<int>(scrollback_.size()); }
    int scroll_offset() const { return frame_ ? frame_->offset : screen_.offset; }
    int total_lines() const { return scrollback_count() + rows_; }
    int visible_first_line() const;
    Selection &selection() { return screen_.selection; }

    const std::vector<Cell> *row_at(int abs_line) const;
    const std::vector<Cell> &visible_row(int screen_row) const;

    std::string extract_text(TermCoord a, TermCoord b) const;
    enum class ExportRange { Selection, History, MatchingLines };
    // Capture on the PTY dispatch thread. Never return a truncated document.
    std::optional<std::string> export_snapshot(ExportRange range, std::string_view query = {},
        bool case_sensitive = false, bool whole_words = false, bool regex = false) const;
    std::pair<TermCoord, TermCoord> word_bounds_at(int abs_line, int col) const;
    std::vector<SearchMatch> search(std::string_view query, bool case_sensitive = false,
                                    bool whole_words = false, bool regex = false) const;

    std::function<void()> on_dirty;
    std::function<void(const std::string &)> on_title_changed;
    std::function<void()> on_bell;
    std::function<void(int)> on_closed;
    std::function<void(int)> on_pty_error;
    std::function<void()> on_hangup;
    std::function<void(bool)> on_write_pending;
    std::function<void(int)> on_input_error;

private:
    friend class TerminalWidget;
    struct SearchIndex {
        bool case_sensitive, whole_words;
        struct Regex;
        std::shared_ptr<Regex> regex;
        std::string error;
        std::u32string pattern;
        std::vector<size_t> failure;
        struct Cursor {
            std::vector<TermCoord> starts;
            size_t next{}, matched{};
        } history;
        std::deque<SearchMatch> matches, head_candidates;
        size_t history_matches{};
        int scanned{}, origin{};
        uint64_t epoch{}, dropped{};
        SearchIndex(std::string_view query, bool case_sensitive, bool whole_words, bool regex);
    };
    bool scan(SearchIndex &index, int budget) const;
    bool scan_regex(SearchIndex &index, int budget) const;
    struct SearchExport {
        struct Line { std::string text; size_t hits{}; };
        struct Group { size_t first, last, hits; bool selected; };
        std::vector<Line> lines;
        std::vector<Group> groups;
        size_t before{}, after{};
        void regroup(size_t preceding, size_t following);
        std::optional<std::string> selected_text() const;
    };
    SearchExport matching_lines(const SearchIndex &index) const;
    int last_history_line() const;
    std::pair<TermCoord, TermCoord> logical_bounds(int line) const;
    uint64_t text_revision_{}, history_epoch_{}, dropped_rows_{};
    bool begin_spawn(int cols, int rows, const std::string &shell_path,
                     const std::vector<std::string> &args, const std::string &title,
                     int cell_width, int cell_height, const std::string &directory,
                     std::shared_ptr<const SzpontUI::RegionalSettings> region,
                     std::optional<file_version_t> approved = {});
    std::optional<int> finish_spawn(bool block);
    void abort_spawn();
    int ready_fd_{-1};
    static constexpr int spawn_timeout_ms = 5000;
    std::chrono::steady_clock::time_point spawn_deadline_;
    std::string pending_title_;
    enum class Stage { Pty, Directory, Environment, Signals, Attempt, Exec, Handshake };
    struct Report { Stage stage; int code; } report_{};
    size_t received_{};
    bool attempted_{};
    std::optional<int> early_exit_;
    const char *spawn_stage() const;
    std::optional<std::string> extract_range(const Selection &range, size_t limit, bool trim = true) const;
    bool validate_paste(std::string_view text);
    pid_t foreground_group() const;
    // A reset (including spawn) or a mode round trip invalidates a review
    // even if the state looks identical at the next PTY dispatch.
    uint64_t paste_epoch_{};
    template<typename T> void set_input_mode(T &mode, T value) {
        if (mode != value) ++paste_epoch_;
        mode = value;
    }
    void begin_close(Activity targets);
    int release_pty();
    enum class ParserState { Normal, Esc, Intermediate, Csi, IgnoreCsi, String, StringEsc };

    void reset_terminal(bool preserve_history = false);
    void reset_attributes();
    void clear_line(int row, int start_col, int end_col, bool default_attrs);
    void clear_all(bool default_attrs);
    struct Row {
        explicit Row(int cols = 0) : cells(cols) {}
        std::vector<Cell> cells;
        bool wrapped{}; // The following physical row continues this one.
        bool padded{}; // Soft wrap before a wide graphic with one column left.
        int extent() const;
    };
    const Row &line_at(int line) const;
    TermCoord graphic_at(TermCoord p) const;
    TermCoord step_graphic(TermCoord p, int direction, bool cross_break) const;
    std::pair<TermCoord, TermCoord> unit_at(TermCoord p, int clicks) const;
    void break_before(int row);
    void trim_history(int limit);
    void push_scrollback(const Row &row);
    void scroll_up(int count);
    void shift_anchors(int top, int delta, bool columns = false);
    void scroll_down(int count);
    void insert_lines(int count);
    void delete_lines(int count);
    void insert_chars(int count);
    void delete_chars(int count);
    void erase_chars(int count);
    void set_alt_screen(int mode, bool enable);
    void fit_screen(int cols, int rows);
    void reflow(int cols, int rows);
    void restore_cursor();
    void home();
    void index_line(bool reverse = false);
    void tabulate(int count, bool reverse = false);
    void handle_sgr();
    void handle_osc(bool bell);
    void set_link(std::string_view fields);
    void set_output_directory(std::string path);
    Directory output_directory_;
    std::string observed_directory_;
    std::vector<std::weak_ptr<const std::string>> directories_;
    Link infer_path(TermCoord point) const;
    struct DocumentScan {
        Selection range;
        int next{}, stop{};
        uint64_t dropped{}, epoch{};
        std::string text;
        std::vector<TermCoord> positions;
        Link explicit_link;
        bool truncated{};
    };
    std::vector<Hyperlink> scan_documents(DocumentScan &scan, int budget) const;
    Link path_at(TermCoord point);
    TermCoord path_point_{-1, 0};
    uint64_t path_revision_{};
    Link cached_path_;
    std::chrono::steady_clock::time_point path_expiry_{};
    std::vector<std::weak_ptr<const Hyperlink>> links_;
    void command_marker(std::string_view marker);
    struct Command {
        // Half-open boundaries A (prompt), B (input), C (output), D (end).
        std::array<TermCoord, 4> points{};
        int count{}, status{};
        uint64_t id{};
    };
    const Command *selected_command() const;
    void drop_command_rows(int count);
    // DEC 2026 retains only the viewport. Parsing, history eviction and
    // device reports continue against the live screens and palette.
    struct Frame {
        std::vector<std::vector<Cell>> rows;
        Selection selection;
        int history, offset, x, y;
        bool cursor_visible, blink, alternate;
        CursorShape shape;
        std::array<uint32_t, 256> palette;
        std::array<uint32_t, 3> colors;
        std::string title;
        std::chrono::steady_clock::time_point deadline;
        bool needs_paint{true};
    };
    std::optional<Frame> frame_;
    uint64_t sync_timer_{};
    void begin_update();
    void end_update();
    void expire_update();
    int displayed_history() const { return frame_ ? frame_->history : scrollback_count(); }
    uint32_t displayed_color(int slot) const {
        return frame_ ? frame_->colors[slot] : dynamic_color(slot);
    }
    std::array<uint32_t, 256> palette_{};
    // OSC 10, 11, 12: foreground, background, cursor. Zero means inherit.
    std::array<uint32_t, 3> profile_colors_{0xFFDCFCE7, 0xFF06120E, 0xFF22E568};
    std::array<uint32_t, 3> overrides_{};
    uint32_t dynamic_color(int slot) const {
        return overrides_[slot] ? overrides_[slot] : profile_colors_[slot];
    }
    uint32_t resolve_color(uint32_t value) const {
        if (value == DEFAULT_FG_COLOR) return displayed_color(0);
        if (value == DEFAULT_BG_COLOR) return displayed_color(1);
        if (value - INDEXED_COLOR_BASE < palette_.size())
            return (frame_ ? frame_->palette : palette_)[value - INDEXED_COLOR_BASE];
        return value;
    }
    void handle_csi(char final_char);
    void put_byte(uint8_t byte);
    void put_codepoint(uint32_t cp);
    void put_graphic(Cell graphic, bool widening = false);

    int master_fd_{-1};
    termios initial_modes_{};
    pid_t child_pid_{-1};
    bool alive_{false};
    std::optional<int> exit_status_;
    bool direct_command_{};
    bool hung_up_{};
    struct Shutdown;
    std::shared_ptr<Shutdown> shutdown_;
    void detach();

    void apply_resize();
    bool schedule_resize(int delay);
    winsize requested_{}, confirmed_{};
    uint64_t resize_timer_{};
    unsigned resize_retries_{};
    int cols_{96};
    int rows_{28};
    struct Cursor {
        int x{}, y{};
        int reflow_delta{}; // Logical row relative to the clamped grid position.
        uint32_t fg{DEFAULT_FG_COLOR}, bg{DEFAULT_BG_COLOR};
        uint16_t attrs{};
        Underline underline{};
        bool graphics[2]{};
        bool shift_out{}, origin{}, wrap_pending{};
        bool auto_wrap{true};
    };
    // Keep application overrides separate from both the profile and DECSC.
    struct CursorAppearance {
        std::optional<CursorShape> shape;
        std::optional<bool> blink;
        bool visible{true};
    };
    enum class ClusterState { Closed, Open, AfterJoiner };
    struct Screen {
        CursorAppearance appearance;
        std::vector<Row> grid;
        Cursor cursor, saved;
        Selection selection;
        int top{}, bottom{};
        int offset{};
        TermCoord view_anchor{-1, 0};
        TermCoord search_anchor{-1, 0};
        std::deque<Command> commands;
        int command_origin{}; // Lazy front eviction, rebased during reflow.
        uint64_t next_command{}, selected_command{};
        Cell last_graphic{};
        Link link;
        ClusterState cluster{};
        bool at_margin{}; // Last print reached the edge with DECAWM disabled.
    } screen_, inactive_;

    CursorShape profile_shape_{CursorShape::Block};
    bool profile_blink_{true};
    CursorShape live_shape() const { return screen_.appearance.shape.value_or(profile_shape_); }
    bool live_blink() const { return screen_.appearance.blink.value_or(profile_blink_); }
    bool app_cursor_{false};
    bool app_keypad_{};
    bool insert_mode_{};
    bool tabs_[256]{};
    bool alt_screen_{false};
    bool alt_scroll_{false};
    bool bracketed_paste_{false};
    int modify_other_keys_{};
    bool focus_reporting_{};
    bool input_focused_{};
    int mouse_tracking_{0};
    bool sgr_mouse_{false};

    std::deque<Row> scrollback_;
    int scrollback_limit_{5000};

    ParserState state_{ParserState::Normal};
    // Flat fields, with -1 for omissions and a flag for each preceding ':'.
    static constexpr int max_csi_fields = 64;
    int csi_args_[max_csi_fields]{};
    bool csi_sub_[max_csi_fields]{};
    int csi_argc_{0};
    char csi_prefix_{};
    char csi_intermediate_{};
    char intermediate_{};
    bool osc_{}, dcs_{}, oversized_{};
    std::string string_buf_;

    std::string pending_input_;
    size_t input_offset_{0};
    bool write_failed_{false};
    bool accepts_input() const {
        return alive_ && !hung_up_ && !closing() && child_pid_ > 1 && master_fd_ >= 0;
    }
    void enqueue_input(std::string_view data, bool bracketed, bool reply = false, size_t repeat = 1);
    void flush_input();
    uint32_t utf8_min_{0};
    uint32_t utf8_cp_{0};
    int utf8_rem_{0};

    std::string title_{"SzpontTerminal"};
};

} // namespace SzpontTerminal
