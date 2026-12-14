#include <SzpontUI/Widgets/Button.hpp>
#include <SzpontUI/Theme/Theme.hpp>
#include <X11/keysym.h>

namespace SzpontUI {

Button::Button(std::string text) : Widget("Button"), text_(std::move(text)) {
    min_size_ = Size{80, 32};
    set_focusable(true);
}

void Button::set_text(std::string text) {
    if (text_ == text) return;
    text_ = std::move(text);
    invalidate_layout();
}

void Button::set_style(ButtonStyle style) {
    style_ = style;
    update();
}

Size Button::measure(Size) {
    BitmapSurface dummy(1, 1);
    Painter painter(dummy);
    Size text_size = painter.measure_text(text_, current_theme().default_font());
    int w = std::max(ui_px(min_size_.width), text_size.width + ThemeManager::instance().spacing() * 3 +
                     (symbol_ ? ui_px(22) : 0));
    int h = std::max(ThemeManager::instance().control_height(), text_size.height + ui_px(14));
    return Size{w, h};
}

void Button::on_paint(Painter &painter) {
    Rect r{0, 0, bounds_.width, bounds_.height};
    int radius = current_theme().corner_radius_button();

    Color bg;
    Color border;
    Color text_color;

    if (!is_enabled()) {
        bg = current_theme().control_bg().with_opacity(0.5f);
        border = current_theme().control_border().with_opacity(0.3f);
        text_color = current_theme().text_muted();
    } else if (style_ == ButtonStyle::Primary) {
        if (pressed_) bg = current_theme().accent_active();
        else if (hovered_) bg = current_theme().accent_hover();
        else bg = current_theme().accent();

        border = bg;
        text_color = current_theme().accent_text();
    } else if (style_ == ButtonStyle::Danger) {
        bg = pressed_ ? current_theme().surface_active() : current_theme().control_bg();
        border = current_theme().danger();
        text_color = current_theme().danger();
    } else { // Default / Secondary
        if (pressed_) bg = current_theme().surface_active();
        else if (hovered_) bg = current_theme().control_hover();
        else bg = current_theme().control_bg();

        border = hovered_ ? current_theme().accent().with_opacity(0.6f) : current_theme().control_border();
        text_color = current_theme().text_primary();
    }

    // Background fill & border
    painter.fill_rounded_rect(r, radius, bg);
    painter.draw_rounded_rect(r, radius, is_focused() ? current_theme().accent() : border,
                              is_focused() ? ui_px(2) : 1);

    // Button label
    Point text_offset{0, pressed_ ? 1 : 0};
    Rect text_rect = r.translated(text_offset);
    const auto font = current_theme().default_font();
    if (symbol_) {
        const int side = ui_px(16), gap = ui_px(7);
        int text_width = painter.measure_text(text_, font).width;
        int offset = std::max(ui_px(7), (r.width - side - gap - text_width) / 2);
        draw_symbol(painter, *symbol_, {offset, (r.height - side) / 2 + text_offset.y, side, side}, text_color);
        text_rect.x = offset + side + gap;
        text_rect.width = std::max(0, r.width - text_rect.x - ui_px(4));
    }
    painter.draw_text(text_rect, text_, font, text_color,
                      symbol_ ? TextAlignment::Left : TextAlignment::Center, VerticalAlignment::Center);
}

void Button::on_mouse_down(MouseEvent &event) {
    if (event.button() == MouseButton::Left && is_enabled()) {
        pressed_ = true;
        update();
    }
}

void Button::on_mouse_up(MouseEvent &event) {
    if (pressed_ && event.button() == MouseButton::Left && is_enabled()) {
        pressed_ = false;
        update();
        if (Rect{0, 0, width(), height()}.contains(event.pos())) {
            on_click();
        }
    }
}

void Button::on_mouse_enter(MouseEvent &) {
    hovered_ = true;
    update();
}

void Button::on_key_down(KeyEvent &event) {
    if (is_enabled() && (event.keysym() == XK_space || event.keysym() == XK_Return ||
                         event.keysym() == XK_KP_Enter)) {
        event.accept();
        on_click();
    }
}

void Button::on_mouse_leave(MouseEvent &) {
    hovered_ = false;
    pressed_ = false;
    update();
}

} // namespace SzpontUI
