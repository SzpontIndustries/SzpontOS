#pragma once

#include <SzpontUI/Core/TextLimits.hpp>
#include <SzpontUI/Widgets/Widget.hpp>
#include <string_view>

namespace SzpontUI {

class TextArea final : public Widget {
public:
    static constexpr size_t max_bytes = max_text_bytes;

    TextArea();
    const std::string &text() const { return text_; }
    void set_text(std::string text);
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
    bool copy();
    void cut();
    void paste();
    size_t line() const;
    size_t column() const;
    // Zero-based, like line()/column(). Inside a tab, stop before it.
    // Positions beyond the line or document leave the selection intact.
    bool set_cursor(size_t row, size_t column = 0);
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
    struct Edit {
        size_t position;
        std::string before;
        std::string after;
    };
    void replace(size_t from, size_t to, std::string_view contents);
    void replace_selection(std::string_view contents);
    void index_matches();
    void publish_primary();
    void request_paste(bool primary);
    void move(size_t position, bool extend);
    void index_document();
    void reveal_cursor();
    size_t line_end(size_t row) const;
    size_t at_column(size_t row, size_t column) const;
    size_t col_from(size_t row, size_t pos) const;
    size_t hit(Point point) const;
    int line_height() const;
    int column_width() const;
    size_t visible_rows() const;

    std::string text_;
    std::vector<size_t> lines_{0};
    std::vector<Edit> undo_, redo_;
    size_t cursor_{0}, anchor_{0}, first_row_{0}, first_column_{0};
    bool dragging_{false};
    uint64_t edit_revision_{0};
    std::string query_;
    std::vector<uint32_t> matches_;
    size_t scope_start_{0}, scope_end_{0};
    bool match_case_{true}, limited_{false};
};

} // namespace SzpontUI
