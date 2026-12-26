#include <SzpontUI/Widgets/TextBox.hpp>
#include <SzpontUI/Widgets/Window.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <SzpontUI/Core/Utf8.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/keysym.h>

namespace SzpontUI {

TextBox::TextBox(std::string text) : Widget("TextBox"), text_(std::move(text)) {
    set_focusable(true);
    anchor_ = cursor_pos_ = text_.size();
}

void TextBox::set_text(std::string text) {
    if (is_password_) std::fill(text_.begin(), text_.end(), '\0');
    text_ = std::move(text);
    ++edit_revision_;
    anchor_ = cursor_pos_ = text_.size();
    update();
}

void TextBox::set_placeholder(std::string ph) {
    placeholder_ = std::move(ph);
    update();
}

void TextBox::set_password(bool password) {
    is_password_ = password;
    update();
}

Size TextBox::measure(Size) {
    return Size{ui_px(160), ThemeManager::instance().control_height()};
}

void TextBox::on_paint(Painter &painter) {
    auto &theme = current_theme();
    const Rect bounds{0, 0, width(), height()};
    int radius = theme.corner_radius_input();
    painter.fill_rounded_rect(bounds, radius, theme.control_bg());
    painter.draw_rounded_rect(bounds, radius, is_focused() ? theme.accent() : theme.control_border(),
                              is_focused() ? ui_px(2) : 1);
    auto font = theme.default_font();
    Rect area = bounds.shrunk_by(Insets{0, ui_px(9)});
    if (text_.empty() && !placeholder_.empty()) {
        painter.draw_text(area, placeholder_, font, theme.text_muted());
        return;
    }
    std::string masked;
    size_t cursor = cursor_pos_, anchor = anchor_;
    if (is_password_) {
        for (size_t i = 0; i < text_.size(); i = Utf8::next(text_, i)) {
            if (i == cursor_pos_) cursor = masked.size();
            if (i == anchor_) anchor = masked.size();
            masked += '*';
        }
        if (cursor_pos_ == text_.size()) cursor = masked.size();
        if (anchor_ == text_.size()) anchor = masked.size();
    }
    std::string_view display = is_password_ ? std::string_view(masked) : std::string_view(text_);
    int cursor_x = painter.measure_text(display.substr(0, cursor), font).width;
    int offset = std::max(0, cursor_x - area.width + ui_px(3));
    painter.push_clip(area);
    if (anchor != cursor && is_focused()) {
        int anchor_x = painter.measure_text(display.substr(0, anchor), font).width;
        painter.fill_rect({area.x - offset + std::min(anchor_x, cursor_x), ui_px(5),
                           std::max(anchor_x, cursor_x) - std::min(anchor_x, cursor_x), height() - ui_px(10)},
                          theme.surface_active());
    }
    painter.draw_text({area.x - offset, 0, area.width + offset, area.height}, display, font, theme.text_primary());
    if (is_focused() && cursor_visible_) {
        int bar = ui_px(18);
        painter.fill_rect({area.x + cursor_x - offset, (height() - bar) / 2, ui_px(2), bar}, theme.accent());
    }
    painter.pop_clip();
}

void TextBox::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left) {
        set_focus();
        anchor_ = cursor_pos_ = text_.size();
        update();
    }
}

void TextBox::insert(std::string_view text) {
    size_t start = std::min(anchor_, cursor_pos_), end = std::max(anchor_, cursor_pos_);
    if (!Utf8::valid(text) || text.find_first_of("\r\n\t") != std::string_view::npos ||
        (!text.empty() && text.size() + text_.size() - (end - start) > 4096)) return;
    if (is_password_) std::fill(text_.begin() + start, text_.begin() + end, '\0');
    text_.replace(start, end - start, text);
    ++edit_revision_;
    anchor_ = cursor_pos_ = start + text.size();
    on_text_changed(text_);
    update();
}

void TextBox::on_key_down(KeyEvent &event) {
    if (!is_enabled()) return;
    auto key = event.keysym();
    if (event.modifiers().ctrl) {
        if (key == XK_a || key == XK_A) {
            anchor_ = 0;
            cursor_pos_ = text_.size();
        } else if (!is_password_ && (key == XK_c || key == XK_C || key == XK_x || key == XK_X)) {
            if (anchor_ != cursor_pos_ && window()) {
                auto start = std::min(anchor_, cursor_pos_);
                bool copied = X11Backend::instance().copy_text(window()->backend_handle(),
                    text_.substr(start, std::max(anchor_, cursor_pos_) - start));
                if (copied && (key == XK_x || key == XK_X)) insert({});
            }
        } else if (!is_password_ && (key == XK_v || key == XK_V) && window()) {
            auto weak = weak_from_this();
            X11Backend::instance().paste_text(window()->backend_handle(), [weak, anchor = anchor_, cursor = cursor_pos_, revision = edit_revision_](X11Backend::PasteResult text) {
                auto self = std::dynamic_pointer_cast<TextBox>(weak.lock());
                if (text && !text->empty() && self && self->is_enabled() && !self->is_password_ &&
                    self->edit_revision_ == revision && self->anchor_ == anchor && self->cursor_pos_ == cursor)
                    self->insert(*text);
            });
        } else return;
        event.accept();
        update();
        return;
    }

    const bool shift = event.modifiers().shift;
    auto move = [&](size_t position) {
        cursor_pos_ = position;
        if (!shift) anchor_ = position;
    };
    switch (key) {
        case XK_BackSpace:
        case XK_Delete: {
            if (anchor_ == cursor_pos_)
                anchor_ = key == XK_BackSpace ? Utf8::previous(text_, cursor_pos_) : Utf8::next(text_, cursor_pos_);
            if (anchor_ != cursor_pos_) insert({});
            break;
        }
        case XK_Left: move(!shift && anchor_ != cursor_pos_ ? std::min(anchor_, cursor_pos_) :
                           Utf8::previous(text_, cursor_pos_)); break;
        case XK_Right: move(!shift && anchor_ != cursor_pos_ ? std::max(anchor_, cursor_pos_) :
                            Utf8::next(text_, cursor_pos_)); break;
        case XK_Home: move(0); break;
        case XK_End: move(text_.size()); break;
        case XK_Return:
        case XK_KP_Enter: on_return_pressed(text_); break;
        default:
            if (event.text().empty() || static_cast<unsigned char>(event.text().front()) < 32 ||
                event.text().front() == 127 || event.modifiers().meta) return;
            insert(event.text());
            break;
    }
    event.accept();
    update();
}

void TextBox::on_focus_in(Event &) {
    cursor_visible_ = true;
    update();
}

void TextBox::on_focus_out(Event &) {
    cursor_visible_ = false;
    update();
}

} // namespace SzpontUI
