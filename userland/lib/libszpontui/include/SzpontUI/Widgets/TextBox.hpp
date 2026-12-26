#pragma once

#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Widgets/Widget.hpp>
#include <SzpontUI/Font/Font.hpp>
#include <string>
#include <vector>

namespace SzpontUI {

class TextBox : public Widget {
public:
    explicit TextBox(std::string text = "");

    const std::string &text() const { return text_; }
    void set_text(std::string text);

    const std::string &placeholder() const { return placeholder_; }
    void set_placeholder(std::string ph);

    bool is_password() const { return is_password_; }
    void set_password(bool password);

    void clear() { set_text(""); }

    Size measure(Size available) override;

    Signal<const std::string&> on_text_changed;
    Signal<const std::string&> on_return_pressed;

protected:
    void on_paint(Painter &painter) override;
    void on_mouse_down(MouseEvent &event) override;
    void on_mouse_move(MouseEvent &event) override;
    void on_mouse_up(MouseEvent &event) override;
    void on_key_down(KeyEvent &event) override;
    void on_focus_in(Event &event) override;
    void on_focus_out(Event &event) override;

private:
    std::string text_;
    std::string placeholder_;
    bool is_password_{false};
    size_t cursor_pos_{0};
    struct Edit {
        size_t start, anchor, cursor;
        std::string removed, inserted;
    };
    std::vector<Edit> history_;
    size_t applied_{0};
    bool typing_{false};
    void reset_history();
    void replay(bool redo);
    void replace(size_t start, size_t end, std::string_view text, bool typing = false);
    void insert(std::string_view text, bool typing = false);
    void text_changed();
    size_t hit(int x) const;
    void publish_primary();
    void request_paste(bool primary);
    bool dragging_{false};
    Utf8::WordSelection words_;
    int scroll_x_{0};
    size_t anchor_{0};
    bool cursor_visible_{true};
    uint64_t edit_revision_{0};
};

} // namespace SzpontUI
