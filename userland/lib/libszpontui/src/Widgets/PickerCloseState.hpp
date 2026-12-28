#pragma once

// Installed as the window root while the writer drains. Removing the listing
// also releases mouse capture and focus, including nested text controls.
struct PickerCloseState : Widget {
    enum class Phase { Browsing, Writing, Review, Leaving, Closing, Closed };
    Phase phase{Phase::Browsing};
    std::shared_ptr<Button> stay{std::make_shared<Button>(picker_text("Stay here"))};
    std::shared_ptr<Button> leave{std::make_shared<Button>(picker_text("Leave without confirmation"))};
    std::shared_ptr<Button> retry{std::make_shared<Button>(picker_text("Retry (F5)"))};
    std::string settings, history;
    bool accepting{};

    PickerCloseState() : Widget("PickerCloseState") {
        for (auto &button : {stay, leave, retry}) add_child(button);
        retry->set_style(ButtonStyle::Primary);
    }

    void display(Phase next) {
        phase = next;
        for (auto &button : {stay, leave, retry}) button->set_visible(next == Phase::Review);
        if (next == Phase::Review) stay->set_focus();
        else if (auto *win = window()) win->set_focused_widget(nullptr);
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int gap = ui_px(10), w = std::max(1, std::min(width() - gap * 4, ui_px(600)));
        int x = (width() - w) / 2, y = height() / 2 + ui_px(66);
        int h = ThemeManager::instance().control_height();
        stay->set_bounds({x, y, w / 4, h});
        leave->set_bounds({x + w / 4 + gap, y, w / 2 - 2 * gap, h});
        retry->set_bounds({x + w - w / 4, y, w / 4, h});
    }

    void on_paint(Painter &painter) override {
        const auto &theme = current_theme();
        int x = std::max(ui_px(10), (width() - ui_px(600)) / 2);
        Rect line{x, height() / 2 - ui_px(102), width() - 2 * x, ui_px(36)};
        bool review = phase == Phase::Review;
        painter.draw_text(line, review ? picker_text("Changes not confirmed") : picker_text("Finishing file picker…"),
                          theme.title_font(), theme.text_primary());
        if (!review) return;
        auto draw = [&](const std::string &message, Color color) {
            line.y += ui_px(29);
            painter.draw_text(line, message, theme.default_font(), color);
        };
        draw(settings, theme.danger());
        draw(history, theme.danger());
        draw(picker_text("Retry uses your settings but keeps newer folder visits."), theme.text_secondary());
        draw(accepting ? picker_text("Leaving continues the selection. Changes may be lost.") :
                         picker_text("Leaving closes this window. Changes may be lost."), theme.text_secondary());
    }
};
