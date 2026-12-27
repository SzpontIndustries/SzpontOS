#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include "Shell.hpp"
#include "WindowManager.hpp"

namespace SzpontDesktop {

class PlacementExitDialog final : public SzpontUI::Widget {
public:
    enum class Choice { Return, Retry, Leave };
    std::function<void(Choice)> choose;

    PlacementExitDialog() : Widget("PlacementExitDialog") {
        for (auto &button : buttons_) {
            button = std::make_shared<SzpontUI::Button>();
            add_child(button);
        }
        buttons_[0]->on_click.connect([this] { choose(Choice::Return); });
        buttons_[1]->on_click.connect([this] { choose(Choice::Retry); });
        buttons_[2]->on_click.connect([this] { choose(Choice::Leave); });
        buttons_[1]->set_style(SzpontUI::ButtonStyle::Primary);
        buttons_[2]->set_style(SzpontUI::ButtonStyle::Danger);
    }

    void present(PlacementSave state, SessionMenu::Action action, bool install) {
        state_ = state;
        buttons_[0]->set_text(shell_text("Back to desktop", "Wróć do pulpitu"));
        buttons_[1]->set_text(shell_text("Retry", "Ponów"));
        buttons_[2]->set_text(install ? shell_text("Open installer", "Otwórz instalator") :
            action == SessionMenu::Action::Restart ? shell_text("Restart", "Uruchom ponownie") :
            action == SessionMenu::Action::PowerOff ? shell_text("Power off", "Wyłącz komputer") :
            shell_text("Sign out", "Wyloguj"));
        update();
    }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int w = (bounds.width - ui_px(48)) / 3;
        int h = ThemeManager::instance().control_height();
        for (int i = 0; i < 3; ++i)
            buttons_[i]->set_bounds({ui_px(16) + i * (w + ui_px(8)), bounds.height - h - ui_px(16), w, h});
    }

    void focus_default() { buttons_[0]->set_focus(); }

protected:
    void on_key_down(SzpontUI::KeyEvent &event) override {
        if (event.keysym() != XK_Escape) return;
        event.accept();
        choose(Choice::Return);
    }

    void on_paint(SzpontUI::Painter &p) override {
        using namespace SzpontUI;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        int w = width() - ui_px(32);
        p.draw_text({ui_px(16), ui_px(12), w, ui_px(38)},
            shell_text("Window layout not confirmed", "Nie potwierdzono zapisu układu okien"),
            theme.title_font(), theme.text_primary());
        p.draw_text({ui_px(16), ui_px(54), w, ui_px(26)}, reason(), theme.default_font(), theme.text_secondary());
        p.draw_text({ui_px(16), ui_px(82), w, ui_px(26)},
            shell_text("Leaving now may lose the latest window positions.",
                       "Zakończenie sesji grozi utratą ostatnich pozycji okien."),
            theme.default_font(), theme.text_primary());
    }

private:
    PlacementSave state_{PlacementSave::Failed};
    std::shared_ptr<SzpontUI::Button> buttons_[3];

    const char *reason() const {
        switch (state_) {
        case PlacementSave::Busy: return shell_text("The profile is locked. Retry when it is available.",
                                                    "Profil jest zablokowany. Ponów po zwolnieniu blokady.");
        case PlacementSave::AwaitingSync: return shell_text("Waiting for disk synchronization.",
                                                            "Trwa oczekiwanie na synchronizację z dyskiem.");
        case PlacementSave::Recovering: return shell_text("Recovery from the journal is still pending.",
                                                         "Odzyskiwanie z dziennika nie zostało zakończone.");
        case PlacementSave::Failed: return shell_text("Could not read or save the layout profile.",
                                                     "Nie udało się odczytać lub zapisać profilu układu.");
        default: return shell_text("The save has not finished yet.", "Zapis jeszcze się nie zakończył.");
        }
    }
};

} // namespace SzpontDesktop
