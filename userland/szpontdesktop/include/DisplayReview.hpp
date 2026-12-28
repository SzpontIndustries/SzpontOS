#pragma once

#include "Shell.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>

namespace SzpontDesktop {

class DisplayReview final : public SzpontUI::Widget {
public:
    enum class Choice { Session, Retry, Replace };
    std::function<void(Choice)> choose;

    DisplayReview() : Widget("DisplayReview") {
        add_child(list_);
        for (auto choice : {Choice::Session, Choice::Retry, Choice::Replace}) {
            auto &button = buttons_[static_cast<int>(choice)];
            button = std::make_shared<SzpontUI::Button>();
            button->on_click.connect([this, choice] {
                if (choice == Choice::Replace && !confirm_) return confirm(true);
                if (choice == Choice::Session && confirm_) return confirm(false);
                choose(choice);
            });
            add_child(button);
        }
        buttons_[1]->set_style(SzpontUI::ButtonStyle::Primary);
        buttons_[2]->set_style(SzpontUI::ButtonStyle::Danger);
    }

    void present(std::vector<SzpontUI::ListEntry> rows, bool retried) {
        list_->set_entries(std::move(rows));
        retried_ = retried;
        confirm(false);
    }

    void focus_default() { buttons_[0]->set_focus(); }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(8), h = ThemeManager::instance().control_height();
        bool narrow = bounds.width < ui_px(540) && bounds.height >= ui_px(300);
        int w = narrow ? bounds.width - 2 * gap : (bounds.width - 4 * gap) / 3;
        int y = bounds.height - (narrow ? 3 : 1) * (gap + h);
        list_->set_bounds({gap, ui_px(66), bounds.width - 2 * gap, std::max(1, y - gap - ui_px(66))});
        for (int i = 0; i < 3; ++i)
            buttons_[i]->set_bounds({gap + (narrow ? 0 : i * (w + gap)), y + (narrow ? i * (h + gap) : 0), w, h});
    }

protected:
    void on_key_down(SzpontUI::KeyEvent &event) override {
        if (event.keysym() != XK_Escape) return;
        event.accept();
        if (confirm_) return confirm(false);
        choose(Choice::Session);
    }

    void on_paint(SzpontUI::Painter &p) override {
        using namespace SzpontUI;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(12), ui_px(4), width() - ui_px(24), ui_px(32)},
            shell_text("Saved display layout rejected", "Odrzucono zapisany układ ekranów"),
            theme.title_font(), theme.text_primary());
        auto hint = confirm_ ? shell_text("Use the active modes at future logins?", "Używać aktywnych trybów przy kolejnych logowaniach?") :
            retried_ ? shell_text("Retry failed. The saved profile was not replaced.", "Ponowna próba nie powiodła się. Profil nie został zastąpiony.") :
            shell_text("Reconnect the monitors and retry, or keep the active modes.", "Podłącz monitory i ponów próbę lub pozostaw aktywne tryby.");
        p.draw_text({ui_px(12), ui_px(36), width() - ui_px(24), ui_px(26)}, hint,
                    theme.default_font(), theme.text_secondary());
    }

private:
    void confirm(bool value) {
        confirm_ = value;
        buttons_[0]->set_text(value ? shell_text("Cancel", "Anuluj") : shell_text("This session only", "Tylko w tej sesji"));
        buttons_[1]->set_text(shell_text("Rescan and retry", "Wykryj i ponów"));
        buttons_[1]->set_enabled(!value);
        buttons_[2]->set_text(value ? shell_text("Replace profile", "Zastąp profil") : shell_text("Save active modes…", "Zapisz aktywne…"));
        focus_default();
        update();
    }

    std::shared_ptr<SzpontUI::ListBox> list_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::Button> buttons_[3];
    bool confirm_{}, retried_{};
};

} // namespace SzpontDesktop
