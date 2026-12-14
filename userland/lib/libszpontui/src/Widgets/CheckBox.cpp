#include <SzpontUI/Widgets/CheckBox.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/keysym.h>

namespace SzpontUI {

CheckBox::CheckBox(std::string text, bool checked)
    : Widget("CheckBox"), text_(std::move(text)), checked_(checked) {
    min_size_ = Size{100, 24};
    set_focusable(true);
}

void CheckBox::set_text(std::string text) {
    text_ = std::move(text);
    invalidate_layout();
}

void CheckBox::set_checked(bool c) {
    if (checked_ == c) return;
    checked_ = c;
    on_toggled(checked_);
    update();
}

Size CheckBox::measure(Size) {
    BitmapSurface dummy(1, 1);
    Painter painter(dummy);
    Font f = current_theme().default_font();
    Size text_sz = painter.measure_text(text_, f);
    return Size{ui_px(18) + ui_px(8) + text_sz.width + ui_px(4), std::max(ui_px(24), text_sz.height + ui_px(6))};
}

void CheckBox::on_paint(Painter &painter) {
    auto &theme = current_theme();
    int box_size = ui_px(18);
    int box_y = (bounds_.height - box_size) / 2;
    Rect box_rect{0, box_y, box_size, box_size};
    int r = std::max(3, ui_px(4));

    if (checked_) {
        painter.fill_rounded_rect(box_rect, r, theme.accent());
        if (is_focused()) painter.draw_rounded_rect(box_rect, r, theme.accent_hover(), ui_px(2));
        Color tick = theme.accent_text();
        painter.draw_line(Point{box_size * 4 / 18, box_y + box_size * 9 / 18},
                          Point{box_size * 7 / 18, box_y + box_size * 13 / 18}, tick, std::max(1, ui_px(2)));
        painter.draw_line(Point{box_size * 7 / 18, box_y + box_size * 13 / 18},
                          Point{box_size * 14 / 18, box_y + box_size * 5 / 18}, tick, std::max(1, ui_px(2)));
    } else {
        painter.fill_rounded_rect(box_rect, r, theme.control_bg());
        painter.draw_rounded_rect(box_rect, r, is_focused() ? theme.accent() : theme.control_border(),
                                  is_focused() ? ui_px(2) : 1);
    }

    // Label text
    if (!text_.empty()) {
        Rect text_rect{box_size + ui_px(8), 0, bounds_.width - box_size - ui_px(8), bounds_.height};
        painter.draw_text(text_rect, text_, theme.default_font(),
                          theme.text_primary(), TextAlignment::Left, VerticalAlignment::Center);
    }
}

void CheckBox::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left && is_enabled()) {
        set_focus();
        set_checked(!checked_);
    }
}

void CheckBox::on_key_down(KeyEvent &event) {
    if (is_enabled() && (event.keysym() == XK_space || event.keysym() == XK_Return || event.keysym() == XK_KP_Enter)) {
        event.accept();
        set_checked(!checked_);
    }
}

} // namespace SzpontUI
