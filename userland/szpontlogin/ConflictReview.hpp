#pragma once

#include <SzpontSession/settings_console_repair.h>

namespace {

class ConflictReview final : public Widget {
    LoginLanguage tr;
    int &choice;
    settings_plan_t plan{};
    settings_repair_t repair{};
    std::array<bool, SETTINGS_RECORDS> decided{};
    int index = 0;
    bool failed = false;
    bool done = false;
    Rect card{};
    std::shared_ptr<ListBox> paths = std::make_shared<ListBox>();
    std::shared_ptr<Button> keep = std::make_shared<Button>(), restore = std::make_shared<Button>(),
                            cancel = std::make_shared<Button>(), system = std::make_shared<Button>(),
                            back = std::make_shared<Button>(), next = std::make_shared<Button>();

    bool inspect(bool publish) {
        const char *home = getenv("HOME");
        char dir[256];
        if (!home || session_profile_path(home, dir, 0)) return false;
        settings_journal_t journal{};
        journal.lock = -1;
        // Records point into their own plan's path array. Never move the snapshot.
        std::unique_ptr<settings_plan_t, decltype(&free)> fresh(nullptr, free);
        if (publish) fresh.reset(static_cast<settings_plan_t *>(malloc(sizeof(settings_plan_t))));
        auto *p = publish ? fresh.get() : &plan;
        bool ok = p && settings_begin(&journal, dir, home, p) == SETTINGS_ACTIVE && settings_needs_review(p);
        if (ok && publish) {
            ok = settings_unchanged(&journal, &plan) && p->count == plan.count &&
                 !memcmp(plan.states, p->states, sizeof(plan.states)) &&
                 !memcmp(plan.observed, p->observed, sizeof(plan.observed)) &&
                 !memcmp(plan.siblings, p->siblings, sizeof(plan.siblings)) &&
                 settings_publish_review(&journal, p, &repair);
        }
        if (journal.lock >= 0) close(journal.lock);
        // Only the fresh, locked plan supplies payload bytes for publication.
        if (p) {
            free(p->log.bytes);
            p->log.bytes = nullptr;
        }
        return ok;
    }

    void finish(int result) {
        done = true;
        choice = result;
        Application::instance()->quit();
    }

    bool editing() const { return !failed && index < plan.count; }
    settings_file_state state(int i) const { return plan.states[plan.files[i].index]; }

    void decide(bool original) {
        if (!editing() || state(index) == SETTINGS_BASE) return;
        decided[index] = true;
        repair.items[index].restore = original;
        translate(tr);
        next->set_focus();
    }

    void advance() {
        if (failed) return finish(RetryProfile);
        if (editing()) {
            if (!decided[index]) return;
            ++index;
        } else {
            if (inspect(true)) return finish(RepairedProfile);
            failed = true;
        }
        translate(tr);
        cancel->set_focus();
    }

    std::string metadata(bool present, uint64_t size, uint64_t mode) const {
        if (!present) return tr("absent", "brak pliku");
        char text[80];
        snprintf(text, sizeof(text), tr("%lu bytes, mode %04o", "%lu B, uprawnienia %04o"),
                 (unsigned long)size, (unsigned)mode);
        return text;
    }

    const char *action(int i) const {
        return plan.files[i].base.filesystem ? tr("Restore original", "Przywróć oryginał") :
                                               tr("Remove new file", "Usuń nowy plik");
    }

    void show_paths() {
        std::vector<ListEntry> entries;
        for (int i = editing() ? index : 0; i < (editing() ? index + 1 : plan.count); ++i) {
            if (!editing()) entries.push_back({std::to_string(i + 1) + ". " +
                (repair.items[i].restore ? action(i) : tr("Keep", "Zachowaj")), {}, {}});
            // Escape control and non-ASCII bytes like the console. Split long paths
            // into scrollable rows so a common prefix cannot hide the filename.
            std::string line;
            for (const char *s = plan.files[i].path; *s; ++s) {
                unsigned char c = *s;
                if (c < 32 || c >= 127 || c == '\\') {
                    char hex[5];
                    snprintf(hex, sizeof(hex), "\\x%02x", (unsigned)c);
                    line += hex;
                } else line += c;
                if (line.size() >= 44 || !s[1]) {
                    entries.push_back({line, {}, {}});
                    line.clear();
                }
            }
        }
        paths->set_entries(std::move(entries));
        paths->set_selected(0);
    }

public:
    bool finished() const { return done; }
    void dismiss() { finish(0); }

    ConflictReview(LoginLanguage language, int &result) : tr(language), choice(result) {
        failed = !inspect(false);
        if (!failed) {
            memcpy(repair.magic, "SZPREP05", 8);
            repair.count = plan.count;
            for (int i = 0; i < plan.count; ++i) {
                repair.items[i] = plan.observed[i];
                decided[i] = state(i) == SETTINGS_BASE;
            }
        }
        add_child(paths);
        for (auto button : {keep, restore, cancel, system, back, next}) add_child(button);
        keep->on_click.connect([this] { decide(false); });
        restore->on_click.connect([this] { decide(true); });
        cancel->on_click.connect([this] { dismiss(); });
        system->on_click.connect([this] { finish(SystemProfile); });
        back->on_click.connect([this] {
            if (!index || failed) return;
            --index;
            translate(tr);
        });
        next->on_click.connect([this] { advance(); });
        translate(tr);
    }

    void translate(LoginLanguage language) {
        tr = language;
        cancel->set_text(tr("Cancel", "Anuluj"));
        system->set_text(tr("System only", "Systemowe"));
        back->set_text(tr("Back", "Wstecz"));
        back->set_visible(!failed && index > 0);
        next->set_text(failed ? tr("Retry", "Ponów") : !editing() ? tr("Apply plan", "Zatwierdź plan") :
                       index + 1 == plan.count ? tr("Review", "Podsumuj") : tr("Next", "Dalej"));
        next->set_enabled(!editing() || decided[index]);
        bool editable = editing() && state(index) != SETTINGS_BASE;
        keep->set_visible(editable);
        restore->set_visible(editable);
        if (editable) {
            keep->set_text(tr("Keep current state", "Zachowaj bieżący stan"));
            restore->set_text(action(index));
            keep->set_accent(decided[index] && !repair.items[index].restore);
            restore->set_accent(repair.items[index].restore);
        }
        paths->set_visible(!failed);
        if (!failed) show_paths();
        if (width() && height()) arrange(bounds());
        update();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(740, width() - 20), h = failed ? 202 : std::min(500, height() - 16);
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        int x = card.x + 20, y = card.bottom();
        paths->set_bounds({x, card.y + 78, w - 40, h - (editing() ? 300 : 158)});
        keep->set_bounds({x, y - 122, w / 2 - 24, 38});
        restore->set_bounds({card.x + w / 2 + 4, y - 122, w / 2 - 24, 38});
        // Put confirmation away from Next to prevent double-click approval.
        bool confirm = !failed && !editing();
        int slot = (w - 32) / 4;
        for (auto button : {cancel, system, confirm ? next : back, confirm ? back : next}) {
            button->set_bounds({x, y - 62, slot - 8, 36});
            x += slot;
        }
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.background());
        p.fill_rounded_rect(card, 14, theme.surface());
        auto line = [&](int y, const std::string &text) {
            p.draw_text({card.x + 20, y, card.width - 40, 26}, text, theme.default_font(), theme.text_primary());
        };
        std::string title = failed ? tr("Check settings again", "Sprawdź ustawienia ponownie") :
            !editing() ? tr("Confirm transaction repair", "Potwierdź naprawę transakcji") :
            plan.repairing ? tr("Interrupted repair", "Przerwana naprawa") : tr("Interrupted save", "Przerwany zapis");
        if (editing()) title += "   " + std::to_string(index + 1) + " / " + std::to_string(plan.count);
        p.draw_text({card.x + 20, card.y + 10, card.width - 40, 32}, title, theme.title_font(), theme.text_primary());
        p.draw_text({card.x + 20, card.bottom() - 24, card.width - 40, 20},
                    tr("F5: Language · System only skips repair for this session",
                       "F5: Język · Systemowe: pomiń naprawę tylko na tę sesję"),
                    theme.caption_font(), theme.text_secondary(), TextAlignment::Center);
        if (failed) {
            line(card.y + 48, tr("Settings changed or the plan could not be read or saved.",
                                "Ustawienia zmieniono lub nie udało się odczytać albo zapisać planu."));
            line(card.y + 78, tr("Retry to check the latest versions.", "Ponów, aby sprawdzić aktualne wersje."));
        } else if (editing()) {
            const auto &r = plan.files[index];
            const auto &d = plan.observed[index];
            line(card.y + 44, state(index) == SETTINGS_BASE ? tr("Already at original version", "Już w wersji pierwotnej") :
                 state(index) == SETTINGS_CHANGED ? tr("External change", "Zmiana zewnętrzna") :
                                                   tr("Written by interrupted save", "Wynik przerwanego zapisu"));
            line(card.bottom() - 210, tr("Current: ", "Obecnie: ") + metadata(d.target.filesystem, d.size, d.mode));
            line(card.bottom() - 180, tr("Original: ", "Pierwotnie: ") + metadata(r.base.filesystem, r.size, r.mode));
        } else {
            int restores = 0;
            for (int i = 0; i < plan.count; ++i) restores += repair.items[i].restore;
            line(card.y + 44, tr("Restore/remove: ", "Przywróć/usuń: ") + std::to_string(restores) +
                 tr("   Keep: ", "   Zachowaj: ") + std::to_string(plan.count - restores));
        }
    }
};

} // namespace
