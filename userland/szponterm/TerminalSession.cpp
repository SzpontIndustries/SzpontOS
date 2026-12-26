#include "TerminalSession.hpp"
#include "../session_settings.h"
#include <SzpontUI/Core/Utf8.hpp>
#include <wctype.h>
#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <errno.h>
#include <fcntl.h>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>

namespace SzponTerm {

namespace {

const uint32_t g_ansi_16[16] = {
    0xFF0E171B, // 0: Black
    0xFFF87171, // 1: Red
    0xFF34D399, // 2: Green (Emerald)
    0xFFFBBF24, // 3: Yellow
    0xFF60A5FA, // 4: Blue
    0xFFF472B6, // 5: Magenta
    0xFF2DD4BF, // 6: Cyan (Turquoise)
    0xFFE2F1EE, // 7: White
    0xFF567378, // 8: Bright Black
    0xFFFB7185, // 9: Bright Red
    0xFF22E568, // 10: Bright Green
    0xFFFDE047, // 11: Bright Yellow
    0xFF38BDF8, // 12: Bright Blue
    0xFFC084FC, // 13: Bright Magenta
    0xFF5EEAD4, // 14: Bright Cyan
    0xFFFFFFFF, // 15: Bright White
};

uint32_t color_256(int idx) {
    if (idx < 0) return DEFAULT_FG_COLOR;
    if (idx < 16) return g_ansi_16[idx];
    if (idx < 232) {
        int code = idx - 16;
        int r = code / 36;
        int g = (code / 6) % 6;
        int b = code % 6;
        uint8_t cr = r ? static_cast<uint8_t>(r * 40 + 55) : 0;
        uint8_t cg = g ? static_cast<uint8_t>(g * 40 + 55) : 0;
        uint8_t cb = b ? static_cast<uint8_t>(b * 40 + 55) : 0;
        return 0xFF000000u | (static_cast<uint32_t>(cr) << 16) |
               (static_cast<uint32_t>(cg) << 8) | cb;
    }
    if (idx < 256) {
        uint8_t gray = static_cast<uint8_t>((idx - 232) * 10 + 8);
        return 0xFF000000u | (static_cast<uint32_t>(gray) << 16) |
               (static_cast<uint32_t>(gray) << 8) | gray;
    }
    return DEFAULT_FG_COLOR;
}

bool is_word_char(uint32_t cp) {
    if (cp >= '0' && cp <= '9') return true;
    if (cp >= 'A' && cp <= 'Z') return true;
    if (cp >= 'a' && cp <= 'z') return true;
    return cp == '_' || cp == '-' || cp == '.' || cp == '/' || cp == ':' || cp == '~' || cp >= 0x80;
}

} // namespace

TerminalSession::TerminalSession() {
    reset_terminal();
}

TerminalSession::~TerminalSession() {
    close_session();
}

void TerminalSession::reset_attributes() {
    cur_fg_ = DEFAULT_FG_COLOR;
    cur_bg_ = DEFAULT_BG_COLOR;
    cur_attrs_ = 0;
}

void TerminalSession::reset_terminal() {
    cols_ = std::clamp(cols_, 16, 256);
    rows_ = std::clamp(rows_, 4, 128);
    grid_.assign(rows_, std::vector<Cell>(cols_));
    main_grid_ = grid_;
    alt_screen_ = false;
    cursor_x_ = 0;
    cursor_y_ = 0;
    top_margin_ = 0;
    bottom_margin_ = rows_ - 1;
    saved_x_ = 0;
    saved_y_ = 0;
    saved_fg_ = DEFAULT_FG_COLOR;
    saved_bg_ = DEFAULT_BG_COLOR;
    saved_attrs_ = 0;
    cursor_visible_ = true;
    cursor_shape_ = CursorShape::Block;
    app_cursor_ = false;
    auto_wrap_ = true;
    bracketed_paste_ = false;
    mouse_tracking_ = false;
    sgr_mouse_ = false;
    state_ = ParserState::Normal;
    utf8_cp_ = 0;
    last_graphic_ = 0;
    utf8_rem_ = 0;
    reset_attributes();
}

bool TerminalSession::spawn(int cols, int rows, const std::string &shell_path,
                            const std::vector<std::string> &exec_args,
                            const std::string &custom_title) {
    close_session();
    cols_ = std::clamp(cols, 16, 256);
    rows_ = std::clamp(rows, 4, 128);
    reset_terminal();

    struct termios tio {};
    tio.c_iflag = ICRNL | IXON;
    tio.c_oflag = OPOST | ONLCR;
    tio.c_cflag = CS8 | CREAD;
    tio.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
    tio.c_cc[VINTR] = 0x03;
    tio.c_cc[VQUIT] = 0x1C;
    tio.c_cc[VERASE] = 0x7F;
    tio.c_cc[VKILL] = 0x15;
    tio.c_cc[VEOF] = 0x04;
    tio.c_cc[VSTART] = 0x11;
    tio.c_cc[VSTOP] = 0x13;
    tio.c_cc[VSUSP] = 0x1A;
    tio.c_cc[VMIN] = 1;
    tio.c_cc[VTIME] = 0;

    struct winsize ws {};
    ws.ws_col = static_cast<unsigned short>(cols_);
    ws.ws_row = static_cast<unsigned short>(rows_);

    int master = -1, slave = -1;
    if (openpty(&master, &slave, nullptr, &tio, &ws) < 0) {
        return false;
    }

    if (fcntl(master, F_SETFL, O_NONBLOCK) < 0 || fcntl(master, F_SETFD, FD_CLOEXEC) < 0) {
        close(master);
        close(slave);
        return false;
    }
    pid_t pid = fork();
    if (pid < 0) {
        close(master);
        close(slave);
        return false;
    }

    if (pid == 0) {
        close(master);
        if (setsid() < 0 || ioctl(slave, TIOCSCTTY, nullptr) < 0 || tcsetpgrp(slave, getpid()) < 0)
            _exit(126);

        signal(SIGINT, SIG_DFL);
        signal(SIGQUIT, SIG_DFL);
        signal(SIGTSTP, SIG_DFL);
        signal(SIGTTIN, SIG_DFL);
        signal(SIGTTOU, SIG_DFL);
        signal(SIGCONT, SIG_DFL);
        signal(SIGWINCH, SIG_DFL);
        signal(SIGHUP, SIG_DFL);
        signal(SIGCHLD, SIG_DFL);
        sigset_t empty;
        sigemptyset(&empty);
        if (sigprocmask(SIG_SETMASK, &empty, nullptr) < 0) _exit(126);

        dup2(slave, 0);
        dup2(slave, 1);
        dup2(slave, 2);
        if (slave > 2) close(slave);

        setenv("TERM", "xterm-256color", 1);
        setenv("COLORTERM", "truecolor", 1);
        // A tab can be opened long after the terminal itself was started.
        auto region = session_settings(1);
        session_read_profile(getenv("HOME"), &region);
        // setlocale(LC_ALL, "") validates every category. A stale override
        // can either select ASCII or invalidate the whole tab's UTF-8 profile.
        if (export_session_settings(&region) || unsetenv("LC_ALL") || unsetenv("LC_CTYPE") ||
            unsetenv("LC_NUMERIC") || unsetenv("LC_TIME") || unsetenv("LC_COLLATE") ||
            unsetenv("LC_MONETARY") || unsetenv("LC_MESSAGES")) {
            perror("szponterm: session environment");
            _exit(127);
        }
        // Let curses query the live PTY rather than pinning its initial size.
        unsetenv("LINES");
        unsetenv("COLUMNS");

        if (!exec_args.empty()) {
            std::vector<char *> argv;
            for (const auto &a : exec_args) argv.push_back(const_cast<char *>(a.c_str()));
            argv.push_back(nullptr);
            execvp(argv[0], argv.data());
            perror("szponterm execvp");
        } else {
            const char *sh = !shell_path.empty() ? shell_path.c_str() : getenv("SHELL");
            if (!sh || !*sh || access(sh, X_OK) != 0) sh = "/bin/sh";
            char *argv[] = {const_cast<char *>(sh), nullptr};
            execvp(sh, argv);
            perror("szponterm shell");
        }
        _exit(127);
    }

    close(slave);
    write_failed_ = false;
    master_fd_ = master;
    child_pid_ = pid;
    alive_ = true;

    if (!custom_title.empty()) {
        title_ = custom_title;
    } else if (!exec_args.empty()) {
        auto slash = exec_args[0].find_last_of('/');
        title_ = slash == std::string::npos ? exec_args[0] : exec_args[0].substr(slash + 1);
    } else {
        const char *sh = !shell_path.empty() ? shell_path.c_str() : "/bin/sh";
        const char *slash = strrchr(sh, '/');
        title_ = slash ? (slash + 1) : sh;
    }
    return true;
}

void TerminalSession::close_session() {
    pending_input_.clear();
    input_offset_ = 0;
    if (master_fd_ >= 0) {
        close(master_fd_);
        master_fd_ = -1;
    }
    if (child_pid_ > 1) {
        kill(-child_pid_, SIGHUP);
        kill(-child_pid_, SIGTERM);
        for (int i = 0; i < 4; ++i) {
            int st = 0;
            if (waitpid(child_pid_, &st, WNOHANG) == child_pid_) {
                child_pid_ = -1;
                break;
            }
            usleep(5000);
        }
        if (child_pid_ > 1) {
            kill(-child_pid_, SIGKILL);
            waitpid(child_pid_, nullptr, WNOHANG);
            child_pid_ = -1;
        }
    }
    alive_ = false;
}

bool TerminalSession::read_pty() {
    if (master_fd_ < 0) return false;
    char buf[8192];
    bool read_any = false;
    bool eof_or_err = false;
    for (;;) {
        ssize_t n = read(master_fd_, buf, sizeof(buf));
        if (n > 0) {
            read_any = true;
            for (ssize_t i = 0; i < n; ++i) put_byte(static_cast<uint8_t>(buf[i]));
        } else if (n == 0) {
            eof_or_err = true;
            break;
        } else {
            if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) break;
            eof_or_err = true;
            break;
        }
    }
    if (eof_or_err && utf8_rem_) {
        utf8_rem_ = 0;
        put_codepoint(0xfffd);
        read_any = true;
    }
    flush_input(); // POLLOUT can arrive without any terminal output.
    if (read_any && on_dirty) on_dirty();
    if (eof_or_err) {
        check_exited();
    }
    return read_any;
}

bool TerminalSession::check_exited() {
    if (!alive_ || child_pid_ <= 1) return !alive_;
    flush_input(); // Also retry a blocked paste when the child produces no output.
    int status = 0;
    pid_t res = waitpid(child_pid_, &status, WNOHANG);
    if (res == child_pid_) {
        child_pid_ = -1;
        alive_ = false;
        if (!pending_input_.empty() && on_input_error) on_input_error(EIO);
        if (auto callback = on_closed) callback();
        return true;
    }
    return false;
}

void TerminalSession::flush_input() {
    if (pending_input_.empty()) return;
    int error = 0;
    // Bound work per dispatch even when a fast reader never fills the PTY.
    for (int budget = 16; budget && input_offset_ < pending_input_.size(); --budget) {
        ssize_t n = write(master_fd_, pending_input_.data() + input_offset_,
                          std::min<size_t>(4096, pending_input_.size() - input_offset_));
        if (n > 0) {
            input_offset_ += static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else {
            error = n < 0 ? errno : EIO;
            write_failed_ = true;
            break;
        }
    }
    if (error || input_offset_ == pending_input_.size()) {
        pending_input_.clear();
        input_offset_ = 0;
    }
    if (error) write_failed_ = true;
    if (on_write_pending) on_write_pending(!pending_input_.empty());
    if (error && on_input_error) on_input_error(error);
}

void TerminalSession::write_input(std::string_view data) {
    enqueue_input(data, false);
}

void TerminalSession::paste(std::string_view text) {
    enqueue_input(text, bracketed_paste_);
}

void TerminalSession::enqueue_input(std::string_view data, bool bracketed) {
    if (!alive_ || master_fd_ < 0 || data.empty()) return;
    constexpr size_t limit = 16 * 1024 * 1024;
    constexpr std::string_view begin = "\033[200~", end = "\033[201~";
    size_t framing = bracketed ? begin.size() + end.size() : 0;
    size_t available = limit - (pending_input_.size() - input_offset_);
    if (write_failed_ || available < framing || data.size() > available - framing) {
        if (on_input_error) on_input_error(write_failed_ ? EIO : ENOBUFS);
        return;
    }
    if (input_offset_ && (input_offset_ >= pending_input_.size() / 2 ||
                          pending_input_.size() + data.size() + framing > limit)) {
        pending_input_.erase(0, input_offset_);
        input_offset_ = 0;
    }
    if (bracketed) pending_input_.append(begin);
    pending_input_.append(data);
    if (bracketed) pending_input_.append(end);
    flush_input();
    if (scroll_offset_ != 0) {
        scroll_offset_ = 0;
        if (on_dirty) on_dirty();
    }
}

void TerminalSession::send_mouse_sgr(int button_code, int col, int row, bool pressed) {
    if (!mouse_tracking_ || master_fd_ < 0) return;
    char seq[64];
    int len = 0;
    if (sgr_mouse_) {
        len = snprintf(seq, sizeof(seq), "\033[<%d;%d;%d%c",
                       button_code, col + 1, row + 1, pressed ? 'M' : 'm');
    } else if (pressed && col < 223 && row < 223) {
        len = snprintf(seq, sizeof(seq), "\033[M%c%c%c",
                       32 + button_code, 33 + col, 33 + row);
    }
    if (len > 0) write_input(std::string_view(seq, static_cast<size_t>(len)));
}

void TerminalSession::resize(int cols, int rows) {
    cols = std::clamp(cols, 16, 256);
    rows = std::clamp(rows, 4, 128);
    if (cols == cols_ && rows == rows_) return;

    std::vector<std::vector<Cell>> next_grid(rows, std::vector<Cell>(cols));
    int copy_rows = std::min(rows, rows_);
    int copy_cols = std::min(cols, cols_);
    for (int r = 0; r < copy_rows; ++r) {
        for (int c = 0; c < copy_cols; ++c) {
            next_grid[r][c] = grid_[r][c];
        }
    }
    grid_ = std::move(next_grid);

    if (alt_screen_) {
        std::vector<std::vector<Cell>> next_main(rows, std::vector<Cell>(cols));
        int mr = std::min(rows, static_cast<int>(main_grid_.size()));
        for (int r = 0; r < mr; ++r) {
            int mc = std::min(cols, static_cast<int>(main_grid_[r].size()));
            for (int c = 0; c < mc; ++c) next_main[r][c] = main_grid_[r][c];
        }
        main_grid_ = std::move(next_main);
    }

    cols_ = cols;
    rows_ = rows;
    top_margin_ = 0;
    bottom_margin_ = rows_ - 1;
    cursor_x_ = std::clamp(cursor_x_, 0, cols_ - 1);
    cursor_y_ = std::clamp(cursor_y_, 0, rows_ - 1);

    if (master_fd_ >= 0) {
        struct winsize ws {};
        ws.ws_col = static_cast<unsigned short>(cols_);
        ws.ws_row = static_cast<unsigned short>(rows_);
        ioctl(master_fd_, TIOCSWINSZ, &ws);
    }
    if (on_dirty) on_dirty();
}

void TerminalSession::clear_scrollback_and_screen() {
    scrollback_.clear();
    scroll_offset_ = 0;
    clear_all(true);
    cursor_x_ = 0;
    cursor_y_ = 0;
    if (on_dirty) on_dirty();
}

void TerminalSession::set_scrollback_limit(int limit) {
    scrollback_limit_ = std::clamp(limit, 500, 20000);
    while (static_cast<int>(scrollback_.size()) > scrollback_limit_) {
        scrollback_.pop_front();
    }
    scroll_offset_ = std::clamp(scroll_offset_, 0, scrollback_count());
}

void TerminalSession::scroll_by(int delta) {
    scroll_to(scroll_offset_ + delta);
}

void TerminalSession::scroll_to(int offset) {
    if (alt_screen_) {
        scroll_offset_ = 0;
        return;
    }
    int clamped = std::clamp(offset, 0, scrollback_count());
    if (clamped == scroll_offset_) return;
    scroll_offset_ = clamped;
    if (on_dirty) on_dirty();
}

int TerminalSession::visible_first_line() const {
    if (alt_screen_) return scrollback_count();
    return std::max(0, scrollback_count() - scroll_offset_);
}

const std::vector<Cell> *TerminalSession::row_at(int abs_line) const {
    if (abs_line < 0 || abs_line >= total_lines()) return nullptr;
    int sb = scrollback_count();
    if (abs_line < sb) return &scrollback_[abs_line];
    return &grid_[abs_line - sb];
}

const std::vector<Cell> &TerminalSession::visible_row(int screen_row) const {
    int line_idx = visible_first_line() + std::clamp(screen_row, 0, rows_ - 1);
    if (const auto *row = row_at(line_idx)) return *row;
    return grid_[std::clamp(screen_row, 0, rows_ - 1)];
}

void TerminalSession::clear_line(int row, int start_col, int end_col, bool default_attrs) {
    if (row < 0 || row >= rows_) return;
    start_col = std::max(0, start_col);
    end_col = std::min(cols_, end_col);
    uint32_t fg = default_attrs ? DEFAULT_FG_COLOR : cur_fg_;
    uint32_t bg = default_attrs ? DEFAULT_BG_COLOR : cur_bg_;
    for (int c = start_col; c < end_col; ++c) {
        grid_[row][c] = {' ', fg, bg, 0};
    }
}

void TerminalSession::clear_all(bool default_attrs) {
    for (int r = 0; r < rows_; ++r) clear_line(r, 0, cols_, default_attrs);
}

void TerminalSession::push_scrollback(const std::vector<Cell> &row) {
    if (scrollback_limit_ <= 0) return;
    if (static_cast<int>(scrollback_.size()) >= scrollback_limit_) {
        scrollback_.pop_front();
    }
    scrollback_.push_back(row);
    if (scroll_offset_ > 0) {
        scroll_offset_ = std::min(scrollback_count(), scroll_offset_ + 1);
    }
}

void TerminalSession::scroll_up(int count) {
    if (count <= 0) count = 1;
    int top = std::clamp(top_margin_, 0, rows_ - 1);
    int bot = std::clamp(bottom_margin_, 0, rows_ - 1);
    if (top >= bot) return;

    for (int i = 0; i < count; ++i) {
        if (top == 0 && bot == rows_ - 1 && !alt_screen_) {
            push_scrollback(grid_[0]);
        }
        for (int r = top; r < bot; ++r) {
            grid_[r] = std::move(grid_[r + 1]);
        }
        grid_[bot].assign(cols_, Cell{' ', DEFAULT_FG_COLOR, DEFAULT_BG_COLOR, 0});
    }
}

void TerminalSession::scroll_down(int count) {
    if (count <= 0) count = 1;
    int top = std::clamp(top_margin_, 0, rows_ - 1);
    int bot = std::clamp(bottom_margin_, 0, rows_ - 1);
    if (top >= bot) return;

    for (int i = 0; i < count; ++i) {
        for (int r = bot; r > top; --r) {
            grid_[r] = std::move(grid_[r - 1]);
        }
        grid_[top].assign(cols_, Cell{' ', DEFAULT_FG_COLOR, DEFAULT_BG_COLOR, 0});
    }
}

void TerminalSession::insert_lines(int count) {
    if (count <= 0) count = 1;
    int top = cursor_y_;
    int bot = bottom_margin_;
    if (top < top_margin_ || top > bot) return;
    for (int i = 0; i < count; ++i) {
        for (int r = bot; r > top; --r) grid_[r] = std::move(grid_[r - 1]);
        grid_[top].assign(cols_, Cell{' ', DEFAULT_FG_COLOR, DEFAULT_BG_COLOR, 0});
    }
}

void TerminalSession::delete_lines(int count) {
    if (count <= 0) count = 1;
    int top = cursor_y_;
    int bot = bottom_margin_;
    if (top < top_margin_ || top > bot) return;
    for (int i = 0; i < count; ++i) {
        for (int r = top; r < bot; ++r) grid_[r] = std::move(grid_[r + 1]);
        grid_[bot].assign(cols_, Cell{' ', DEFAULT_FG_COLOR, DEFAULT_BG_COLOR, 0});
    }
}

void TerminalSession::insert_chars(int count) {
    if (count <= 0) count = 1;
    if (cursor_y_ < 0 || cursor_y_ >= rows_ || cursor_x_ < 0 || cursor_x_ >= cols_) return;
    count = std::min(count, cols_ - cursor_x_);
    auto &row = grid_[cursor_y_];
    for (int c = cols_ - 1; c >= cursor_x_ + count; --c) row[c] = row[c - count];
    clear_line(cursor_y_, cursor_x_, cursor_x_ + count, false);
}

void TerminalSession::delete_chars(int count) {
    if (count <= 0) count = 1;
    if (cursor_y_ < 0 || cursor_y_ >= rows_ || cursor_x_ < 0 || cursor_x_ >= cols_) return;
    count = std::min(count, cols_ - cursor_x_);
    auto &row = grid_[cursor_y_];
    for (int c = cursor_x_; c < cols_ - count; ++c) row[c] = row[c + count];
    clear_line(cursor_y_, cols_ - count, cols_, false);
}

void TerminalSession::erase_chars(int count) {
    if (count <= 0) count = 1;
    if (cursor_y_ < 0 || cursor_y_ >= rows_ || cursor_x_ < 0 || cursor_x_ >= cols_) return;
    clear_line(cursor_y_, cursor_x_, std::min(cols_, cursor_x_ + count), false);
}

void TerminalSession::set_alt_screen(bool enable) {
    if (alt_screen_ == enable) return;
    alt_screen_ = enable;
    last_graphic_ = 0;
    if (enable) {
        // ESC 7/8 and CSI s/u inside the editor use their own save slot.
        main_x_ = cursor_x_;
        main_y_ = cursor_y_;
        main_fg_ = cur_fg_;
        main_bg_ = cur_bg_;
        main_attrs_ = cur_attrs_;
        main_grid_ = grid_;
        clear_all(true);
        cursor_x_ = 0;
        cursor_y_ = 0;
    } else {
        grid_ = main_grid_;
        cursor_x_ = std::clamp(main_x_, 0, cols_ - 1);
        cursor_y_ = std::clamp(main_y_, 0, rows_ - 1);
        cur_fg_ = main_fg_;
        cur_bg_ = main_bg_;
        cur_attrs_ = main_attrs_;
    }
    scroll_offset_ = 0;
}

void TerminalSession::handle_sgr() {
    if (csi_argc_ == 0) {
        reset_attributes();
        return;
    }
    for (int i = 0; i < csi_argc_; ++i) {
        int code = csi_args_[i];
        if (code == 0) reset_attributes();
        else if (code == 1) cur_attrs_ |= AttrBold;
        else if (code == 2) cur_attrs_ |= AttrDim;
        else if (code == 3) cur_attrs_ |= AttrItalic;
        else if (code == 4) cur_attrs_ |= AttrUnderline;
        else if (code == 5) cur_attrs_ |= AttrBlink;
        else if (code == 7) cur_attrs_ |= AttrReverse;
        else if (code == 9) cur_attrs_ |= AttrStrike;
        else if (code == 22) cur_attrs_ &= ~(AttrBold | AttrDim);
        else if (code == 23) cur_attrs_ &= ~AttrItalic;
        else if (code == 24) cur_attrs_ &= ~AttrUnderline;
        else if (code == 25) cur_attrs_ &= ~AttrBlink;
        else if (code == 27) cur_attrs_ &= ~AttrReverse;
        else if (code == 29) cur_attrs_ &= ~AttrStrike;
        else if (code >= 30 && code <= 37) cur_fg_ = g_ansi_16[code - 30];
        else if (code == 38) {
            if (i + 2 < csi_argc_ && csi_args_[i + 1] == 5) {
                cur_fg_ = color_256(csi_args_[i + 2]);
                i += 2;
            } else if (i + 4 < csi_argc_ && csi_args_[i + 1] == 2) {
                uint8_t r = static_cast<uint8_t>(std::clamp(csi_args_[i + 2], 0, 255));
                uint8_t g = static_cast<uint8_t>(std::clamp(csi_args_[i + 3], 0, 255));
                uint8_t b = static_cast<uint8_t>(std::clamp(csi_args_[i + 4], 0, 255));
                cur_fg_ = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8) | b;
                i += 4;
            }
        } else if (code == 39) cur_fg_ = DEFAULT_FG_COLOR;
        else if (code >= 40 && code <= 47) cur_bg_ = g_ansi_16[code - 40];
        else if (code == 48) {
            if (i + 2 < csi_argc_ && csi_args_[i + 1] == 5) {
                cur_bg_ = color_256(csi_args_[i + 2]);
                i += 2;
            } else if (i + 4 < csi_argc_ && csi_args_[i + 1] == 2) {
                uint8_t r = static_cast<uint8_t>(std::clamp(csi_args_[i + 2], 0, 255));
                uint8_t g = static_cast<uint8_t>(std::clamp(csi_args_[i + 3], 0, 255));
                uint8_t b = static_cast<uint8_t>(std::clamp(csi_args_[i + 4], 0, 255));
                cur_bg_ = 0xFF000000u | (static_cast<uint32_t>(r) << 16) |
                          (static_cast<uint32_t>(g) << 8) | b;
                i += 4;
            }
        } else if (code == 49) cur_bg_ = DEFAULT_BG_COLOR;
        else if (code >= 90 && code <= 97) cur_fg_ = g_ansi_16[code - 90 + 8];
        else if (code >= 100 && code <= 107) cur_bg_ = g_ansi_16[code - 100 + 8];
    }
}

void TerminalSession::handle_csi(char final_char) {
    int arg1 = (csi_argc_ > 0 && csi_args_[0] > 0) ? csi_args_[0] : 1;
    int arg2 = (csi_argc_ > 1 && csi_args_[1] > 0) ? csi_args_[1] : 1;

    if (csi_private_) {
        int count = std::max(1, csi_argc_);
        for (int i = 0; i < count; ++i) {
            int mode = csi_args_[i];
            bool enable = (final_char == 'h');
            if (final_char != 'h' && final_char != 'l') continue;
            if (mode == 1) app_cursor_ = enable;
            else if (mode == 7) auto_wrap_ = enable;
            else if (mode == 25) cursor_visible_ = enable;
            else if (mode == 47 || mode == 1047 || mode == 1049) set_alt_screen(enable);
            else if (mode == 1000 || mode == 1002 || mode == 1003) mouse_tracking_ = enable;
            else if (mode == 1006) sgr_mouse_ = enable;
            else if (mode == 2004) bracketed_paste_ = enable;
        }
        return;
    }

    if (csi_space_ && final_char == 'q') {
        int shape = csi_argc_ > 0 ? csi_args_[0] : 0;
        if (shape == 3 || shape == 4) cursor_shape_ = CursorShape::Underline;
        else if (shape == 5 || shape == 6) cursor_shape_ = CursorShape::Beam;
        else cursor_shape_ = CursorShape::Block;
        return;
    }

    switch (final_char) {
    case 'b': // xterm REP repeats a decoded graphic, not its last byte.
        if (last_graphic_)
            for (int i = 0; i < std::min(arg1, cols_ * rows_); ++i) put_codepoint(last_graphic_);
        break;
    case 'A': cursor_y_ = std::max(top_margin_, cursor_y_ - arg1); break;
    case 'B': cursor_y_ = std::min(bottom_margin_, cursor_y_ + arg1); break;
    case 'C': cursor_x_ = std::min(cols_ - 1, cursor_x_ + arg1); break;
    case 'D': cursor_x_ = std::max(0, cursor_x_ - arg1); break;
    case 'E': cursor_x_ = 0; cursor_y_ = std::min(bottom_margin_, cursor_y_ + arg1); break;
    case 'F': cursor_x_ = 0; cursor_y_ = std::max(top_margin_, cursor_y_ - arg1); break;
    case 'G':
    case '`': cursor_x_ = std::clamp(arg1 - 1, 0, cols_ - 1); break;
    case 'd': cursor_y_ = std::clamp(arg1 - 1, 0, rows_ - 1); break;
    case 'H':
    case 'f':
        cursor_y_ = std::clamp(arg1 - 1, 0, rows_ - 1);
        cursor_x_ = std::clamp(arg2 - 1, 0, cols_ - 1);
        break;
    case 'J': {
        int mode = csi_argc_ == 0 ? 0 : csi_args_[0];
        if (mode == 0) {
            clear_line(cursor_y_, cursor_x_, cols_, false);
            for (int r = cursor_y_ + 1; r < rows_; ++r) clear_line(r, 0, cols_, false);
        } else if (mode == 1) {
            for (int r = 0; r < cursor_y_; ++r) clear_line(r, 0, cols_, false);
            clear_line(cursor_y_, 0, cursor_x_ + 1, false);
        } else if (mode == 2 || mode == 3) {
            if (mode == 3) scrollback_.clear();
            clear_all(true);
            cursor_x_ = 0;
            cursor_y_ = 0;
        }
        break;
    }
    case 'K': {
        int mode = csi_argc_ == 0 ? 0 : csi_args_[0];
        if (mode == 0) clear_line(cursor_y_, cursor_x_, cols_, false);
        else if (mode == 1) clear_line(cursor_y_, 0, cursor_x_ + 1, false);
        else if (mode == 2) clear_line(cursor_y_, 0, cols_, false);
        break;
    }
    case 'L': insert_lines(arg1); break;
    case 'M': delete_lines(arg1); break;
    case '@': insert_chars(arg1); break;
    case 'P': delete_chars(arg1); break;
    case 'X': erase_chars(arg1); break;
    case 'S': scroll_up(arg1); break;
    case 'T': scroll_down(arg1); break;
    case 'r':
        top_margin_ = std::clamp(arg1 - 1, 0, rows_ - 1);
        bottom_margin_ = (csi_argc_ > 1 && csi_args_[1] > 0) ? std::clamp(csi_args_[1] - 1, 0, rows_ - 1) : (rows_ - 1);
        if (top_margin_ >= bottom_margin_) {
            top_margin_ = 0;
            bottom_margin_ = rows_ - 1;
        }
        cursor_x_ = 0;
        cursor_y_ = 0;
        break;
    case 'm': handle_sgr(); break;
    case 's':
        saved_x_ = cursor_x_;
        saved_y_ = cursor_y_;
        saved_fg_ = cur_fg_;
        saved_bg_ = cur_bg_;
        saved_attrs_ = cur_attrs_;
        break;
    case 'u':
        cursor_x_ = std::clamp(saved_x_, 0, cols_ - 1);
        cursor_y_ = std::clamp(saved_y_, 0, rows_ - 1);
        cur_fg_ = saved_fg_;
        cur_bg_ = saved_bg_;
        cur_attrs_ = saved_attrs_;
        break;
    case 'n':
        if (arg1 == 6) {
            char cpr[32];
            int len = snprintf(cpr, sizeof(cpr), "\033[%d;%dR", cursor_y_ + 1, cursor_x_ + 1);
            if (len > 0) write_input(std::string_view(cpr, static_cast<size_t>(len)));
        } else if (arg1 == 5) {
            write_input("\033[0n");
        }
        break;
    case 'c':
        write_input("\033[?1;2c");
        break;
    default:
        break;
    }
}

void TerminalSession::put_codepoint(uint32_t cp) {
    if (cursor_x_ >= cols_) {
        if (auto_wrap_) {
            cursor_x_ = 0;
            cursor_y_++;
            if (cursor_y_ > bottom_margin_) {
                cursor_y_ = bottom_margin_;
                scroll_up(1);
            }
        } else {
            cursor_x_ = cols_ - 1;
        }
    }
    if (cursor_y_ >= 0 && cursor_y_ < rows_ && cursor_x_ >= 0 && cursor_x_ < cols_) {
        grid_[cursor_y_][cursor_x_] = {cp, cur_fg_, cur_bg_, cur_attrs_};
        last_graphic_ = cp;
        cursor_x_++;
    }
}

void TerminalSession::put_byte(uint8_t byte) {
    if (state_ == ParserState::Normal) {
        if (utf8_rem_ > 0) {
            if ((byte & 0xC0) == 0x80) {
                utf8_cp_ = (utf8_cp_ << 6) | (byte & 0x3F);
                if (--utf8_rem_ == 0) {
                    bool invalid = utf8_cp_ < utf8_min_ || utf8_cp_ > 0x10ffff ||
                                   (utf8_cp_ >= 0xd800 && utf8_cp_ <= 0xdfff);
                    put_codepoint(invalid ? 0xfffd : utf8_cp_);
                }
                return;
            }
            utf8_rem_ = 0;
            put_codepoint(0xFFFD);
        }

        if (byte == 0x1B) {
            state_ = ParserState::Esc;
        } else if (byte == '\r') {
            cursor_x_ = 0;
        } else if (byte == '\n' || byte == '\v' || byte == '\f') {
            cursor_x_ = 0;
            cursor_y_++;
            if (cursor_y_ > bottom_margin_) {
                cursor_y_ = bottom_margin_;
                scroll_up(1);
            }
        } else if (byte == '\b') {
            if (cursor_x_ > 0) cursor_x_--;
        } else if (byte == '\t') {
            cursor_x_ = std::min(cols_ - 1, (cursor_x_ + 8) & ~7);
        } else if (byte == '\a') {
            if (on_bell) on_bell();
        } else if (byte == 127) {
            // Ignored
        } else if (byte >= 32 && byte < 127) {
            put_codepoint(byte);
        } else if (byte >= 0xc2 && byte <= 0xdf) {
            utf8_min_ = 0x80;
            utf8_cp_ = byte & 0x1F;
            utf8_rem_ = 1;
        } else if ((byte & 0xF0) == 0xE0) {
            utf8_min_ = 0x800;
            utf8_cp_ = byte & 0x0F;
            utf8_rem_ = 2;
        } else if (byte >= 0xf0 && byte <= 0xf4) {
            utf8_min_ = 0x10000;
            utf8_cp_ = byte & 0x07;
            utf8_rem_ = 3;
        } else if (byte >= 128) {
            put_codepoint(0xfffd);
        }
        return;
    }

    if (state_ == ParserState::Esc) {
        utf8_rem_ = 0;
        if (byte == '[') {
            state_ = ParserState::Csi;
            csi_argc_ = 0;
            std::fill(std::begin(csi_args_), std::end(csi_args_), 0);
            csi_private_ = false;
            csi_space_ = false;
        } else if (byte == ']') {
            state_ = ParserState::Osc;
            osc_buf_.clear();
        } else if (byte == '(' || byte == ')') {
            state_ = ParserState::Charset;
        } else if (byte == '7') {
            saved_x_ = cursor_x_;
            saved_y_ = cursor_y_;
            saved_fg_ = cur_fg_;
            saved_bg_ = cur_bg_;
            saved_attrs_ = cur_attrs_;
            state_ = ParserState::Normal;
        } else if (byte == '8') {
            cursor_x_ = std::clamp(saved_x_, 0, cols_ - 1);
            cursor_y_ = std::clamp(saved_y_, 0, rows_ - 1);
            cur_fg_ = saved_fg_;
            cur_bg_ = saved_bg_;
            cur_attrs_ = saved_attrs_;
            state_ = ParserState::Normal;
        } else if (byte == 'M') {
            if (cursor_y_ <= top_margin_) scroll_down(1);
            else cursor_y_--;
            state_ = ParserState::Normal;
        } else if (byte == 'D') {
            if (cursor_y_ >= bottom_margin_) scroll_up(1);
            else cursor_y_++;
            state_ = ParserState::Normal;
        } else if (byte == 'E') {
            cursor_x_ = 0;
            if (cursor_y_ >= bottom_margin_) scroll_up(1);
            else cursor_y_++;
            state_ = ParserState::Normal;
        } else if (byte == 'c') {
            reset_terminal();
        } else {
            state_ = ParserState::Normal;
        }
        return;
    }

    if (state_ == ParserState::Charset) {
        state_ = ParserState::Normal;
        return;
    }

    if (state_ == ParserState::Csi) {
        if (byte == '?') {
            csi_private_ = true;
        } else if (byte == ' ') {
            csi_space_ = true;
        } else if (byte >= '0' && byte <= '9') {
            if (csi_argc_ == 0) {
                csi_argc_ = 1;
                csi_args_[0] = 0;
            }
            csi_args_[csi_argc_ - 1] = csi_args_[csi_argc_ - 1] * 10 + (byte - '0');
        } else if (byte == ';') {
            if (csi_argc_ == 0) {
                csi_argc_ = 1;
                csi_args_[0] = 0;
            }
            if (csi_argc_ < 16) {
                csi_args_[csi_argc_++] = 0;
            }
        } else if (byte >= 0x40 && byte <= 0x7E) {
            handle_csi(static_cast<char>(byte));
            state_ = ParserState::Normal;
        } else if (byte == 0x1B) {
            state_ = ParserState::Esc;
        }
        return;
    }

    if (state_ == ParserState::Osc) {
        if (byte == '\a') {
            if ((osc_buf_.rfind("0;", 0) == 0 || osc_buf_.rfind("2;", 0) == 0) && osc_buf_.size() > 2) {
                title_ = osc_buf_.substr(2);
                if (on_title_changed) on_title_changed(title_);
            }
            state_ = ParserState::Normal;
        } else if (byte == 0x1B) {
            state_ = ParserState::OscEsc;
        } else if (osc_buf_.size() < 255) {
            osc_buf_ += static_cast<char>(byte);
        }
        return;
    }

    if (state_ == ParserState::OscEsc) {
        if (byte == '\\') {
            if ((osc_buf_.rfind("0;", 0) == 0 || osc_buf_.rfind("2;", 0) == 0) && osc_buf_.size() > 2) {
                title_ = osc_buf_.substr(2);
                if (on_title_changed) on_title_changed(title_);
            }
        }
        state_ = ParserState::Normal;
    }
}

std::string TerminalSession::extract_text(TermCoord a, TermCoord b) const {
    if (b < a) std::swap(a, b);
    std::string out;
    for (int line = a.line; line <= b.line; ++line) {
        const auto *row = row_at(line);
        if (!row) continue;
        int c0 = (line == a.line) ? std::clamp(a.col, 0, static_cast<int>(row->size())) : 0;
        int c1 = (line == b.line) ? std::clamp(b.col, 0, static_cast<int>(row->size()) - 1)
                                  : static_cast<int>(row->size()) - 1;
        std::string line_str;
        for (int c = c0; c <= c1; ++c) {
            uint32_t cp = (*row)[c].codepoint;
            line_str += SzpontUI::Utf8::encode(cp >= 32 ? cp : ' ');
        }
        while (!line_str.empty() && line_str.back() == ' ') line_str.pop_back();
        out += line_str;
        if (line < b.line) out += '\n';
    }
    return out;
}

std::pair<TermCoord, TermCoord> TerminalSession::word_bounds_at(int abs_line, int col) const {
    const auto *row = row_at(abs_line);
    if (!row || row->empty()) return {{abs_line, col}, {abs_line, col}};
    col = std::clamp(col, 0, static_cast<int>(row->size()) - 1);
    bool target = is_word_char((*row)[col].codepoint);
    int left = col;
    int right = col;
    while (left > 0 && is_word_char((*row)[left - 1].codepoint) == target) --left;
    while (right + 1 < static_cast<int>(row->size()) &&
           is_word_char((*row)[right + 1].codepoint) == target) ++right;
    return {{abs_line, left}, {abs_line, right}};
}

std::vector<SearchMatch> TerminalSession::search(std::string_view query) const {
    std::vector<SearchMatch> matches;
    if (query.empty() || !SzpontUI::Utf8::valid(query)) return matches;
    std::u32string q_lower;
    for (size_t i = 0; i < query.size();) {
        auto lead = static_cast<unsigned char>(query[i++]);
        unsigned cp = lead < 128 ? lead : lead & (lead < 224 ? 31 : lead < 240 ? 15 : 7);
        while (i < query.size() && SzpontUI::Utf8::continuation(query[i]))
            cp = (cp << 6) | (query[i++] & 63);
        q_lower += static_cast<char32_t>(towlower(cp));
    }

    const int n = total_lines();
    for (int line = 0; line < n; ++line) {
        const auto *row = row_at(line);
        if (!row) continue;
        std::u32string line_lower;
        line_lower.reserve(row->size());
        for (const auto &cell : *row) {
            uint32_t cp = cell.codepoint;
            line_lower += static_cast<char32_t>(towlower(cp));
        }
        size_t pos = 0;
        while ((pos = line_lower.find(q_lower, pos)) != std::string::npos) {
            matches.push_back({line, static_cast<int>(pos), static_cast<int>(q_lower.size())});
            pos += std::max<size_t>(1, q_lower.size());
        }
    }
    return matches;
}

} // namespace SzponTerm
