#pragma once

#include <SzpontSession/settings_recovery.h>
#include <array>

namespace {

// Keep the snapshot, not a writer lock, while the user reviews the repair.
class ProfileRepair {
    session_update_t source{}, backup{};
    size_t length{};
    settings_journal_t journal{};
    std::string lock_path;

    bool writer_current() const {
        file_version_t held{}, missing{};
        return !fversion(journal.lock, &held) && settings_matches(lock_path.c_str(), &held) &&
               settings_matches(journal.active, &missing) && settings_matches(journal.committed, &missing);
    }

    bool unchanged() const {
        struct stat st{};
        return writer_current() && !lstat(source.path, &st) && S_ISREG(st.st_mode) && st.st_uid == geteuid() &&
               !(st.st_mode & 0022) && st.st_nlink == 1 && st.st_size == (off_t)length &&
               session_matches(&source, &source.base);
    }

    static int before_publish(void *ctx, const file_version_t *) {
        auto &repair = *static_cast<ProfileRepair *>(ctx);
        return repair.unchanged() && session_matches(&repair.backup, &repair.backup.published) ? 0 : EAGAIN;
    }

    static int confirm(session_update_t &update, int state) {
        if (state == SESSION_UNSYNCED || state == SESSION_UNCERTAIN)
            return session_confirm_profile(&update);
        return state;
    }

    int publish(const session_settings_t &settings) {
        file_version_t parent{};
        if (fversion(source.dir, &parent) || !session_same_object(&source.parent, &parent))
            return SESSION_CONFLICT;
        if (needs_confirmation()) {
            if (!writer_current() || !session_matches(&backup, &backup.published)) return SESSION_CONFLICT;
            return session_confirm_profile(&source);
        }
        if (!unchanged()) return SESSION_CONFLICT;
        // A zero target version means create-only. Use the same checked sibling
        // publication and directory barrier as for the profile itself.
        backup = source;
        backup.base = {};
        strcpy(strrchr(backup.path, '/') + 1, name.c_str());
        backup.publication = session_replace(&backup, source.original, length, &backup.base, &backup.published);
        int state = confirm(backup, backup.publication);
        if (state != SESSION_DURABLE) return state;
        if (before_publish(this, nullptr)) return SESSION_CONFLICT;
        return confirm(source, session_commit_checked(&source, &settings, before_publish, this));
    }

public:
    enum Field { Language, Layout, Zone, Repeat, Delay, Rate, Accel, Threshold, Power, Count };
    using Values = std::array<std::string, Count>;
    Values values;
    std::array<bool, Count> recovered{};
    std::string name;

    static constexpr const char *keys[Count] = {"LANG", "XKB_DEFAULT_LAYOUT", "TZ", "KEYBOARD_REPEAT",
        "KEYBOARD_DELAY_MS", "KEYBOARD_RATE_HZ", "POINTER_ACCEL", "POINTER_THRESHOLD", "DPMS_OFF_MINUTES"};

    bool parse(session_settings_t &settings) const {
        std::string text;
        for (int i = 0; i < Count; ++i) text += keys[i] + ("=" + values[i] + "\n");
        return !session_parse_profile(text.data(), &settings);
    }

    bool salvage() {
        auto s = session_system_settings();
        values = {s.lang + 5, session_layout(&s), s.zone + 3, std::to_string(s.input.repeat),
                  std::to_string(s.input.delay_ms), std::to_string(s.input.rate_hz),
                  std::to_string(s.input.acceleration), std::to_string(s.input.threshold),
                  std::to_string(s.dpms_minutes)};
        if (!parse(s)) values[Zone] = "UTC";
        Values candidates;
        std::array<int, Count> occurrences{};
        std::string bytes(source.original, length);
        for (size_t start = 0; start < length;) {
            size_t end = bytes.find('\n', start);
            auto line = bytes.substr(start, end - start);
            if (!line.empty() && line.back() == '\r') line.pop_back();
            auto eq = line.find('=');
            for (int i = 0; i < Count; ++i) {
                if (line.substr(0, eq) != keys[i]) continue;
                ++occurrences[i];
                if (eq != std::string::npos && line.find('\0') == std::string::npos && line.find('\r') == std::string::npos)
                    candidates[i] = line.substr(eq + 1);
            }
            if (end == std::string::npos) break;
            start = end + 1;
        }
        // Validate each unique field independently against a complete record.
        // Never expose raw damaged text to the UI or the environment.
        for (int i = 0; i < Count; ++i) {
            if (occurrences[i] != 1 || candidates[i].empty()) continue;
            values[i].swap(candidates[i]);
            if (!parse(s)) values[i].swap(candidates[i]);
            else {
                recovered[i] = true;
                if (i >= Repeat) values[i] = std::to_string(atoi(values[i].c_str()));
            }
        }
        return parse(s);
    }

    bool load(const char *home) {
        char dir[256];
        if (getuid() != geteuid() || getgid() != getegid() || session_profile_path(home, dir, 0)) return false;
        strcpy(source.home, home);
        strcat(strcpy(source.path, dir), "/session.conf");
        lock_path = std::string(dir) + "/.settings.lock";
        source.dir = session_lock_profile(home, LOCK_SH);
        if (source.dir < 0) return false;
        struct stat st{};
        bool ok = !fversion(source.dir, &source.parent) && !session_attached(&source) &&
                  !lstat(source.path, &st) && S_ISREG(st.st_mode);
        int fd = ok ? openat(source.dir, "session.conf", O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC) : -1;
        ok = fd >= 0 && !fversion(fd, &source.base) && !fstat(fd, &st) && S_ISREG(st.st_mode) &&
             st.st_uid == geteuid() && !(st.st_mode & 0022) && st.st_nlink == 1 &&
             st.st_size >= 0 && st.st_size < (off_t)sizeof(source.original);
        while (ok && length < (size_t)st.st_size) {
            ssize_t n = read(fd, source.original + length, st.st_size - length);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) ok = false;
            else length += n;
        }
        if (fd >= 0 && close(fd)) ok = false;
        ok = ok && session_matches(&source, &source.base);
        close(source.dir);
        source.dir = -1;
        if (!ok) return false;
        char check[256];
        session_settings_t valid;
        memcpy(check, source.original, length + 1);
        if (!memchr(check, 0, length) && !session_parse_profile(check, &valid)) return false;
        unsigned char random[16];
        if (getentropy(random, sizeof(random))) return false;
        name = "session.conf.bak-";
        for (auto byte : random) name += "0123456789abcdef"[byte & 15];
        return salvage();
    }

    bool needs_confirmation() const {
        return source.pending == SESSION_INSTALL || source.published.filesystem;
    }

    int save() {
        session_settings_t settings;
        char dir[256];
        if (!parse(settings)) return SESSION_NOT_PUBLISHED;
        if (session_profile_path(source.home, dir, 0) || session_attached(&source)) return SESSION_CONFLICT;
        journal.lock = -1;
        int result = SESSION_CONFLICT;
        auto status = settings_open_profile(&journal, dir, source.home, 0);
        if (status == SETTINGS_OK) {
            source.dir = open(dir, O_RDONLY | O_NOFOLLOW | O_DIRECTORY | O_CLOEXEC);
            if (source.dir >= 0) {
                if (!flock(source.dir, LOCK_EX | LOCK_NB)) result = publish(settings);
                close(source.dir);
            } else result = SESSION_NOT_PUBLISHED;
        } else if (status == SETTINGS_IO) result = SESSION_NOT_PUBLISHED;
        if (journal.lock >= 0) close(journal.lock);
        return result;
    }
};

class RepairPanel final : public Widget {
    using Model = ProfileRepair;
    enum Page { Edit, Pick, Review, Failure, ConfirmSync } page = Edit;
    LoginLanguage tr;
    int &choice;
    Model model;
    int field{};
    std::string error;
    std::array<const char *, Model::Count> labels;
    std::array<std::shared_ptr<Button>, Model::Count> rows;
    std::shared_ptr<Button> next = std::make_shared<Button>();
    std::shared_ptr<Button> back = std::make_shared<Button>();
    std::shared_ptr<Button> system = std::make_shared<Button>();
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
        if (i == Model::Repeat) return value == "1" ? tr("On", "Tak") : tr("Off", "Nie");
        if (i == Model::Power && value == "0") return tr("Never", "Nigdy");
        if (i == Model::Zone && value == ":/etc/localtime") return tr("System", "Systemowa");
        return value;
    }

    void refresh() {
        std::vector<ListEntry> entries;
        matches.clear();
        int selected = 0;
        for (const auto &value : options) {
            auto text = display(field, value);
            if (!filter->text().empty() && !strcasestr(text.c_str(), filter->text().c_str())) continue;
            if (model.values[field] == value) selected = (int)entries.size();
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
        case Model::Language: options = {"pl_PL.UTF-8", "en_US.UTF-8", "C.UTF-8"}; break;
        case Model::Layout: options = {"pl", "us"}; break;
        case Model::Zone: {
            if (zone_system_available()) options.emplace_back(":/etc/localtime");
            size_t count;
            auto *zones = zone_catalog_load("", &count);
            for (size_t n = 0; n < count; ++n) options.emplace_back(zones[n].name);
            free(zones);
            break;
        }
        case Model::Repeat: range(0, 1); break;
        case Model::Delay: range(SESSION_DELAY_MIN, SESSION_DELAY_MAX); break;
        case Model::Rate: range(SESSION_RATE_MIN, SESSION_RATE_MAX); break;
        case Model::Accel: range(1, 8); break;
        case Model::Threshold: range(0, 20); break;
        case Model::Power:
            for (int n : session_dpms_minutes) options.push_back(std::to_string(n));
            break;
        }
        show_page(Pick);
        filter->clear();
        refresh();
        if (options.size() > 30) filter->set_focus();
        else list->set_focus();
    }

    void select(int index) {
        if (page != Pick || index < 0 || index >= (int)matches.size()) return;
        auto old = model.values[field];
        model.values[field] = matches[index];
        session_settings_t parsed;
        if (!model.parse(parsed)) {
            model.values[field] = old;
            error = tr("Unavailable value. Choose another.", "Wartość niedostępna. Wybierz inną.");
            update();
            return;
        }
        model.recovered[field] = true;
        show_page(Edit);
    }

    void advance() {
        if (page == Failure) return finish(RetryProfile);
        if (page == Pick) return select(list->selected());
        if (page == Edit) return show_page(Review);
        int state = model.save();
        if (state == SESSION_DURABLE) return finish(RepairedProfile);
        bool uncertain = state == SESSION_UNSYNCED || state == SESSION_UNCERTAIN;
        show_page(uncertain && model.needs_confirmation() ? ConfirmSync : Failure);
        if (state == SESSION_CONFLICT)
            error = tr("Settings changed or are busy. Read again.", "Ustawienia zmienione lub zajęte. Ponów odczyt.");
        else if (page == ConfirmSync)
            error = tr("Save not confirmed. Retry verification without rewriting.",
                       "Zapis niepotwierdzony. Ponów kontrolę bez nadpisywania.");
        else if (uncertain)
            error = tr("Backup not confirmed. Profile left unchanged.", "Kopia niepotwierdzona. Profil bez zmian.");
        else error = tr("Save failed. Check disk space and permissions.", "Błąd zapisu. Sprawdź wolne miejsce i uprawnienia.");
    }

    void show_page(Page target) {
        page = target;
        error.clear();
        for (int i = 0; i < Model::Count; ++i) {
            rows[i]->set_visible(page == Edit);
            rows[i]->set_text(display(i, model.values[i]));
        }
        filter->set_visible(page == Pick);
        list->set_visible(page == Pick);
        next->set_enabled(true);
        next->set_text(page == Pick ? tr("Choose", "Wybierz") : page == Review ? tr("Save", "Zapisz") :
                       page == Edit ? tr("Review", "Podsumuj") : tr("Retry", "Ponów"));
        back->set_visible(page != Failure && page != ConfirmSync);
        back->set_text(page == Edit ? tr("Retry", "Ponów") : tr("Back", "Wstecz"));
        if (page == Edit) rows[field]->set_focus();
        else cancel->set_focus();
        if (width() && height()) arrange(bounds());
        update();
    }

public:
    RepairPanel(LoginLanguage language, int &result) : tr(language), choice(result) {
        labels = {tr("Language", "Język"), tr("Keyboard layout", "Układ klawiatury"), tr("Time zone", "Strefa czasowa"),
                  tr("Repeat keys", "Powtarzanie klawiszy"), tr("Delay (ms)", "Opóźnienie (ms)"),
                  tr("Rate (Hz)", "Częstotliwość (Hz)"), tr("Pointer acceleration", "Przyspieszenie myszy"),
                  tr("Pointer threshold", "Próg myszy"), tr("Screen off (min)", "Wyłącz ekran (min)")};
        for (int i = 0; i < Model::Count; ++i) {
            rows[i] = std::make_shared<Button>();
            rows[i]->on_click.connect([this, i] { pick(i); });
            add_child(rows[i]);
        }
        for (auto button : {cancel, system, back, next}) add_child(button);
        add_child(filter);
        add_child(list);
        cancel->set_text(tr("Cancel", "Anuluj"));
        system->set_text(tr("System only", "Systemowe"));
        next->set_style(ButtonStyle::Primary);
        cancel->on_click.connect([this] { finish(0); });
        system->on_click.connect([this] { finish(SystemProfile); });
        next->on_click.connect([this] { advance(); });
        back->on_click.connect([this] { if (page == Edit) finish(RetryProfile); else show_page(Edit); });
        filter->set_placeholder(tr("Filter choices", "Filtruj wartości"));
        filter->on_text_changed.connect([this](const std::string &) { refresh(); });
        filter->on_return_pressed.connect([this](const std::string &) { select(list->selected()); });
        list->on_activated.connect([this](int index) { select(index); });
        if (model.load(getenv("HOME"))) show_page(Edit);
        else {
            show_page(Failure);
            error = tr("Cannot safely repair this file. Check size and permissions.",
                       "Nie można naprawić pliku. Sprawdź rozmiar i uprawnienia.");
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
        step = (h - 145) / Model::Count;
        for (int i = 0; i < Model::Count; ++i)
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
        auto title = page == Pick ? labels[field] : page == Review ? tr("Confirm repair", "Potwierdź naprawę") :
                     tr("Repair regional settings", "Napraw ustawienia regionalne");
        p.draw_text({card.x + 20, card.y + 8, card.width - 40, 32}, title, theme.title_font(), theme.text_primary());
        std::string hint = error;
        if (page == Edit) hint = tr("Invalid session.conf. * Suggested defaults. System only skips saving.",
                                    "Błędny session.conf. * Propozycje. Systemowe: sesja bez zapisu.");
        if (page == Review) hint = tr("Private backup: ", "Prywatna kopia: ") + std::string("~/.config/szpontos/") + model.name;
        auto font = theme.default_font();
        p.draw_text({card.x + 20, card.y + 42, card.width - 40, 28}, hint, font, theme.text_primary());
        if (page != Edit && page != Review) return;
        for (int i = 0; i < Model::Count; ++i) {
            auto r = rows[i]->bounds();
            auto label = std::string(labels[i]) + (page == Edit && !model.recovered[i] ? " *" : "");
            p.draw_text({card.x + 20, r.y, r.x - card.x - 24, r.height}, label, font, theme.text_primary());
            if (page == Review) p.draw_text(r, display(i, model.values[i]), font, theme.text_primary());
        }
    }
};

class ProfileRepairWindow final : public SzpontUI::Window {
    std::shared_ptr<RepairPanel> panel;
public:
    ProfileRepairWindow(Size size, const char *title, LoginLanguage tr, int &choice)
        : Window(size, title), panel(std::make_shared<RepairPanel>(tr, choice)) { set_root_widget(panel); }
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape) panel->escape();
    }
};

} // namespace
