#pragma once

#include "Shell.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include <map>
#include <set>

namespace SzpontDesktop {

struct StartupFailure {
    enum Kind { Catalog, Invalid, Missing, Directory, Terminal, Exec } kind;
    std::string name;
    int error{};

    std::string reason() const {
        switch (kind) {
        case Catalog: return error == EAGAIN ? shell_text("Catalog changed during scan", "Katalog zmienił się podczas odczytu") :
            shell_text("Cannot read startup catalog", "Nie można odczytać katalogu autostartu");
        case Invalid: return shell_text("Unreadable or invalid entry", "Nieczytelny lub błędny wpis");
        case Missing: return shell_text("Program unavailable (Exec / TryExec)", "Program niedostępny (Exec / TryExec)");
        case Directory: return shell_text("Working directory unavailable", "Niedostępny katalog roboczy");
        case Terminal: return shell_text("Terminal unavailable", "Terminal niedostępny");
        case Exec: return shell_text("Launch failed (exec)", "Błąd uruchamiania (exec)");
        }
        return {};
    }
};

class StartupReview final : public SzpontUI::Widget {
public:
    enum class Choice { Retry, Skip, Settings, Later };
    std::function<void(Choice, std::set<std::string>)> choose;

    StartupReview() : Widget("StartupReview") {
        list_->set_multiple(true);
        add_child(list_);
        for (auto choice : {Choice::Retry, Choice::Skip, Choice::Settings, Choice::Later}) {
            auto &button = buttons_[static_cast<int>(choice)];
            button = std::make_shared<SzpontUI::Button>();
            button->on_click.connect([this, choice] {
                std::set<std::string> ids;
                for (int i : list_->selected_indices()) ids.insert(ids_[i]);
                if (!ids.empty() || choice == Choice::Settings || choice == Choice::Later)
                    choose(choice, std::move(ids));
            });
            add_child(button);
        }
        buttons_[0]->set_style(SzpontUI::ButtonStyle::Primary);
    }

    void present(const std::map<std::string, StartupFailure> &failures) {
        std::vector<SzpontUI::ListEntry> rows;
        ids_.clear();
        for (const auto &[id, failure] : failures) {
            ids_.push_back(id);
            std::string title = id.empty() ? shell_text("Startup catalog", "Katalog autostartu") :
                failure.name.empty() || failure.name == id ? id : failure.name + "  (" + id + ")";
            auto detail = failure.reason();
            if (failure.error) detail += " · errno " + std::to_string(failure.error);
            rows.push_back({std::move(title), std::move(detail), {}});
        }
        list_->set_entries(std::move(rows));
        buttons_[0]->set_text(shell_text("Retry", "Ponów"));
        buttons_[1]->set_text(shell_text("Skip for session", "Pomiń w tej sesji"));
        buttons_[2]->set_text(shell_text("Settings", "Ustawienia"));
        buttons_[3]->set_text(shell_text("Later", "Później"));
        update();
    }

    void focus_list() { list_->set_focus(); }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(8), h = ThemeManager::instance().control_height();
        int w = (bounds.width - gap * 5) / 4;
        int y = bounds.height - gap - h;
        list_->set_bounds({gap, ui_px(68), bounds.width - 2 * gap, std::max(1, y - gap - ui_px(68))});
        for (int i = 0; i < 4; ++i) buttons_[i]->set_bounds({gap + i * (w + gap), y, w, h});
    }

protected:
    void on_key_down(SzpontUI::KeyEvent &event) override {
        if (event.keysym() != XK_Escape) return;
        event.accept();
        choose(Choice::Later, {});
    }

    void on_paint(SzpontUI::Painter &p) override {
        using namespace SzpontUI;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(12), ui_px(4), width() - ui_px(24), ui_px(32)},
            shell_text("Startup problems", "Problemy z autostartem"), theme.title_font(), theme.text_primary());
        p.draw_text({ui_px(12), ui_px(36), width() - ui_px(24), ui_px(26)},
            shell_text("Ctrl/Shift: select apps · Reopen: Session menu → F8",
                       "Ctrl/Shift: zaznacz aplikacje · Otwórz ponownie: menu sesji → F8"),
            theme.default_font(), theme.text_secondary());
    }

private:
    std::shared_ptr<SzpontUI::ListBox> list_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::Button> buttons_[4];
    std::vector<std::string> ids_;
};

} // namespace SzpontDesktop
