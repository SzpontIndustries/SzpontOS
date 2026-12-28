#pragma once

#include <SzpontSession/profile_repair.h>
#include <array>

namespace {

class RepairPanel final : public Widget {
    enum Page { Edit, Pick, Review, Failure, ConfirmSync } page = Edit;
    LoginLanguage tr;
    int &choice;
    profile_repair_t model{};
    int field{};
    LoginText error;
    std::array<const char *, PROFILE_COUNT> labels;
    std::array<std::shared_ptr<Button>, PROFILE_COUNT> rows;
    std::shared_ptr<Button> next = std::make_shared<Button>();
    std::shared_ptr<Button> back = std::make_shared<Button>();
    std::shared_ptr<Button> system = std::make_shared<Button>();
    std::shared_ptr<Button> last_good = std::make_shared<Button>();
    std::shared_ptr<Button> cancel = std::make_shared<Button>();
    std::shared_ptr<ListBox> list = std::make_shared<ListBox>();
    std::shared_ptr<TextBox> filter = std::make_shared<TextBox>();
    std::vector<std::string> options, matches;
    Rect card{};
    int step{};

    void finish(int result) {
        choice = result;
        Application::instance()->quit();
    }

    std::string display(int i, const std::string &value) const {
        if (i == PROFILE_REPEAT) return value == "1" ? tr("On", "Tak") : tr("Off", "Nie");
        if (i == PROFILE_POWER && value == "0") return tr("Never", "Nigdy");
        if (i == PROFILE_ZONE && value == ":/etc/localtime") return tr("System", "Systemowa");
        return value;
    }

    void refresh(bool preserve = false) {
        const int index = list->selected();
        const std::string current = preserve && index >= 0 && index < (int)matches.size()
                                  ? matches[index] : model.values[field];
        std::vector<ListEntry> entries;
        matches.clear();
        int selected = 0;
        for (const auto &value : options) {
            auto text = display(field, value);
            if (!filter->text().empty() && !strcasestr(text.c_str(), filter->text().c_str())) continue;
            if (current == value) selected = (int)entries.size();
            matches.push_back(value);
            entries.push_back({text, {}, {}});
        }
        list->set_entries(std::move(entries));
        if (!matches.empty()) list->set_selected(selected);
        next->set_enabled(!matches.empty());
    }

    void pick(int i) {
        if (page != Edit) return;
        field = i;
        options.clear();
        auto range = [&](int first, int last) {
            for (int n = first; n <= last; ++n) options.push_back(std::to_string(n));
        };
        switch (i) {
        case PROFILE_LANGUAGE: options = {"pl_PL.UTF-8", "en_US.UTF-8", "C.UTF-8"}; break;
        case PROFILE_LAYOUT: options = {"pl", "us"}; break;
        case PROFILE_ZONE: {
            if (zone_system_available()) options.emplace_back(":/etc/localtime");
            size_t count;
            auto *zones = zone_catalog_load("", &count);
            for (size_t n = 0; n < count; ++n) options.emplace_back(zones[n].name);
            free(zones);
            break;
        }
        case PROFILE_REPEAT: range(0, 1); break;
        case PROFILE_DELAY: range(SESSION_DELAY_MIN, SESSION_DELAY_MAX); break;
        case PROFILE_RATE: range(SESSION_RATE_MIN, SESSION_RATE_MAX); break;
        case PROFILE_ACCEL: range(1, 8); break;
        case PROFILE_THRESHOLD: range(0, 20); break;
        case PROFILE_POWER:
            for (int n : session_dpms_minutes) options.push_back(std::to_string(n));
            break;
        }
        matches.clear();
        filter->clear();
        show_page(Pick);
        if (options.size() > 30) filter->set_focus();
        else list->set_focus();
    }

    void select(int index) {
        if (page != Pick || index < 0 || index >= (int)matches.size()) return;
        if (!profile_select(&model, field, matches[index].c_str())) {
            error = {"Unavailable value. Choose another.", "Wartość niedostępna. Wybierz inną."};
            update();
            return;
        }
        show_page(Edit);
    }

    void advance() {
        if (page == Failure) return finish(RetryProfile);
        if (page == Pick) return select(list->selected());
        if (page == Edit) return show_page(Review);
        int state = profile_repair_save(&model);
        if (state == SESSION_DURABLE) return finish(RepairedProfile);
        bool uncertain = state == SESSION_UNSYNCED || state == SESSION_UNCERTAIN;
        show_page(uncertain && profile_needs_confirmation(&model) ? ConfirmSync : Failure);
        if (state == SESSION_CONFLICT)
            error = {"Settings changed or are busy. Read again.", "Ustawienia zmienione lub zajęte. Ponów odczyt."};
        else if (page == ConfirmSync)
            error = {"Save not confirmed. Retry verification without rewriting.",
                     "Zapis niepotwierdzony. Ponów kontrolę bez nadpisywania."};
        else if (uncertain)
            error = {"Backup not confirmed. Profile left unchanged.", "Kopia niepotwierdzona. Profil bez zmian."};
        else error = {"Save failed. Check disk space and permissions.", "Błąd zapisu. Sprawdź wolne miejsce i uprawnienia."};
    }

    void show_page(Page target) {
        page = target;
        if (page == Edit) model.restore_good = 0;
        last_good->set_visible(page == Edit && model.good.version.filesystem);
        error = {};
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            rows[i]->set_visible(page == Edit);
        }
        filter->set_visible(page == Pick);
        list->set_visible(page == Pick);
        next->set_enabled(true);
        back->set_visible(page != Failure && page != ConfirmSync);
        translate(tr);
        if (page == Edit) rows[field]->set_focus();
        else cancel->set_focus();
        if (width() && height()) arrange(bounds());
    }

public:
    void translate(LoginLanguage language) {
        tr = language;
        for (int i = 0; i < PROFILE_COUNT; ++i) rows[i]->set_text(display(i, model.values[i]));
        last_good->set_text(tr("Preview last good", "Ostatni poprawny profil"));
        cancel->set_text(tr("Cancel", "Anuluj"));
        system->set_text(tr("System only", "Systemowe"));
        filter->set_placeholder(tr("Filter choices", "Filtruj wartości"));
        next->set_text(page == Pick ? tr("Choose", "Wybierz") : page == Review && model.restore_good ? tr("Restore", "Przywróć") :
                       page == Review ? tr("Save", "Zapisz") :
                       page == Edit ? tr("Review", "Podsumuj") : tr("Retry", "Ponów"));
        back->set_text(page == Edit ? tr("Retry", "Ponów") : tr("Back", "Wstecz"));
        labels = {tr("Language", "Język"), tr("Keyboard layout", "Układ klawiatury"), tr("Time zone", "Strefa czasowa"),
                  tr("Repeat keys", "Powtarzanie klawiszy"), tr("Delay (ms)", "Opóźnienie (ms)"),
                  tr("Rate (Hz)", "Częstotliwość (Hz)"), tr("Pointer acceleration", "Przyspieszenie myszy"),
                  tr("Pointer threshold", "Próg myszy"), tr("Screen off (min)", "Wyłącz ekran (min)")};
        if (page == Pick) refresh(true);
        update();
    }

    RepairPanel(LoginLanguage language, int &result) : tr(language), choice(result) {
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            rows[i] = std::make_shared<Button>();
            rows[i]->on_click.connect([this, i] { pick(i); });
            add_child(rows[i]);
        }
        for (auto button : {cancel, system, back, next, last_good}) add_child(button);
        last_good->on_click.connect([this] {
            if (page != Edit || !model.good.version.filesystem) return;
            model.restore_good = 1;
            show_page(Review);
        });
        add_child(filter);
        add_child(list);
        next->set_style(ButtonStyle::Primary);
        cancel->on_click.connect([this] { finish(0); });
        system->on_click.connect([this] { finish(SystemProfile); });
        next->on_click.connect([this] { advance(); });
        back->on_click.connect([this] { if (page == Edit) finish(RetryProfile); else show_page(Edit); });
        filter->on_text_changed.connect([this](const std::string &) { refresh(); });
        filter->on_return_pressed.connect([this](const std::string &) { select(list->selected()); });
        list->on_activated.connect([this](int index) { select(index); });
        if (profile_repair_load(&model, getenv("HOME"))) show_page(Edit);
        else {
            show_page(Failure);
            error = {"Cannot safely repair this file. Check size and permissions.",
                     "Nie można naprawić pliku. Sprawdź rozmiar i uprawnienia."};
        }
    }

    void escape() {
        if (page == Pick || page == Review) show_page(Edit);
        else finish(0);
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(720, width() - 20);
        int h = page == Failure || page == ConfirmSync ? 180 : std::min(580, height() - 16);
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        last_good->set_bounds({card.right() - 252, card.y + 6, 232, 36});
        step = (h - 145) / PROFILE_COUNT;
        for (int i = 0; i < PROFILE_COUNT; ++i)
            rows[i]->set_bounds({card.x + w * 2 / 5, card.y + 78 + step * i, w * 3 / 5 - 20, step - 4});
        filter->set_bounds({card.x + 20, card.y + 78, w - 40, 36});
        list->set_bounds({card.x + 20, card.y + 120, w - 40, h - 190});
        int x = card.x + 20, slot = (w - 32) / 4;
        // A double-click on Review must not also confirm the write.
        for (auto button : {cancel, system, page == Review ? next : back, page == Review ? back : next}) {
            button->set_bounds({x, card.bottom() - 54, slot - 8, 36});
            x += slot;
        }
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.background());
        p.fill_rounded_rect(card, 14, theme.surface());
        auto title = page == Pick ? labels[field] : page == Review && model.restore_good ?
                     tr("Restore last successful login settings", "Przywróć ustawienia z ostatniego udanego logowania") :
                     page == Review ? tr("Confirm repair", "Potwierdź naprawę") :
                     tr("Repair regional settings", "Napraw ustawienia regionalne");
        p.draw_text({card.x + 20, card.y + 8, card.width - 40, 32}, title, theme.title_font(), theme.text_primary());
        std::string hint = tr(error);
        p.draw_text({card.x + 20, card.bottom() - 19, card.width - 40, 18}, tr("F5: Language", "F5: Język"),
                    theme.caption_font(), theme.text_secondary(), TextAlignment::Center);
        if (page == Edit) hint = tr("Invalid session.conf. * Suggested defaults. System only skips saving.",
                                    "Błędny session.conf. * Propozycje. Systemowe: sesja bez zapisu.");
        if (page == Review) hint = tr("Private backup: ", "Prywatna kopia: ") + std::string("~/.config/szpontos/") + model.name;
        auto font = theme.default_font();
        p.draw_text({card.x + 20, card.y + 42, card.width - 40, 28}, hint, font, theme.text_primary());
        if (page != Edit && page != Review) return;
        for (int i = 0; i < PROFILE_COUNT; ++i) {
            auto r = rows[i]->bounds();
            auto label = std::string(labels[i]) + (page == Edit && !model.recovered[i] ? " *" : "");
            p.draw_text({card.x + 20, r.y, r.x - card.x - 24, r.height}, label, font, theme.text_primary());
            if (page == Review) p.draw_text(r, display(i, model.restore_good ? model.preview[i] : model.values[i]),
                                            font, theme.text_primary());
        }
    }
};

class ProfileRepairWindow final : public SzpontUI::Window {
    std::shared_ptr<RepairPanel> panel;
public:
    ProfileRepairWindow(Size size, const char *title, LoginLanguage tr, int &choice)
        : Window(size, title), panel(std::make_shared<RepairPanel>(tr, choice)) { set_root_widget(panel); }
    void translate(LoginLanguage language) { panel->translate(language); }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) panel->escape();
    }
};

} // namespace
