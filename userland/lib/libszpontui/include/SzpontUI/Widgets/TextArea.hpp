#pragma once

#include <SzpontUI/App/Timer.hpp>
#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Widgets/Widget.hpp>
#include <string_view>
#include <functional>

namespace SzpontUI {

class TextArea final : public Widget {
public:
    static constexpr size_t max_bytes = max_text_bytes;

    TextArea();
    ~TextArea() override;
    const std::string &text() const { return text_; }
    void set_text(std::string text);
    bool word_wrap() const { return wrap_; }
    void set_word_wrap(bool enabled);
    bool line_numbers() const { return line_numbers_; }
    void set_line_numbers(bool enabled);
    // Ctrl+F11 toggles the display without changing the document or view.
    bool show_invisibles() const { return show_invisibles_; }
    void set_show_invisibles(bool enabled);
    // Ctrl+F12 / Ctrl+Shift+F12 select the next / previous unusual character,
    // wrapping at the document edges. Includes tabs; skips ordinary spaces and LF.
    // The selection contains exactly one UTF-8 scalar, even inside a grapheme.
    bool navigate_invisible(bool backwards = false);
    // Ctrl+[Shift+]Tab traverses focus while the editor owns Tab.
    enum class IndentMode { Disabled, Tabs, Spaces };
    void set_indent_mode(IndentMode mode, size_t spaces = 4, bool auto_indent = true);
    bool find_next(std::string_view query);
    void set_search(std::string_view query, bool match_case);
    bool limit_to_selection(bool enabled);
    bool selection_limited() const { return limited_; }
    size_t match_count() const { return matches_.size(); }
    size_t current_match() const; // One-based, zero when no match is selected.
    bool navigate_match(bool backwards);
    // Returns the number processed, or npos if the edit would be invalid.
    size_t replace_matches(std::string_view replacement, bool all);
    void undo();
    void redo();
    // Alt+Up/Down moves logical lines; add Shift to duplicate in that direction.
    // Ctrl+D duplicates below, Ctrl+Shift+K deletes.
    // Ctrl+Alt+Up/Down sorts selected logical lines ascending/descending.
    // Ctrl+Shift+D keeps the first occurrence of each byte-identical line.
    enum class LineAction {
        MoveUp, MoveDown, Duplicate, Delete, DuplicateUp,
        SortAscending, SortDescending, RemoveDuplicates
    };
    void edit_lines(LineAction action);
    // Ctrl+K toggles each letter; Ctrl+Alt+K lowers, add Shift to uppercase.
    enum class CaseAction { Upper, Lower, Toggle };
    bool change_case(CaseAction action);
    bool copy();
    void cut();
    void paste();
    size_t line() const;
    size_t column() const;
    // Zero-based, like line()/column(). Inside a tab, stop before it.
    // Positions beyond the line or document leave the selection intact.
    bool set_cursor(size_t row, size_t column = 0);
    // Byte offsets refer to the same text. Anchor the viewport to text so
    // resizing a wrapped editor does not shift it to a different paragraph.
    struct ViewState {
        size_t anchor, cursor, top, first_column;
        bool upstream;
    };
    ViewState view_state();
    bool restore_view(const ViewState &state);
    struct Match {
        uint32_t start, end; // Half-open byte range in text_, bounded by max_bytes.
        bool operator<(size_t position) const { return start < position; }
    };
    enum class Direction { Commit, Undo, Redo };
    struct Metadata { std::string before, after; };
    using MatchIndex = std::function<void(const std::string &, size_t, size_t, std::vector<Match> &)>;
    void set_match_index(MatchIndex index);
    const std::vector<Match> &matches() const { return matches_; }
    struct Replacement {
        std::string text; // One splice including the gaps between hits.
        Metadata metadata;
        std::vector<uint32_t> lengths; // Inserted bytes per hit, excluding gaps.
    };
    bool apply_replacement(Replacement replacement, bool all);
    struct Change {
        Direction direction;
        size_t position, line;
        std::string_view removed, inserted;
        Metadata &metadata; // Filled on commit; retained with the bounded history entry.
        bool metadata_only, line_indent; // Indent and case edits preserve line separators.
        // Original input and disjoint source ranges are valid during commit only.
        std::string_view input;
        const Match *matches;
        size_t count;
    };
    void commit_metadata(Metadata metadata);
    Signal<const Change &> on_edit;
    Signal<> on_changed;
    Signal<> on_cursor;

protected:
    void on_paint(Painter &painter) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_mouse_move(MouseEvent &event) override;
    void on_mouse_up(MouseEvent &event) override;
    void on_mouse_wheel(MouseEvent &event) override;
    void on_key_down(KeyEvent &event) override;
    void on_focus_out(Event &) override;

private:
    struct Selection {
        size_t anchor, cursor;
        bool upstream;
    };
    struct Edit {
        size_t position;
        std::string before;
        std::string after;
        Selection original, result;
        bool line_indent;
        Metadata metadata{};
        bool metadata_only{false};
        uint64_t scope_revision{0};
        size_t scope_start{0}, scope_end{0};
        size_t swap_split{0}; // Relative start of the second block before a move.
    };
    void record(Edit edit, std::string_view input = {}, const Match *matches = nullptr, size_t count = 0);
    void apply(Edit &edit, Direction direction, std::string_view input = {},
               const Match *matches = nullptr, size_t count = 0);
    void commit_edit(size_t from, size_t to, std::string contents, bool line_indent = false,
                     std::string_view input = {}, const Match *matches = nullptr, size_t count = 0);
    void order_lines(LineAction action, size_t first, size_t last);
    void indent(bool remove);
    void insert_newline();
    void replace_selection(std::string_view contents);
    void index_matches();
    void publish_primary();
    void request_paste(bool primary);
    void move(size_t position, bool extend, bool upstream = false, bool pointer = false);
    void move_to_row(size_t row, size_t column, bool extend);
    void move_to_point(Point point, bool extend, bool scroll_tick = false);
    void scroll_drag();
    void cancel_drag();
    void ensure_layout();
    size_t next_row(size_t start) const;
    void reflow_edit(size_t from, size_t to, size_t inserted);
    const std::vector<size_t> &rows() const { return wrap_ ? wrapped_ : lines_; }
    size_t cursor_row() const;
    size_t row_end(size_t row) const;
    void reveal_cursor();
    size_t line_end(size_t row) const;
    size_t at_column(size_t start, size_t end, size_t column) const;
    size_t col_from(size_t start, size_t pos) const;
    int line_height() const;
    int column_width() const;
    int gutter_width(int pitch) const;
    size_t visible_rows() const;

    std::string text_;
    std::vector<size_t> lines_{0};
    std::vector<size_t> wrapped_;
    size_t wrap_columns_{0}, page_rows_{0}, preferred_column_{std::string::npos};
    bool wrap_{false}, upstream_{false}; // Prefer the preceding row at a soft break.
    IndentMode indent_mode_{IndentMode::Tabs};
    size_t indent_spaces_{4};
    bool auto_indent_{true};
    std::vector<Edit> undo_, redo_;
    size_t cursor_{0}, anchor_{0}, first_row_{0}, first_column_{0};
    bool dragging_{false}, line_numbers_{false}, dragging_lines_{false}, show_invisibles_{false};
    size_t drag_line_{0};
    Point drag_point_{};
    Timer drag_timer_{40, [this] { scroll_drag(); }};
    Utf8::WordSelection words_;
    uint64_t edit_revision_{0};
    std::string query_;
    std::vector<Match> matches_;
    MatchIndex match_index_;
    size_t scope_start_{0}, scope_end_{0};
    uint64_t scope_revision_{1};
    bool match_case_{true}, limited_{false};
};

} // namespace SzpontUI
