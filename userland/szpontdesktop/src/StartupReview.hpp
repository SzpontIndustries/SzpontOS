#pragma once

#include "Shell.hpp"
#include "XdgApp.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include <map>
#include <set>

namespace SzpontDesktop {

struct StartupFailure {
    enum Kind { Catalog, Invalid, Missing, Directory, Terminal, Exec, Disabled, Uneditable,
                Changed, SaveFailed, Busy, Recovery, Unsynced, VerifyFailed, WorkerFailed, Deferred, Revised } kind;
    std::string name;
    int error{};
    std::shared_ptr<const XdgRegistry::AutostartEntry> reviewed{};

    std::string reason() const {
        switch (kind) {
        case Deferred: return shell_text("Skipped at login", "Pominięto przy logowaniu");
        case Revised: return shell_text("Changed — review before starting", "Zmieniono — sprawdź przed uruchomieniem");
        case Disabled: return shell_text("Disabled for this account", "Wyłączono dla tego konta");
        case Uneditable: return shell_text("Cannot disable: invalid, protected or non-XDG entry", "Nie można wyłączyć: wpis błędny, chroniony lub spoza XDG");
        case Changed: return shell_text("Entry or schedule changed — review in Settings", "Wpis lub harmonogram zmieniony — sprawdź w Ustawieniach");
        case SaveFailed: return shell_text("Cannot save startup preference", "Nie można zapisać ustawienia autostartu");
        case Busy: return shell_text("Settings busy — retry after the other save", "Ustawienia zajęte — ponów po zakończeniu zapisu");
        case Recovery: return shell_text("Save interrupted — open Settings for recovery", "Zapis przerwany — otwórz Ustawienia, aby odzyskać dane");
        case Unsynced: return shell_text("Committed, sync unconfirmed — reopen Settings", "Zapisano bez potwierdzenia synchronizacji — otwórz Ustawienia");
        case VerifyFailed: return shell_text("Cannot confirm disable in catalog", "Nie potwierdzono wyłączenia w katalogu");
        case WorkerFailed: return shell_text("Cannot start save worker", "Nie można uruchomić wątku zapisu");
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
    enum class Choice { Retry, Skip, Disable, Repair, Later };
    std::function<void(Choice, std::set<std::string>)> choose;

    StartupReview() : Widget("StartupReview") {
        list_->set_multiple(true);
        add_child(list_);
        list_->on_selected.connect([this](int) { update_repair(); });
        for (auto choice : {Choice::Retry, Choice::Skip, Choice::Disable, Choice::Repair, Choice::Later}) {
            auto &button = buttons_[static_cast<int>(choice)];
            button = std::make_shared<SzpontUI::Button>();
            button->on_click.connect([this, choice] {
                if (!confirm_.empty()) {
                    if (choice == Choice::Retry) choose(Choice::Disable, std::move(confirm_));
                    else cancel_confirmation();
                    return;
                }
                if (choice == Choice::Repair) {
                    if (can_repair()) choose(choice, {ids_[list_->selected()]});
                    return;
                }
                std::set<std::string> ids;
                for (int i : list_->selected_indices()) {
                    const auto &id = ids_[i];
                    if (!disabled_.count(id) && (choice != Choice::Disable || !id.empty())) ids.insert(id);
                }
                if (choice == Choice::Disable) {
                    if (ids.empty()) return;
                    confirm_ = std::move(ids);
                    list_->set_enabled(false);
                    buttons_[0]->set_text(shell_text("Confirm disable", "Wyłącz trwale"));
                    buttons_[1]->set_text(shell_text("Cancel", "Anuluj"));
                    for (int i = 2; i < 5; ++i) buttons_[i]->set_enabled(false);
                    buttons_[1]->set_focus();
                    update();
                    return;
                }
                if (!ids.empty() || choice == Choice::Later)
                    choose(choice, std::move(ids));
            });
            add_child(button);
        }
        buttons_[0]->set_style(SzpontUI::ButtonStyle::Primary);
    }

    static std::string title(bool manual) {
        return manual ? shell_text("Skipped startup apps", "Pominięte aplikacje autostartu") :
                        shell_text("Startup problems", "Problemy z autostartem");
    }

    void present(const std::map<std::string, StartupFailure> &failures, bool saving, bool manual) {
        std::vector<SzpontUI::ListEntry> rows;
        int index = list_->selected();
        std::string previous = index >= 0 ? ids_[index] : "";
        ids_.clear();
        disabled_.clear();
        saving_ = saving;
        manual_ = manual;
        for (const auto &[id, failure] : failures) {
            if (failure.kind == StartupFailure::Disabled) disabled_.insert(id);
            ids_.push_back(id);
            std::string title = id.empty() ? shell_text("Startup catalog", "Katalog autostartu") :
                failure.name.empty() || failure.name == id ? id : failure.name + "  (" + id + ")";
            auto detail = failure.reason();
            if (manual && failure.reviewed && failure.reviewed->active())
                detail += " · " + failure.reviewed->app.exec;
            if (failure.error) detail += " · errno " + std::to_string(failure.error);
            rows.push_back({std::move(title), std::move(detail), {}});
        }
        list_->set_entries(std::move(rows));
        if (index >= 0) {
            auto it = std::find(ids_.begin(), ids_.end(), previous);
            list_->set_selected(it == ids_.end() ? -1 : int(it - ids_.begin()));
        } else if (ids_.size() > 1 && ids_.front().empty()) list_->set_selected(1);
        cancel_confirmation();
    }

    void cancel_confirmation() {
        confirm_.clear();
        list_->set_enabled(true);
        for (int i = 0; i < 3; ++i) buttons_[i]->set_enabled(!saving_ && ids_.size() > disabled_.size());
        buttons_[0]->set_text(manual_ && !(ids_.size() == 1 && ids_.front().empty()) ?
                              shell_text("Run now", "Uruchom teraz") : shell_text("Retry", "Ponów"));
        buttons_[1]->set_text(shell_text("Skip for session", "Pomiń w tej sesji"));
        buttons_[2]->set_text(shell_text("Disable always…", "Wyłącz trwale…"));
        buttons_[3]->set_text(shell_text("Repair…", "Napraw…"));
        update_repair();
        buttons_[4]->set_enabled(true);
        buttons_[4]->set_text(disabled_.size() == ids_.size() ? shell_text("Close", "Zamknij") : shell_text("Later", "Później"));
        update();
    }

    void focus_list() { list_->set_focus(); }

    void arrange(SzpontUI::Rect bounds) override {
        using namespace SzpontUI;
        Widget::arrange(bounds);
        int gap = ui_px(8), h = ThemeManager::instance().control_height();
        int w = (bounds.width - gap * 6) / 5;
        int y = bounds.height - gap - h;
        list_->set_bounds({gap, ui_px(68), bounds.width - 2 * gap, std::max(1, y - gap - ui_px(68))});
        for (int i = 0; i < 5; ++i) buttons_[i]->set_bounds({gap + i * (w + gap), y, w, h});
    }

protected:
    void on_key_down(SzpontUI::KeyEvent &event) override {
        if (event.keysym() != XK_Escape) return;
        event.accept();
        if (!confirm_.empty()) return cancel_confirmation();
        choose(Choice::Later, {});
    }

    void on_paint(SzpontUI::Painter &p) override {
        using namespace SzpontUI;
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.surface());
        p.draw_text({ui_px(12), ui_px(4), width() - ui_px(24), ui_px(32)},
            title(manual_), theme.title_font(), theme.text_primary());
        std::string hint = shell_text("Repair: select one app · Ctrl/Shift: batch actions · Reopen: F8",
                                      "Naprawa: wybierz jedną aplikację · Ctrl/Shift: wiele · Ponownie: F8");
        if (manual_) hint = shell_text("Select apps with Ctrl/Shift · Refresh: Session menu → F8",
                                      "Zaznacz aplikacje klawiszami Ctrl/Shift · Odśwież: menu sesji → F8");
        if (saving_) hint = shell_text("Saving startup preferences…", "Zapisywanie ustawień autostartu…");
        if (!confirm_.empty()) hint = shell_text("Disable at future logins for this account? Selected: ",
                                                 "Wyłączyć przy kolejnych logowaniach na to konto? Zaznaczono: ") + std::to_string(confirm_.size());
        p.draw_text({ui_px(12), ui_px(36), width() - ui_px(24), ui_px(26)}, hint, theme.default_font(), theme.text_secondary());
    }

private:
    bool can_repair() const {
        int i = list_->selected();
        return !saving_ && confirm_.empty() && i >= 0 && size_t(i) < ids_.size() && !ids_[i].empty() &&
               list_->selected_indices().size() == 1 && list_->selected_indices().count(i);
    }
    void update_repair() { buttons_[3]->set_enabled(can_repair()); }
    std::shared_ptr<SzpontUI::ListBox> list_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::Button> buttons_[5];
    std::set<std::string> confirm_, disabled_;
    bool saving_{}, manual_{};
    std::vector<std::string> ids_;
};

} // namespace SzpontDesktop
