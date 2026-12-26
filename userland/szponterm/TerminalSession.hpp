#pragma once

#include <cstdint>
#include <deque>
#include <functional>
#include <string>
#include <string_view>
#include <sys/types.h>
#include <vector>

namespace SzponTerm {

constexpr uint32_t DEFAULT_BG_COLOR = 0x00000000u;
constexpr uint32_t DEFAULT_FG_COLOR = 0x00000001u;

enum CellAttr : uint16_t {
    AttrBold      = 1 << 0,
    AttrUnderline = 1 << 1,
    AttrReverse   = 1 << 2,
    AttrDim       = 1 << 3,
    AttrItalic    = 1 << 4,
    AttrStrike    = 1 << 5,
    AttrBlink     = 1 << 6,
};

enum class CursorShape { Block, Underline, Beam };

struct Cell {
    uint32_t codepoint{' '};
    uint32_t fg{DEFAULT_FG_COLOR};
    uint32_t bg{DEFAULT_BG_COLOR};
    uint16_t attrs{0};
};

struct TermCoord {
    int line{0}; // Unified index: [0 .. scrollback_count) = scrollback, [scrollback_count .. total) = active grid
    int col{0};

    bool operator==(const TermCoord &o) const { return line == o.line && col == o.col; }
    bool operator!=(const TermCoord &o) const { return !(*this == o); }
    bool operator<(const TermCoord &o) const { return line != o.line ? line < o.line : col < o.col; }
};

struct SearchMatch {
    int line{0};
    int start_col{0};
    int length{0};
};

class TerminalSession {
public:
    TerminalSession();
    ~TerminalSession();

    bool spawn(int cols, int rows, const std::string &shell_path,
               const std::vector<std::string> &exec_args = {},
               const std::string &custom_title = {});
    void close_session();

    bool read_pty();
    bool check_exited();
    void write_input(std::string_view data);
    void paste(std::string_view text);
    void send_mouse_sgr(int button_code, int col, int row, bool pressed);
    void resize(int cols, int rows);
    void clear_scrollback_and_screen();

    void set_scrollback_limit(int limit);
    void scroll_by(int delta);
    void scroll_to(int offset);

    int master_fd() const { return master_fd_; }
    pid_t child_pid() const { return child_pid_; }
    bool alive() const { return alive_; }
    int cols() const { return cols_; }
    int rows() const { return rows_; }
    int cursor_x() const { return cursor_x_; }
    int cursor_y() const { return cursor_y_; }
    bool cursor_visible() const { return cursor_visible_; }
    CursorShape cursor_shape() const { return cursor_shape_; }
    bool alt_screen() const { return alt_screen_; }
    bool app_cursor() const { return app_cursor_; }
    bool bracketed_paste() const { return bracketed_paste_; }
    bool mouse_tracking() const { return mouse_tracking_; }
    bool sgr_mouse() const { return sgr_mouse_; }
    const std::string &title() const { return title_; }

    int scrollback_count() const { return static_cast<int>(scrollback_.size()); }
    int scroll_offset() const { return scroll_offset_; }
    int total_lines() const { return scrollback_count() + rows_; }
    int visible_first_line() const;

    const std::vector<Cell> *row_at(int abs_line) const;
    const std::vector<Cell> &visible_row(int screen_row) const;

    std::string extract_text(TermCoord a, TermCoord b) const;
    std::pair<TermCoord, TermCoord> word_bounds_at(int abs_line, int col) const;
    std::vector<SearchMatch> search(std::string_view query) const;

    std::function<void()> on_dirty;
    std::function<void(const std::string &)> on_title_changed;
    std::function<void()> on_bell;
    std::function<void()> on_closed;
    std::function<void(bool)> on_write_pending;
    std::function<void(int)> on_input_error;

private:
    enum class ParserState { Normal, Esc, Csi, Osc, OscEsc, Charset };

    void reset_terminal();
    void reset_attributes();
    void clear_line(int row, int start_col, int end_col, bool default_attrs);
    void clear_all(bool default_attrs);
    void push_scrollback(const std::vector<Cell> &row);
    void scroll_up(int count);
    void scroll_down(int count);
    void insert_lines(int count);
    void delete_lines(int count);
    void insert_chars(int count);
    void delete_chars(int count);
    void erase_chars(int count);
    void set_alt_screen(bool enable);
    void handle_sgr();
    void handle_csi(char final_char);
    void put_byte(uint8_t byte);
    void put_codepoint(uint32_t cp);

    int master_fd_{-1};
    pid_t child_pid_{-1};
    bool alive_{false};

    int cols_{96};
    int rows_{28};
    int cursor_x_{0};
    int cursor_y_{0};
    int top_margin_{0};
    int bottom_margin_{27};

    int saved_x_{0};
    int saved_y_{0};
    uint32_t saved_fg_{DEFAULT_FG_COLOR};
    uint32_t saved_bg_{DEFAULT_BG_COLOR};
    uint16_t saved_attrs_{0};
    int main_x_{0}, main_y_{0};
    uint32_t main_fg_{DEFAULT_FG_COLOR}, main_bg_{DEFAULT_BG_COLOR};
    uint16_t main_attrs_{0};

    uint32_t cur_fg_{DEFAULT_FG_COLOR};
    uint32_t cur_bg_{DEFAULT_BG_COLOR};
    uint16_t cur_attrs_{0};
    bool cursor_visible_{true};
    CursorShape cursor_shape_{CursorShape::Block};
    bool app_cursor_{false};
    bool auto_wrap_{true};
    bool alt_screen_{false};
    bool bracketed_paste_{false};
    bool mouse_tracking_{false};
    bool sgr_mouse_{false};

    std::vector<std::vector<Cell>> grid_;
    std::vector<std::vector<Cell>> main_grid_;
    std::deque<std::vector<Cell>> scrollback_;
    int scrollback_limit_{5000};
    int scroll_offset_{0};

    ParserState state_{ParserState::Normal};
    int csi_args_[16]{};
    int csi_argc_{0};
    bool csi_private_{false};
    bool csi_space_{false};
    std::string osc_buf_;

    std::string pending_input_;
    size_t input_offset_{0};
    bool write_failed_{false};
    void enqueue_input(std::string_view data, bool bracketed);
    void flush_input();
    uint32_t utf8_min_{0};
    uint32_t utf8_cp_{0};
    uint32_t last_graphic_{0};
    int utf8_rem_{0};

    std::string title_{"SzponTerm"};
};

} // namespace SzponTerm
