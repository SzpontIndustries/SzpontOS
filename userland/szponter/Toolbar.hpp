#pragma once

#include "ToolbarIcons.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include <algorithm>
#include <utility>

namespace Szponter {
using namespace SzpontUI;

class ToolHint : public Widget {
    Message label_;
    TimerId timer_{};
public:
    ToolHint() { set_visible(false); }
    ~ToolHint() override { if (timer_) Application::instance()->cancel_timer(timer_); }
    void hide() {
        if (timer_) Application::instance()->cancel_timer(std::exchange(timer_, 0));
        set_visible(false);
    }
    void show_for(LocalButton &source, bool keyboard) {
        hide();
        timer_ = Application::instance()->set_timeout(keyboard ? 0 : 380, [this, &source] {
            timer_ = 0;
            if (!source.is_visible() || !window() || (!source.is_hovered() && !source.is_focused())) return;
            label_ = source.caption();
            BitmapSurface scratch(1, 1);
            Painter painter(scratch);
            auto font = current_theme().caption_font();
            int w = std::min(window()->width(), ui_px(20) + std::max(
                painter.measure_text(label_.en, font).width, painter.measure_text(label_.pl, font).width));
            Rect r = source.bounds();
            int h = ui_px(28), y = r.bottom() + ui_px(4);
            if (y + h > window()->height()) y = r.y - h - ui_px(4);
            set_bounds({std::min(r.x, window()->width() - w), y, w, h});
            set_visible(true);
        });
    }
    void on_paint(Painter &p) override {
        auto &t = current_theme();
        Rect r{0, 0, width(), height()};
        p.fill_rounded_rect(r, ui_px(5), t.text_primary());
        p.draw_text(r, label_, t.caption_font(), t.background(), TextAlignment::Center);
    }
};

class ToolButton : public LocalButton {
    const Segment *lines_{};
    size_t count_{};
    BitmapSurface image_;
    Color ink_{};
    ToolHint &hint_;

    // Union of round-ended strokes gives both round caps and round joins.
    bool covers(float x, float y) const {
        for (size_t i = 0; i < count_; ++i) {
            auto s = lines_[i];
            float dx = s.end_x - s.x, dy = s.end_y - s.y;
            float u = x - s.x, v = y - s.y, length2 = dx * dx + dy * dy;
            float f = length2 ? std::clamp((u * dx + v * dy) / length2, 0.f, 1.f) : 0;
            u -= f * dx;
            v -= f * dy;
            if (u * u + v * v <= .8f * .8f) return true;
        }
        return false;
    }
    void rasterize(int n, Color ink) {
        if (image_.width() == n && ink_ == ink) return;
        image_.resize(n, n);
        ink_ = ink;
        float step = 20.f / (4 * n);
        for (int y = 0; y < n; ++y) for (int x = 0; x < n; ++x) {
            int hits = 0;
            for (int j = 0; j < 4; ++j) for (int i = 0; i < 4; ++i)
                hits += covers((4*x + i + .5f) * step, (4*y + j + .5f) * step);
            int a = (hits * ink.a + 8) / 16;
            // Pixman consumes premultiplied ARGB.
            image_.scanline(y)[x] = Color(ink.r*a/255, ink.g*a/255, ink.b*a/255, a).to_argb();
        }
    }
public:
    template<size_t N>
    ToolButton(ToolHint &hint, Message name, const Segment (&icon)[N])
        : LocalButton(std::move(name)), lines_(icon), count_(N), hint_(hint) {}
    template<size_t N> void set_icon(const Segment (&icon)[N]) {
        lines_ = icon;
        count_ = N;
        image_ = BitmapSurface();
        update();
    }
    void on_paint(Painter &p) override {
        auto &t = current_theme();
        bool active = style() == ButtonStyle::Primary && is_enabled();
        Rect r{0, 0, width(), height()};
        if (active || (is_enabled() && (pressed_ || hovered_)))
            p.fill_rounded_rect(r, ui_px(6), active ? (pressed_ ? t.accent_active() : hovered_ ? t.accent_hover() : t.accent())
                                                     : pressed_ ? t.surface_active() : t.control_hover());
        if (is_focused()) p.draw_rounded_rect(r, ui_px(6), active ? t.accent_text() : t.accent(), ui_px(2));
        int n = ui_px(20);
        rasterize(n, !is_enabled() ? t.text_muted().with_opacity(.65f) : active ? t.accent_text() : t.text_primary());
        p.draw_bitmap({(width()-n)/2, (height()-n)/2 + int(pressed_)}, image_);
    }
    void on_mouse_enter(MouseEvent &) override { hint_.show_for(*this, false); }
    void on_mouse_leave(MouseEvent &) override { hint_.hide(); }
    void on_focus_in(Event &) override { if (!hovered_) hint_.show_for(*this, true); }
    void on_focus_out(Event &) override { hint_.hide(); }
    void on_mouse_down(MouseEvent &e) override { hint_.hide(); Button::on_mouse_down(e); }
    void on_key_down(KeyEvent &e) override { hint_.hide(); Button::on_key_down(e); }
};

// The popup owns no command state. Dispatch through the same enabled buttons
// as the toolbar, including actions that have overflowed on narrow windows.
class ActionMenu : public Widget {
    Rect card_{};
    int first_{}, current_{}, rows_{}, row_{};
    Widget *origin_{};
    std::vector<Button *> actions_;
    int count() const { return static_cast<int>(actions_.size()); }
    int hit(Point p) const { return card_.contains(p) ? first_ + (p.y-card_.y)/row_ : -1; }
    void activate(int index) {
        if (index < 0 || index >= count() || !actions_[index]->is_enabled()) return;
        auto *command = actions_[index];
        dismiss();
        command->on_click();
    }
public:
    ActionMenu() { set_visible(false); set_focusable(true); set_wants_tab(true); }
    void present(Point at, Widget *origin, std::vector<Button *> actions) {
        if (actions.empty()) return;
        actions_ = std::move(actions);
        origin_ = origin;
        set_bounds({0, 0, window()->width(), window()->height()});
        row_ = ui_px(31);
        rows_ = std::clamp((height()-ui_px(12))/row_, 1, count());
        int w = std::min(width(), ui_px(340)), h = rows_*row_;
        card_ = {std::clamp(at.x, 0, width()-w), std::max(0, std::min(at.y, height()-h-ui_px(4))), w, h};
        first_ = current_ = 0;
        set_visible(true);
        window()->set_focus_scope(this);
        set_focus();
    }
    void dismiss() {
        if (!is_visible()) return;
        set_visible(false);
        if (is_focused()) {
            window()->set_focus_scope(nullptr);
            origin_->set_focus();
        }
    }
    void on_paint(Painter &p) override {
        auto &t = current_theme();
        p.draw_shadow(card_, ui_px(8));
        p.fill_rounded_rect(card_, ui_px(7), t.surface());
        for (int i = 0; i < rows_; ++i) {
            Button &cmd = *actions_[first_+i];
            Rect r{card_.x+ui_px(4), card_.y+i*row_+1, card_.width-ui_px(8), row_-2};
            if (first_+i == current_) p.fill_rounded_rect(r, ui_px(5), t.surface_active());
            r.x += ui_px(8);
            r.width -= ui_px(16);
            p.draw_text(r, cmd.text(), t.default_font(), !cmd.is_enabled() ? t.text_muted() :
                        cmd.style() == ButtonStyle::Primary ? t.accent() : t.text_primary());
        }
        if (rows_ < count()) p.fill_rect({card_.right()-ui_px(4), card_.y+first_*card_.height/count(),
                                         ui_px(3), rows_*card_.height/count()}, t.accent());
        p.draw_rounded_rect(card_, ui_px(7), t.control_border());
    }
    void on_mouse_move(MouseEvent &e) override {
        int next = hit(e.pos());
        if (next != current_) { current_ = next; update(card_); }
    }
    void on_mouse_down(MouseEvent &e) override {
        int i = hit(e.pos());
        if (i < 0) dismiss();
        else if (e.button() == MouseButton::Left) activate(i);
    }
    void on_mouse_wheel(MouseEvent &e) override {
        first_ = std::clamp(first_ + e.wheel()*2, 0, count()-rows_);
        current_ = hit(e.pos());
        update(card_);
        e.accept();
    }
    void on_key_down(KeyEvent &e) override {
        e.accept();
        switch (e.keysym()) {
        case XK_Escape: case XK_F10: return dismiss();
        case XK_Return: case XK_KP_Enter: case XK_space: return activate(current_);
        case XK_Home: current_ = 0; break;
        case XK_End: current_ = count()-1; break;
        case XK_Up: case XK_ISO_Left_Tab: current_ = current_ <= 0 ? count()-1 : current_-1; break;
        case XK_Tab:
            if (e.modifiers().shift) { current_ = current_ <= 0 ? count()-1 : current_-1; break; }
            [[fallthrough]];
        case XK_Down: current_ = (current_+1)%count(); break;
        default: return;
        }
        first_ = std::clamp(first_, current_-rows_+1, current_);
        update(card_);
    }
};
} // namespace Szponter
