/*
 * SzpontOS graphical login manager
 * (C) Copyright by Szpont Industries. All rights reserved.
 */

#include <SzpontUI/SzpontUI.hpp>
#include <SzpontSession/install_session.h>
#include <SzpontSession/login_session.h>
#include <SzpontSession/session_clock.hpp>
#include <SzpontSession/session_override.h>
#include <SzpontAccounts/account_lock.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <pwd.h>
#include <shadow.h>
#include <crypt.h>
#include <grp.h>
#include <signal.h>
#include <errno.h>
#include <ctime>
#include <chrono>
#include <vector>
#include <string>
#include <memory>
#include <algorithm>
#include <sys/types.h>
#include <sys/wait.h>
#include <fcntl.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <X11/XKBlib.h>
#include <cctype>

using namespace SzpontUI;

struct LoginText {
    const char *english = "", *polish = "";
};

struct LoginLanguage {
    bool polish;
    const char *operator()(LoginText text) const { return polish ? text.polish : text.english; }
    const char *operator()(const char *english, const char *polish_text) const {
        return polish ? polish_text : english;
    }
};

static void translate_cancel(DialogPanel &dialog, LoginLanguage tr) {
    for (const auto &child : dialog.children()) {
        auto *button = dynamic_cast<Button *>(child.get());
        if (button && (button->text() == "Cancel" || button->text() == "Anuluj"))
            button->set_text(tr("Cancel", "Anuluj"));
    }
}

static bool language_key(const XEvent &event) {
    return event.type == KeyPress && !event.xkey.send_event &&
           event.xkey.keycode == XKeysymToKeycode(X11Backend::instance().display(), XK_F5);
}

struct LoginConfig {
    std::string session_command{"/usr/bin/szpontdesktop"};
    std::string session_name{"Szpont Experience"};
    std::string default_user{"szpont"};
    bool allow_root{true};
    uid_t min_uid{1000};
    std::string title{"Welcome to SzpontOS"};

    static LoginConfig load(const std::string &path) {
        LoginConfig cfg;
        FILE *f = fopen(path.c_str(), "r");
        if (!f) return cfg;

        char line[512];
        while (fgets(line, sizeof(line), f)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            if (*p == '#' || *p == ';' || *p == '[' || *p == '\n' || *p == '\r' || *p == '\0') {
                continue;
            }

            char *eq = strchr(p, '=');
            if (!eq) continue;

            *eq = '\0';
            char *key = p;
            char *val = eq + 1;

            char *endk = eq - 1;
            while (endk >= key && (*endk == ' ' || *endk == '\t' || *endk == '\r' || *endk == '\n')) {
                *endk-- = '\0';
            }

            while (*val == ' ' || *val == '\t') val++;
            char *endv = val + strlen(val);
            while (endv > val && isspace(static_cast<unsigned char>(endv[-1]))) *--endv = '\0';

            if (strcmp(key, "session_command") == 0) {
                if (*val) cfg.session_command = val;
            } else if (strcmp(key, "session_name") == 0) {
                if (*val) cfg.session_name = val;
            } else if (strcmp(key, "default_user") == 0) {
                if (*val) cfg.default_user = val;
            } else if (strcmp(key, "allow_root") == 0) {
                cfg.allow_root = (strcmp(val, "true") == 0 || strcmp(val, "1") == 0 || strcmp(val, "yes") == 0);
            } else if (strcmp(key, "min_uid") == 0) {
                cfg.min_uid = (uid_t)atoi(val);
            } else if (strcmp(key, "title") == 0) {
                if (*val) cfg.title = val;
            }
        }

        fclose(f);
        return cfg;
    }
};

struct UserInfo {
    std::string username;
    std::string display_name;
    std::string monogram;
    uid_t uid{0};
    gid_t gid{0};
};

static std::string make_monogram(const std::string &name) {
    if (name.empty()) return "??";
    if (name == "root") return "RT";
    if (name == "szpont") return "SZ";
    if (name.length() == 1) {
        char c = (char)toupper((unsigned char)name[0]);
        return std::string(1, c);
    }
    char c1 = (char)toupper((unsigned char)name[0]);
    char c2 = (char)toupper((unsigned char)name[1]);
    return std::string{c1, c2};
}

static std::vector<UserInfo> discover_users(const LoginConfig &config) {
    std::vector<UserInfo> users;
    setpwent();
    struct passwd *pw = nullptr;

    while ((pw = getpwent()) != nullptr) {
        if (!pw->pw_name || pw->pw_name[0] == '\0') continue;
        std::string uname = pw->pw_name;

        // Skip daemon or non-interactive shells
        std::string shell = pw->pw_shell ? pw->pw_shell : "";
        if (shell.find("nologin") != std::string::npos || shell.find("false") != std::string::npos) {
            continue;
        }

        // Skip system/privsep empty home directories
        std::string home = pw->pw_dir ? pw->pw_dir : "";
        if (home == "/var/empty" || home == "/nonexistent") {
            continue;
        }

        // Filter by UID policy
        if (pw->pw_uid == 0) {
            if (!config.allow_root) continue;
        } else if (pw->pw_uid < config.min_uid) {
            continue;
        }

        if (!getenv("SZPONT_LIVE") && !login_home_valid(pw)) continue;
        struct spwd *record = getspnam(uname.c_str());
        if (!record || !crypt_validhash(record->sp_pwdp)) continue;
        UserInfo u;
        u.username = uname;
        u.display_name = (pw->pw_gecos && *pw->pw_gecos) ? pw->pw_gecos : uname;
        auto comma = u.display_name.find(',');
        if (comma != std::string::npos) u.display_name.resize(comma);
        if (u.display_name.empty()) u.display_name = uname;
        u.monogram = make_monogram(uname);
        u.uid = pw->pw_uid;
        u.gid = pw->pw_gid;

        users.push_back(u);
    }
    endpwent();

    std::sort(users.begin(), users.end(), [&config](const UserInfo &a, const UserInfo &b) {
        const auto rank = [&](const UserInfo &user) {
            if (user.username == config.default_user) return 0;
            return user.uid == 0 ? 2 : 1;
        };
        if (rank(a) != rank(b)) return rank(a) < rank(b);
        return a.uid == b.uid ? a.username < b.username : a.uid < b.uid;
    });

    return users;
}

static bool authenticate_user(const std::string &username, const std::string &password, struct passwd **out_pw) {
    if (username.empty()) return false;

    struct passwd *pw = getpwnam(username.c_str());
    if (!pw) return false;

    struct spwd *sp = getspnam(username.c_str());
    if (!sp || password.find('\0') != std::string::npos || crypt_checkpass(password.c_str(), sp->sp_pwdp)) return false;
    if (out_pw) *out_pw = pw;
    return true;
}

enum { RetryProfile = 10, SystemProfile = 11, RepairedProfile = 12, ProfileLanguageChanged = 32 };

#include "ProfileRepair.hpp"
#include "ConflictReview.hpp"

using SzpontSession::SessionOverride;
static constexpr auto &languages = SessionOverride::languages;
static constexpr auto &layouts = SessionOverride::layouts;

class RegionPanel final : public Widget {
    LoginLanguage tr;
    SessionOverride &choice;
    size_t language{}, layout{};
    std::string defaults;
    std::string account_zone, zone;
    std::vector<std::string> zones, filtered;
    std::shared_ptr<TextBox> search = std::make_shared<TextBox>();
    std::shared_ptr<ListBox> list = std::make_shared<ListBox>();
    bool available{};
    bool failed{}, finished{};
    Rect card{};
    std::shared_ptr<Button> lang = std::make_shared<Button>(), keys = std::make_shared<Button>(),
                            cancel = std::make_shared<Button>(), start = std::make_shared<Button>();

    static std::string normalized(std::string name) {
        for (char &c : name) c = c == ' ' ? '_' : std::tolower(static_cast<unsigned char>(c));
        return name;
    }

    void filter() {
        auto query = normalized(search->text());
        std::vector<ListEntry> rows;
        rows.push_back({tr("Keep account setting: ", "Pozostaw ustawienie konta: ") + account_zone, {}, {}});
        filtered.clear();
        int selected = zone.empty() ? 0 : -1;
        for (const auto &name : zones) {
            if (normalized(name).find(query) == std::string::npos) continue;
            if (name == zone) selected = static_cast<int>(rows.size());
            filtered.push_back(name);
            rows.push_back({name, {}, {}});
        }
        list->set_entries(std::move(rows));
        list->set_selected(selected, false);
        update();
    }

    void preview() {
        // TZ is local to this short-lived dialog process, even on cancellation.
        const auto &name = zone.empty() ? account_zone : zone;
        session_settings_t checked{};
        available = session_setting(&checked, "TZ", name.c_str()) && !setenv("TZ", name.c_str(), 1);
        if (available) tzset();
        start->set_enabled(available);
        update();
    }

    void refresh() {
        lang->set_text(std::string(tr("Language (F5): ", "Język (F5): ")) + languages[language]);
        keys->set_text(std::string(tr("Keyboard (F6): ", "Klawiatura (F6): ")) +
                       (layout ? tr("Polish (PL)", "Polska (PL)") : tr("US", "Amerykańska (US)")));
        cancel->set_text(tr("Cancel", "Anuluj"));
        start->set_text(tr("Start session", "Uruchom sesję"));
        search->set_placeholder(tr("Search time zones… (F7)", "Szukaj strefy czasowej… (F7)"));
        filter();
    }

    void accept() {
        preview();
        if (!available) return;
        auto &backend = X11Backend::instance();
        auto previous = backend.keyboard_layout();
        if (previous != layouts[layout] && !backend.set_keyboard_layout(layouts[layout])) {
            if (previous.empty() || (backend.keyboard_layout() != previous && !backend.set_keyboard_layout(previous)))
                return dismiss();
            failed = true;
            return update();
        }
        finished = true;
        choice = {languages[language], layouts[layout], zone};
        Application::instance()->quit();
    }

public:
    RegionPanel(LoginLanguage language_ui, SessionOverride &result) : tr(language_ui), choice(result) {
        auto active = session_settings(1);
        for (size_t i = 0; i < languages.size(); ++i)
            if (!strcmp(active.lang + 5, languages[i])) language = i;
        layout = !strcmp(session_layout(&active), "pl");
        defaults = std::string(languages[language]) + " / " + layouts[layout];
        account_zone = active.zone + 3;
        size_t count;
        auto *catalog = zone_catalog_load("", &count);
        for (size_t i = 0; i < count; ++i) zones.emplace_back(catalog[i].name);
        free(catalog);
        add_child(lang);
        add_child(keys);
        add_child(search);
        add_child(list);
        add_child(cancel);
        add_child(start);
        search->on_text_changed.connect([this](const std::string &) { filter(); });
        list->on_selected.connect([this](int index) {
            if (index < 0 || static_cast<size_t>(index) > filtered.size()) return;
            zone = index ? filtered[index - 1] : "";
            preview();
        });
        lang->on_click.connect([this] {
            language = (language + 1) % languages.size();
            tr.polish = !strcmp(languages[language], "pl_PL.UTF-8");
            refresh();
        });
        keys->on_click.connect([this] {
            layout = (layout + 1) % layouts.size();
            failed = false;
            refresh();
        });
        cancel->on_click.connect([this] { dismiss(); });
        start->set_style(ButtonStyle::Primary);
        start->on_click.connect([this] { accept(); });
        refresh();
        preview();
    }

    void focus_start() { start->set_focus(); }
    bool done() const { return finished; }
    void dismiss() {
        finished = true;
        choice = {};
        Application::instance()->quit();
    }

    bool shortcut(const XKeyEvent &key) {
        if (key.send_event) return true;
        auto *display = X11Backend::instance().display();
        if (key.keycode == XKeysymToKeycode(display, XK_F5)) lang->on_click();
        else if (key.keycode == XKeysymToKeycode(display, XK_F6)) keys->on_click();
        else if (key.keycode == XKeysymToKeycode(display, XK_F7)) search->set_focus();
        else if (key.keycode == XKeysymToKeycode(display, XK_Escape)) cancel->on_click();
        else return false;
        return true;
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        int w = std::min(540, width() - 20), h = std::min(540, height() - 12);
        card = {(width() - w) / 2, (height() - h) / 2, w, h};
        lang->set_bounds({card.x + 20, card.y + 80, w - 40, 40});
        keys->set_bounds({card.x + 20, card.y + 128, w - 40, 40});
        search->set_bounds({card.x + 20, card.y + 206, w - 40, 38});
        list->set_bounds({card.x + 20, card.y + 252, w - 40, h - 354});
        cancel->set_bounds({card.x + 20, card.y + h - 60, w / 2 - 24, 40});
        start->set_bounds({card.x + w / 2 + 4, card.y + h - 60, w / 2 - 24, 40});
    }

    void on_paint(Painter &p) override {
        const auto &theme = current_theme();
        p.fill_rect({0, 0, width(), height()}, theme.background());
        p.fill_rounded_rect(card, 14, theme.surface());
        p.draw_text({card.x + 20, card.y + 10, card.width - 40, 32}, tr("This session only", "Tylko na tę sesję"),
                    theme.title_font(), theme.text_primary());
        p.draw_text({card.x + 20, card.y + 44, card.width - 40, 24}, tr("Defaults: ", "Domyślne: ") + defaults,
                    theme.default_font(), theme.text_secondary());
        p.draw_text({card.x + 20, card.y + 175, card.width - 40, 26},
                    failed ? tr("Cannot apply keyboard layout.", "Błąd zmiany układu klawiatury.") :
                    layout ? tr("Right Alt + A → ą", "Prawy Alt + A → ą") : tr("US keyboard layout", "Układ amerykański"),
                    theme.caption_font(), failed ? theme.danger() : theme.text_secondary());
        auto label = zone.empty() ? account_zone : zone;
        if (available) {
            SessionClock clock(time(nullptr));
            label += "   " + clock.short_date + "   " + clock.time;
        } else label += tr(" — unavailable", " — niedostępna");
        p.draw_text({card.x + 20, card.y + card.height - 98, card.width - 40, 30}, label,
                    theme.default_font(), available ? theme.text_primary() : theme.danger());
    }
};

// The privileged greeter stays hidden after Xauthority handoff. Start a fresh
// X client with the account's credentials and no inherited UI/profile state.
static int profile_choice(int argc, char **argv) {
    const bool regional = !strcmp(argv[1], "--session-region");
    if ((argc != 3 && argc != 4) || !getenv("XAUTHORITY") ||
        (regional ? load_session_settings() : load_system_session_settings())) return 1;
    int result_fd = -1;
    if (regional) {
        if (argc != 4) return 1;
        char *end;
        long fd = strtol(argv[3], &end, 10);
        if (*end || fd < 0 || end == argv[3] || fd > INT_MAX || fcntl(fd, F_SETFD, FD_CLOEXEC)) return 1;
        result_fd = static_cast<int>(fd);
    }
    LoginLanguage tr{regional ? !strcmp(argv[2], "pl") : argc == 4 ? !strcmp(argv[3], "pl") :
                     !strcmp(getenv("LANG"), "pl_PL.UTF-8")};
    const bool initial_polish = tr.polish;
    LoginText reason;
    const int failure = regional ? 0 : atoi(argv[2]);
    if (regional) reason = {"This session only", "Tylko na tę sesję"};
    else switch (failure) {
    case SETTINGS_BAD_PROFILE:
        reason = {"Invalid regional settings", "Błędne ustawienia regionalne"};
        break;
    case SETTINGS_BUSY: reason = {"Settings save in progress", "Trwa zapis ustawień"}; break;
    case SETTINGS_CONFLICT: reason = {"Conflicting profile changes", "Konflikt zmian profilu"}; break;
    case SETTINGS_INVALID: reason = {"Damaged settings journal", "Uszkodzony dziennik ustawień"}; break;
    case SETTINGS_OWNER: reason = {"Unsafe profile permissions", "Nieprawidłowe uprawnienia profilu"}; break;
    case SETTINGS_IO: reason = {"Profile I/O error", "Błąd odczytu lub zapisu profilu"}; break;
    default: return 1;
    }
    Application app(argc, argv, false);
    auto &backend = X11Backend::instance();
    if (!backend.display()) return 1;
    int choice = 0;
    SessionOverride selection;
    std::shared_ptr<SzpontUI::Window> window;
    std::shared_ptr<ProfileRepairWindow> repair;
    std::shared_ptr<ConflictReview> conflict;
    std::shared_ptr<DialogPanel> dialog;
    std::shared_ptr<RegionPanel> region;
    if (regional) {
        window = std::make_shared<SzpontUI::Window>(backend.screen_size(), tr(reason));
        region = std::make_shared<RegionPanel>(tr, selection);
        window->set_root_widget(region);
        app.set_interval(1000, [&] { region->update(); });
    } else if (failure == SETTINGS_BAD_PROFILE) {
        repair = std::make_shared<ProfileRepairWindow>(backend.screen_size(), tr(reason), tr, choice);
        window = repair;
    } else if (failure == SETTINGS_CONFLICT) {
        window = std::make_shared<SzpontUI::Window>(backend.screen_size(), tr(reason));
        conflict = std::make_shared<ConflictReview>(tr, choice);
        window->set_root_widget(conflict);
    } else {
        window = std::make_shared<SzpontUI::Window>(backend.screen_size(), tr(reason));
        dialog = std::make_shared<DialogPanel>();
        window->set_root_widget(dialog);
        dialog->on_dismissed.connect([&] { app.quit(); });
    }
    auto translate = [&] {
        window->set_title(tr(reason));
        if (repair) return repair->translate(tr);
        if (conflict) return conflict->translate(tr);
        translate_cancel(*dialog, tr);
        dialog->present(tr(reason), tr("Retry recovery or use system settings\nfor this session only, without saving changes.\nF5: Language",
                                      "Ponów odzyskiwanie lub użyj ustawień\nsystemowych tylko na czas tej sesji.\nF5: Język"),
                        tr("Retry", "Ponów"), [&] { choice = RetryProfile; },
                        tr("System only", "Systemowe"), [&] { choice = SystemProfile; });
    };
    if (dialog) translate();
    window->set_app_id("szpontlogin");
    window->set_override_redirect(true);
    window->set_position({0, 0});
    window->show();
    if (region) region->focus_start();
    auto *handle = static_cast<X11WindowData *>(window->backend_handle());
    if (!handle) return 1;
    XSetInputFocus(backend.display(), handle->x_win, RevertToPointerRoot, CurrentTime);
    XFlush(backend.display());
    constexpr int timeout_ms = 120000;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    backend.set_raw_event_filter([&](const void *native) {
        const auto &event = *static_cast<const XEvent *>(native);
        if (region) {
            if (region->done()) return true;
            if (std::chrono::steady_clock::now() >= deadline) {
                region->dismiss();
                return true;
            }
            if (event.xany.send_event && (event.type == KeyPress || event.type == KeyRelease ||
                event.type == ButtonPress || event.type == ButtonRelease)) return true;
            return event.type == KeyPress && region->shortcut(event.xkey);
        }
        if (conflict) {
            // X events are drained before timers, including queued clicks after quit().
            if (conflict->finished()) return true;
            if (std::chrono::steady_clock::now() >= deadline ||
                (event.type == KeyPress && event.xkey.keycode == XKeysymToKeycode(backend.display(), XK_Escape))) {
                conflict->dismiss();
                return true;
            }
            if (event.xany.send_event && (event.type == KeyPress || event.type == KeyRelease ||
                event.type == ButtonPress || event.type == ButtonRelease)) return true;
        }
        if (!language_key(event)) return false;
        tr.polish = !tr.polish;
        translate();
        return true;
    });
    app.set_timeout(timeout_ms, [&] { app.quit(); });
    app.exec();
    backend.set_raw_event_filter({});
    if (regional) {
        if (!selection) return 1;
        auto record = selection.argument();
        ssize_t n;
        do { n = write(result_fd, record.data(), record.size()); } while (n < 0 && errno == EINTR);
        return n == static_cast<ssize_t>(record.size()) ? 0 : 1;
    }
    // Carry the UI choice across recovery retries only, never into the profile.
    if ((choice == RetryProfile || choice == RepairedProfile) && tr.polish != initial_polish)
        return choice | ProfileLanguageChanged;
    return choice;
}

static int ask_profile(LoginLanguage language, const char *reason, const int *channel = nullptr) {
    pid_t pid = fork();
    if (!pid) {
        const char *locale = language.polish ? "pl" : "en";
        if (reason) execl("/usr/bin/szpontlogin", "szpontlogin", "--profile-choice", reason, locale, (char *)nullptr);
        else if (channel) {
            close(channel[0]);
            char fd[16];
            snprintf(fd, sizeof(fd), "%d", channel[1]);
            execl("/usr/bin/szpontlogin", "szpontlogin", "--session-region", locale, fd, (char *)nullptr);
        }
        _exit(1);
    }
    if (channel) close(channel[1]);
    if (pid < 0) return -1;
    int status;
    while (waitpid(pid, &status, 0) < 0) if (errno != EINTR) return -1;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -1;
}

static SessionOverride choose_region(LoginLanguage language) {
    int channel[2];
    if (pipe(channel)) return {};
    // One record (prefix, language, layout and catalog name) fits in PIPE_BUF.
    // Require both successful exit and an exact, NUL-free message through EOF.
    char record[128];
    size_t used = 0;
    if (ask_profile(language, nullptr, channel) == 0) {
        while (used < sizeof(record)) {
            ssize_t n = read(channel[0], record + used, sizeof(record) - used);
            if (n < 0 && errno == EINTR) continue;
            if (n < 0) used = 0;
            if (n <= 0) break;
            used += n;
        }
    }
    close(channel[0]);
    if (!used || used == sizeof(record) || memchr(record, 0, used)) return {};
    record[used] = 0;
    return SessionOverride::parse(record);
}

static int recover_profile(const std::string &home, session_update_t &activated, LoginLanguage &language) {
    for (;;) {
        int result = settings_login_capture(home.c_str(), SETTINGS_GRAPHICAL, &activated);
        if (result <= 0) return result;
        char reason[16];
        snprintf(reason, sizeof(reason), "%d", result);
        int choice = ask_profile(language, reason);
        if (choice < 0) return -1;
        if (choice == SystemProfile) return settings_system_session();
        if (choice & ProfileLanguageChanged) {
            language.polish = !language.polish;
            choice &= ~ProfileLanguageChanged;
        }
        // Replay the published decisions under a fresh lock before activating the account.
        if ((result == SETTINGS_BAD_PROFILE || result == SETTINGS_CONFLICT) && choice == RepairedProfile) continue;
        if (choice != RetryProfile) return -1;
    }
}

class LoginView final : public Widget {
    enum class Phase { Idle, Authenticating, Preparing, Executing, Desktop, Installer, Rejected, Failed, Interrupted };
    // Each byte is a complete record. Only Preparing authorizes cookie handoff;
    // only Executing followed by CLOEXEC EOF can denote a running desktop.
    enum class Reply : unsigned char { Rejected, Failed, Preparing, Executing, ExecutingDesktop, ExecFailed };

public:
    LoginView(SzpontUI::Window &window, LoginConfig config, LoginLanguage language, const char *system_layout)
        : Widget("Login"), window_(window), config_(std::move(config)), system_language_(language), tr(language),
          system_layout_(system_layout) {
        for (auto &item : std::vector<std::shared_ptr<Widget>>{
                 language_, theme_, power_, installer_, accounts_, password_, layout_, system_only_, safe_display_, skip_autostart_,
                 sign_in_, region_, restart_, power_off_, leave_, console_, dialog_}) {
            add_child(item);
        }

        const auto &command = config_.session_command;
        size_t start = command.find_first_not_of(" \t");
        while (start != std::string::npos) {
            size_t end = command.find_first_of(" \t", start);
            session_args_.push_back(command.substr(start, end - start));
            if (end == std::string::npos) break;
            start = command.find_first_not_of(" \t", end);
        }
        if (session_args_.empty()) session_args_.push_back("/usr/bin/szpontdesktop");
        system_only_->on_toggled.connect([this](bool checked) {
            if (checked) safe_display_->set_checked(false);
        });
        safe_display_->on_toggled.connect([this](bool checked) {
            if (checked) system_only_->set_checked(false);
        });
        password_->set_password(true);
        language_->on_click.connect([this] { switch_language(); });
        layout_->on_click.connect([this] { switch_layout(); });
        sign_in_->set_style(ButtonStyle::Primary);
        power_->set_symbol(Symbol::Power);
        accounts_->set_visible(false);
        restart_->set_visible(false);
        power_off_->set_visible(false);
        leave_->set_visible(false);
        console_->set_visible(false);
        // The live boot payload is deliberately omitted from installed roots.
        installer_->set_visible(geteuid() == 0 && getenv("SZPONT_LIVE") && access("/szpontinstall/inventory", R_OK) == 0 &&
                                access("/usr/bin/szpontinstall-gui", X_OK) == 0);
        installer_->set_style(ButtonStyle::Primary);
        installer_->on_click.connect([this] { install(); });

        accounts_->on_selected.connect([this](int index) { choose_user(index); });
        accounts_->on_activated.connect([this](int index) { choose_user(index); password_->set_focus(); });
        password_->on_return_pressed.connect([this](const std::string &) { sign_in(); });
        sign_in_->on_click.connect([this]() { sign_in(); });
        region_->on_click.connect([this] { sign_in(true); });
        theme_->on_click.connect([this]() {
            auto &theme = ThemeManager::instance();
            theme.select(theme.is_dark() ? "light" : "dark", 100, true);
            update_theme_button();
        });
        power_->on_click.connect([this]() {
            bool open = !restart_->is_visible();
            if (!open) {
                restart_->update();
                power_off_->update();
            }
            restart_->set_visible(open);
            power_off_->set_visible(open);
            leave_->set_visible(open);
            if (open) restart_->set_focus();
            else power_->set_focus();
        });
        restart_->on_click.connect([this]() { confirm_power(false); });
        power_off_->on_click.connect([this]() { confirm_power(true); });
        auto console = [this]() {
            if (busy()) return;
            console_requested_ = true;
            Application::instance()->quit();
        };
        console_->on_click.connect(console);
        leave_->on_click.connect(console);
        dialog_->on_dismissed.connect([this]() { power_->set_focus(); });
        load_accounts();
        reset_greeter();
    }

    void arrange(Rect bounds) override {
        Widget::arrange(bounds);
        const int gutter = std::clamp(width() / 22, 18, 68);
        const bool wide = width() >= 980 && height() >= 500;
        const int card_width = std::min(width() - gutter * 2, 418);
        const int extra = safe_display_->is_visible() ? 52 : 0;
        const int card_height = std::min(height() - 150, 457 + extra);
        int card_x = wide ? std::min(width() - card_width - gutter, width() * 7 / 10 - card_width / 2)
                          : (width() - card_width) / 2;
        int card_y = wide ? (height() - card_height) / 2 : (height() - card_height) / 2 + 25;
        card_ = {card_x, std::max(68, card_y), card_width, card_height};
        int inner_x = card_.x + 24;
        int inner_width = card_.width - 48;
        int input_height = ThemeManager::instance().control_height() + 4;
        const int form_y = card_.bottom() - input_height * 2 - 94 - extra;
        const int list_y = card_.y + (card_height < 390 + extra ? 82 : 136);
        accounts_->set_bounds({inner_x, list_y, inner_width, form_y - list_y - 9});
        password_->set_bounds({inner_x, form_y, inner_width - 92, input_height});
        layout_->set_bounds({inner_x + inner_width - 84, form_y, 84, input_height});
        system_only_->set_bounds({inner_x, form_y + input_height + 10, inner_width, 24});
        safe_display_->set_bounds({inner_x, form_y + input_height + 36, inner_width, 24});
        skip_autostart_->set_bounds({inner_x, form_y + input_height + 62, inner_width, 24});
        int button_y = form_y + input_height + 44 + extra;
        int region_width = std::min(160, inner_width / 2);
        sign_in_->set_bounds({inner_x, button_y, inner_width - region_width - 8, input_height});
        region_->set_bounds({inner_x + inner_width - region_width, button_y, region_width, input_height});
        console_->set_bounds({inner_x, form_y + input_height + 10, inner_width, input_height});
        language_->set_bounds({width() - gutter - 150, 16, 150, 35});
        theme_->set_bounds({gutter, height() - 55, 140, 35});
        installer_->set_bounds({width() / 2 - 100, height() - 55, 200, 35});
        power_->set_bounds({width() - gutter - 140, height() - 55, 140, 35});
        restart_->set_bounds({power_->bounds().x, height() - 178, 140, 35});
        power_off_->set_bounds({power_->bounds().x, height() - 137, 140, 35});
        leave_->set_bounds({power_->bounds().x, height() - 96, 140, 35});
        int clock_left = std::max(gutter, std::min(width() / 6, card_.x - gutter - 360));
        clock_rect_ = wide ? Rect{clock_left, height() / 2 - 82, card_.x - clock_left - gutter, 145}
                           : Rect{0, card_.y - 75, width(), 68};
        dialog_->arrange({0, 0, width(), height()});

        auto path = default_wallpaper();
        if (path != wallpaper_path_ || !wallpaper_ || wallpaper_->width() != width() ||
            wallpaper_->height() != height()) {
            wallpaper_ = load_artwork(path, {width(), height()}, true);
            wallpaper_path_ = path;
        }
    }

    void tick() {
        if (busy()) poll_session();
        if (phase_ == Phase::Installer || phase_ == Phase::Desktop) return;
        auto now = time(nullptr);
        if (now != last_scan_) {
            last_scan_ = now;
            refresh_layout();
            struct stat st;
            if (!busy() && !lstat("/etc/shadow", &st) && (st.st_ino != shadow_inode_ || users_.empty())) {
                bool empty = users_.empty();
                load_accounts();
                if (empty && !users_.empty() && !dialog_->is_visible() && !restart_->is_visible()) password_->set_focus();
                update(card_);
            }
        }
        update_clock(now);
        XkbStateRec state{};
        auto *display = X11Backend::instance().display();
        bool caps = XkbGetState(display, XkbUseCoreKbd, &state) == Success && (state.locked_mods & LockMask);
        if (caps != caps_) {
            caps_ = caps;
            update(status_rect());
        }
    }

    void update_clock(time_t now) {
        SessionClock clock(now);
        if (clock.time != time_ || clock.date != date_) {
            time_ = clock.time;
            date_ = clock.date;
            short_date_ = clock.short_date;
            update(clock_rect_.expanded_by(Insets{8}));
        }
    }

    void focus_login() {
        auto &backend = X11Backend::instance();
        auto *handle = static_cast<X11WindowData *>(window_.backend_handle());
        if (!handle) return;
        XSetInputFocus(backend.display(), handle->x_win, RevertToPointerRoot, CurrentTime);
        XFlush(backend.display());
        if (users_.empty()) console_->set_focus();
        else password_->set_focus();
    }

    bool console_requested() const { return console_requested_; }
    void regional_login() { sign_in(true); }
    bool busy() const { return phase_ != Phase::Idle; }

    void resume_power(int request) {
        if (session_power_request(request)) confirm_power(request == SESSION_CONFIRM_POWER_OFF);
    }

    void switch_layout() {
        if (busy() || dialog_->is_visible()) return;
        if (restart_->is_visible()) power_->on_click();
        refresh_layout();
        apply_layout(active_layout_.empty() ? system_layout_ : active_layout_ == "pl" ? "us" : "pl");
        focus_login();
    }

    void switch_language() {
        if (phase_ != Phase::Idle && phase_ != Phase::Authenticating) return;
        translate({!tr.polish});
    }

    void reset_session_options() {
        system_only_->set_checked(false);
        safe_display_->set_checked(false);
        skip_autostart_->set_checked(false);
    }

    void install() {
        if (!installer_->is_visible() || busy() || dialog_->is_visible() || restart_->is_visible()) return;
        reset_session_options();
        password_->clear();
        session_ = fork();
        if (!session_) {
            close(ConnectionNumber(X11Backend::instance().display()));
            if (setsid() >= 0 && !prctl(PR_SZPONT_LOGIN, 0UL, 0UL, 0UL, 0UL))
                execl("/usr/bin/szpontinstall-gui", "szpontinstall-gui", "--fullscreen",
                                     ThemeManager::instance().is_dark() ? "dark" : "light", (char *)nullptr);
            _exit(125);
        }
        if (session_ < 0) return set_status({"Cannot start the installer.", "Nie można uruchomić instalatora."}, true);
        phase_ = Phase::Installer;
        window_.hide();
    }

    void handle_escape() {
        if (busy()) {
            if (phase_ == Phase::Authenticating && !cancelled_) {
                cancelled_ = true;
                kill(session_, SIGKILL);
            }
            return;
        }
        if (dialog_->is_visible()) { dialog_->dismiss(); return; }
        if (restart_->is_visible()) { power_->on_click(); return; }
        reset_session_options();
        password_->clear();
        if (!users_.empty()) password_->set_focus();
    }

protected:
    void on_paint(Painter &painter) override {
        const auto &theme = current_theme();
        painter.fill_rect({0, 0, width(), height()}, theme.background());
        if (wallpaper_) painter.draw_bitmap({0, 0}, *wallpaper_);

        int gutter = theme_->pos().x;
        const bool wide = width() >= 980 && height() >= 500;
        const auto alignment = wide ? TextAlignment::Left : TextAlignment::Center;
        auto foreground = ThemeManager::instance().is_dark() ? Color(248, 248, 255) : Color(26, 28, 48);
        int time_height = wide ? 98 : 43;
        int size = wide ? 78 : 36;
        auto font = theme.title_font().with_size(size);
        int measured = painter.measure_text(time_, font).width;
        if (measured > clock_rect_.width)
            font = font.with_size(std::max(12, size * (clock_rect_.width - 4) / measured));
        auto date_font = theme.default_font().with_size(wide ? 18 : 13);
        int date_width = painter.measure_text(date_, date_font).width;
        const auto &label = date_width <= clock_rect_.width ? date_ : short_date_;
        if (clock_rect_.y >= 52 || (width() - std::max(measured, date_width)) / 2 > gutter + 140) {
            painter.draw_bitmap({gutter, 20}, app_icon("szpont", "szpont", 28));
            painter.fill_rounded_rect({gutter + 34, 20, 98, 28}, 8, theme.surface());
            painter.draw_text({gutter + 44, 20, 86, 28}, "SzpontOS", theme.default_font(), theme.text_primary());
        }
        painter.push_clip(clock_rect_);
        painter.draw_text({clock_rect_.x, clock_rect_.y, clock_rect_.width, time_height}, time_,
                          font, foreground, alignment);
        painter.draw_text({clock_rect_.x, clock_rect_.y + time_height, clock_rect_.width, 25},
                          label, date_font, foreground, alignment);
        painter.pop_clip();

        painter.draw_shadow(card_, 16, Color(0, 0, 0, 60));
        painter.fill_rounded_rect(card_, theme.corner_radius_card(), theme.surface());
        painter.draw_rounded_rect(card_, theme.corner_radius_card(), theme.surface_border());
        Rect avatar{card_.x + 24, card_.y + 21, 48, 48};
        painter.fill_rounded_rect(avatar, 15, theme.surface_active());
        std::string monogram = users_.empty() ? "S" : users_[selected_].monogram;
        painter.draw_text(avatar, monogram, theme.title_font(), theme.accent(), TextAlignment::Center);
        painter.draw_text({avatar.right() + 12, avatar.y, card_.right() - avatar.right() - 34, 27},
                          config_.title == "Welcome to SzpontOS" ? tr("Welcome to SzpontOS", "Witaj w SzpontOS") : config_.title,
                          theme.title_font(), theme.text_primary());
        painter.draw_text({avatar.right() + 12, avatar.y + 26, card_.right() - avatar.right() - 34, 22},
                          config_.session_name, theme.caption_font(), theme.text_secondary());
        if (!users_.empty() && (users_.size() == 1 || card_.height >= (safe_display_->is_visible() ? 442 : 390))) {
            painter.draw_text({card_.x + 24, card_.y + 83, card_.width - 48, 30},
                              users_[selected_].display_name, theme.title_font(), theme.text_primary());
            painter.draw_text({card_.x + 24, card_.y + 113, card_.width - 48, 20},
                              users_.size() > 1 ? tr("Choose an account", "Wybierz konto") : users_[selected_].username,
                              theme.caption_font(), theme.text_secondary());
        } else if (users_.empty()) {
            painter.draw_text({card_.x + 24, card_.y + 93, card_.width - 48, 28},
                              tr("No accounts are available", "Brak dostępnych kont"), theme.title_font(), theme.text_primary());
        }

        const auto status = !*tr(status_) && caps_ ? tr("Caps Lock is on", "Caps Lock jest włączony") : tr(status_);
        painter.draw_text(status_rect(), status, theme.caption_font(),
                          error_ ? theme.danger() : theme.text_secondary());
    }

private:
    void translate(LoginLanguage language) {
        tr = language;
        // Local clock formatting only. LANG, TZ and XKB_DEFAULT_LAYOUT stay system-owned.
        setlocale(LC_TIME, tr.polish == system_language_.polish ? "" : tr.polish ? "pl_PL.UTF-8" : "en_US.UTF-8");
        update_clock(time(nullptr));
        window_.set_title(tr("SzpontOS Sign In", "Logowanie do SzpontOS"));
        language_->set_text(tr("Language: EN (F5)", "Język: PL (F5)"));
        password_->set_placeholder(tr("Password", "Hasło"));
        power_->set_text(tr("Power", "Zasilanie"));
        installer_->set_text(tr("Install SzpontOS (F8)", "Zainstaluj SzpontOS (F8)"));
        system_only_->set_text(tr("Use system settings for this session only", "Ustawienia systemowe tylko na tę sesję"));
        safe_display_->set_text(tr("Skip saved display modes this session", "Pomiń zapisane tryby ekranów w tej sesji"));
        skip_autostart_->set_text(tr("Skip startup apps this session", "Pomiń autostart w tej sesji"));
        sign_in_->set_text(tr("Sign in", "Zaloguj się"));
        region_->set_text(tr("Region… (F7)", "Wybierz region… (F7)"));
        restart_->set_text(tr("Restart", "Uruchom ponownie"));
        power_off_->set_text(tr("Power off", "Wyłącz"));
        leave_->set_text(tr("Text console", "Konsola tekstowa"));
        console_->set_text(tr("Return to console", "Wróć do konsoli"));
        update_theme_button();
        translate_cancel(*dialog_, tr);
        if (dialog_->is_visible()) present_power(confirm_off_);
        update();
    }

    void update_theme_button() {
        bool dark = ThemeManager::instance().is_dark();
        theme_->set_text(dark ? tr("Light theme", "Jasny motyw") : tr("Dark theme", "Ciemny motyw"));
        theme_->set_symbol(dark ? Symbol::Sun : Symbol::Moon);
    }

    bool refresh_layout() {
        auto actual = X11Backend::instance().keyboard_layout();
        if (actual == active_layout_ && !layout_->text().empty()) return false;
        password_->clear();
        active_layout_ = std::move(actual);
        layout_->set_text(active_layout_ == "pl" ? "PL (F6)" : active_layout_ == "us" ? "US (F6)" : "? (F6)");
        return true;
    }

    void apply_layout(const std::string &requested) {
        // Only change the running X server. The session profile belongs to the authenticated user.
        password_->clear();
        bool applied = X11Backend::instance().set_keyboard_layout(requested);
        refresh_layout();
        if (!applied || active_layout_ != requested)
            set_status({"Cannot switch keyboard layout.", "Nie można zmienić układu klawiatury."}, true);
        else set_status({});
    }

    void reset_greeter() {
        password_->clear();
        reset_session_options();
        set_status({});
        translate(system_language_);
        refresh_layout();
        if (active_layout_ != system_layout_) apply_layout(system_layout_);
    }

    Rect status_rect() const { return {card_.x + 24, card_.bottom() - 42, card_.width - 48, 24}; }

    void set_status(LoginText text, bool error = false) {
        status_ = text;
        error_ = error;
        update(status_rect());
    }

    void load_accounts() {
        // A concurrent account transaction must not stall the greeter, even
        // between attempts. Retain the current snapshot and retry next tick.
        int lock = account_lock(LOCK_SH | LOCK_NB);
        if (lock < 0) {
            shadow_inode_ = 0;
            if (!users_.empty()) return;
        }
        const bool had_user = !users_.empty();
        const uid_t previous_uid = had_user ? users_[selected_].uid : 0;
        std::string previous = had_user ? users_[selected_].username : config_.default_user;
        struct stat st;
        shadow_inode_ = lock >= 0 && !lstat("/etc/shadow", &st) ? st.st_ino : 0;
        password_->clear();
        if (lock >= 0) {
            users_ = discover_users(config_);
            close(lock);
        }
        std::vector<ListEntry> list;
        selected_ = 0;
        for (size_t i = 0; i < users_.size(); ++i) {
            const auto &user = users_[i];
            list.push_back({user.display_name, user.uid == 0 ? "Administrator" : user.username, {}});
            if (user.username == previous) selected_ = i;
        }
        accounts_->set_entries(std::move(list));
        accounts_->set_selected(static_cast<int>(selected_));
        accounts_->set_visible(users_.size() > 1);
        reset_session_options();
        system_only_->set_visible(!users_.empty());
        safe_display_->set_visible(!users_.empty() && desktop_native_client(session_args_.front().c_str()));
        skip_autostart_->set_visible(safe_display_->is_visible());
        password_->set_visible(!users_.empty());
        sign_in_->set_visible(!users_.empty());
        region_->set_visible(!users_.empty());
        console_->set_visible(users_.empty());
        if (had_user && (users_.empty() || users_[selected_].username != previous || users_[selected_].uid != previous_uid))
            reset_greeter();
    }

    void choose_user(int index) {
        if (busy() || index < 0 || static_cast<size_t>(index) >= users_.size() || selected_ == static_cast<size_t>(index))
            return;
        selected_ = static_cast<size_t>(index);
        reset_greeter();
    }

    void confirm_power(bool off) {
        if (busy() || dialog_->is_visible()) return;
        if (restart_->is_visible()) power_->on_click();
        confirm_off_ = off;
        present_power(off);
    }

    void present_power(bool off) {
        dialog_->present(off ? tr("Turn off SzpontOS?", "Wyłączyć SzpontOS?")
                             : tr("Restart SzpontOS?", "Uruchomić SzpontOS ponownie?"),
                         off ? tr("The computer will shut down.", "Komputer zostanie wyłączony.")
                             : tr("The computer will restart.", "Komputer uruchomi się ponownie."),
                         off ? power_off_->text() : restart_->text(), [this, off]() {
            if (kill(1, off ? SIGUSR2 : SIGINT) != 0)
                set_status({"This power action could not be completed.", "Nie udało się wykonać tej operacji."}, true);
        });
    }

    enum class SessionMode { Personal, System, SafeDisplay };

    void sign_in(bool regional = false) {
        if (busy() || users_.empty() || console_requested_ || dialog_->is_visible() || restart_->is_visible()) return;
        // A server-side map change can race the periodic indicator refresh.
        if (refresh_layout()) {
            set_status({"Layout changed. Re-enter your password.", "Układ zmieniony. Wpisz hasło ponownie."}, true);
            password_->set_focus();
            return;
        }
        // Consume the choice for this attempt, including pipe/fork failures.
        const auto mode = system_only_->is_checked() ? SessionMode::System :
                          safe_display_->is_checked() ? SessionMode::SafeDisplay : SessionMode::Personal;
        const bool skip_autostart = skip_autostart_->is_checked();
        reset_session_options();
        int reply[2];
        if (pipe2(reply, O_CLOEXEC | O_NONBLOCK) != 0) return restore_form(Phase::Failed);
        const int connection = ConnectionNumber(X11Backend::instance().display());
        session_ = fork();
        if (session_ == 0) {
            close(reply[0]);
            close(connection);
            start_session(reply[1], mode, skip_autostart, regional);
        }
        close(reply[1]);
        if (session_ < 0) {
            close(reply[0]);
            return restore_form(Phase::Failed);
        }
        reply_ = reply[0];
        phase_ = Phase::Authenticating;
        cancelled_ = false;
        password_->clear();
        sign_in_->set_enabled(false);
        region_->set_enabled(false);
        set_status({"Signing in… (Esc to cancel)", "Logowanie… (Esc, aby anulować)"});
    }

    static void send_reply(int fd, Reply message) {
        ssize_t n;
        do { n = write(fd, &message, sizeof(message)); } while (n < 0 && errno == EINTR);
        if (n != sizeof(message)) _exit(125);
    }

    [[noreturn]] void start_session(int reply, SessionMode mode, bool skip_autostart, bool regional) {
        auto fail = [reply](Reply reason) {
            send_reply(reply, reason);
            _exit(125);
        };
        const auto &selected = users_[selected_];
        session_parent_t runtime;
        int lock;
        do { lock = account_lock(LOCK_SH); } while (lock < 0 && errno == EINTR);
        if (lock < 0) fail(Reply::Failed);
        struct passwd *account = nullptr;
        // Use the fork snapshot directly. Do not dispatch widget events after
        // closing X; erase the inherited buffer before dropping privileges.
        const auto &password = password_->text();
        bool valid = authenticate_user(selected.username, password, &account);
        volatile char *secret = const_cast<char *>(password.data());
        for (size_t i = 0; i < password.size(); ++i) secret[i] = 0;
        if (!valid) fail(Reply::Rejected);
        if (!account || account->pw_uid != selected.uid || account->pw_gid != selected.gid ||
            (account->pw_uid == 0 ? !config_.allow_root : account->pw_uid < config_.min_uid) ||
            session_parent(&runtime)) fail(Reply::Failed);
        send_reply(reply, Reply::Preparing);
        int prepared = prepare_login_environment(account, &runtime, true, installer_->is_visible());
        close(lock);
        if (prepared) fail(Reply::Failed);
        // Pin the authenticated HOME across retries. Only profile reads repeat;
        // an explicit temporary login skips even the first journal inspection.
        const char *home = getenv("HOME");
        session_update_t activated{};
        if (!home || *home != '/' || (mode == SessionMode::System ? settings_system_session() : recover_profile(home, activated, tr)))
            fail(Reply::Failed);
        const bool desktop = desktop_native_client(session_args_.front().c_str());
        if (regional) {
            const auto selection = choose_region(tr);
            if (!selection) fail(Reply::Failed);
            const auto saved = session_settings(1);
            const auto effective = selection.effective(saved);
            if (session_difference(&saved, &effective)) {
                // Never checkpoint a saved profile that the desktop did not use.
                activated = {};
                if (desktop) session_args_.push_back(selection.argument());
                else if (!selection.export_fixed() || activate_session_settings(&effective)) fail(Reply::Failed);
            }
        }
        if (desktop && mode == SessionMode::SafeDisplay) session_args_.push_back("--safe-display");
        if (desktop && skip_autostart) session_args_.push_back("--skip-autostart");
        std::vector<char *> argv;
        for (auto &argument : session_args_) argv.push_back(argument.data());
        argv.push_back(nullptr);
        // Only the native session implements the desktop result protocol.
        send_reply(reply, desktop ? Reply::ExecutingDesktop : Reply::Executing);
        auto watch = profile_watch_client(&activated, reply, desktop);
        execvp(argv.front(), argv.data());
        if (session_args_.front() == "/usr/bin/szpontdesktop") {
            argv[0] = const_cast<char *>("/bin/szpontdesktop");
            execvp(argv.front(), argv.data());
        }
        profile_exec_failed(watch);
        fail(Reply::ExecFailed);
        __builtin_unreachable();
    }

    void restore_form(Phase reason) {
        phase_ = Phase::Idle;
        reset_session_options();
        sign_in_->set_enabled(true);
        region_->set_enabled(true);
        password_->clear();
        if (reason == Phase::Failed) {
            load_accounts();
            update(card_);
        }
        set_status(reason == Phase::Rejected ? LoginText{"Sign-in failed. Check your password.", "Logowanie nie powiodło się. Sprawdź hasło."} :
                   reason == Phase::Interrupted ? LoginText{"Sign-in interrupted.", "Logowanie przerwane."} :
                   LoginText{"The session could not be started.", "Nie można uruchomić sesji."}, true);
        focus_login();
    }

    bool accept_reply(Reply message) {
        switch (message) {
        case Reply::Preparing:
            if (phase_ != Phase::Authenticating) return false;
            phase_ = Phase::Preparing;
            rotate_ = true;
            window_.hide();
            return true;
        case Reply::Executing:
        case Reply::ExecutingDesktop:
            if (phase_ != Phase::Preparing) return false;
            native_desktop_ = message == Reply::ExecutingDesktop;
            phase_ = Phase::Executing;
            return true;
        case Reply::Rejected:
            if (phase_ != Phase::Authenticating) return false;
            phase_ = Phase::Rejected;
            return true;
        case Reply::Failed:
            if (phase_ != Phase::Authenticating && phase_ != Phase::Preparing) return false;
            phase_ = Phase::Failed;
            return true;
        case Reply::ExecFailed:
            if (phase_ != Phase::Executing) return false;
            fprintf(stderr, "[szpontlogin] Cannot execute session command.\n");
            phase_ = Phase::Failed;
            return true;
        }
        return false;
    }

    void drain_replies(bool reaped) {
        for (;;) {
            Reply message;
            ssize_t n = read(reply_, &message, sizeof(message));
            if (n > 0 && accept_reply(message)) continue;
            if (n < 0 && errno == EINTR) continue;
            if (n < 0 && errno == EAGAIN && !reaped) return;
            if (!n) {
                if (phase_ == Phase::Executing) phase_ = Phase::Desktop;
                else if (phase_ == Phase::Authenticating || phase_ == Phase::Preparing) phase_ = Phase::Interrupted;
                break;
            }
            // A lost record may have announced the Xauthority handoff.
            rotate_ = true;
            phase_ = Phase::Interrupted;
            if (!reaped) kill(session_, SIGKILL);
            break;
        }
        close(reply_);
        reply_ = -1;
    }

    void poll_session() {
        int status = 0;
        auto result = waitpid(session_, &status, WNOHANG);
        if (result < 0 && errno == EINTR) return;
        if (result < 0) _exit(1);
        // Reap first so even a child that exited between ticks has its final
        // records consumed. Never recycle the PID/pipe while cancellation races.
        if (reply_ >= 0) drain_replies(result == session_);
        if (!result) return;
        while (revoke_session(session_)) if (errno != EINTR) _exit(1);
        session_ = -1;
        if (phase_ != Phase::Installer) {
            if (cancelled_ || !WIFEXITED(status)) phase_ = Phase::Interrupted;
            if (!rotate_) return restore_form(phase_);
            // Never present another login or a privileged installer on a
            // display whose cookie may have been published, even on exec failure.
            if (phase_ == Phase::Desktop && native_desktop_) {
                int code = WEXITSTATUS(status);
                if (session_power_request(code)) _exit(code);
                if (code == INSTALL_SESSION_START && installer_->is_visible()) _exit(code);
            }
            _exit(SESSION_ROTATE);
        }

        load_accounts();
        reset_greeter();
        const bool power_off = WIFEXITED(status) && WEXITSTATUS(status) == INSTALL_SESSION_POWER_OFF;
        const bool failed = !power_off && (!WIFEXITED(status) || WEXITSTATUS(status) != 0);
        const bool closed = WIFEXITED(status) && WEXITSTATUS(status) == 1;
        set_status(power_off ? LoginText{"Installation verified. Shutting down...", "Instalacja sprawdzona. Wyłączanie..."} :
                   !failed ? LoginText{"Installation verified. Power off and remove the ISO.", "Instalacja sprawdzona. Wyłącz komputer i wyjmij ISO."} :
                   closed ? LoginText{"Installer closed without a verified installation.", "Zamknięto instalator bez weryfikacji instalacji."} :
                            LoginText{"Installer failed.", "Błąd instalatora."}, failed);
        phase_ = Phase::Idle;
        window_.show();
        focus_login();
        puts("[szpontlogin] Returned to sign-in.");
        fflush(stdout);
        if (power_off && kill(1, SIGUSR2) != 0)
            set_status({"Power off failed. Use the Power menu.", "Nie udało się wyłączyć. Użyj menu Zasilanie."}, true);
    }

    SzpontUI::Window &window_;
    LoginConfig config_;
    std::vector<std::string> session_args_;
    const LoginLanguage system_language_;
    LoginLanguage tr;
    const std::string system_layout_;
    std::string active_layout_;
    std::shared_ptr<Button> language_{std::make_shared<Button>()};
    std::shared_ptr<Button> layout_{std::make_shared<Button>()};
    std::shared_ptr<Button> theme_{std::make_shared<Button>()};
    std::shared_ptr<Button> power_{std::make_shared<Button>()};
    std::shared_ptr<Button> installer_{std::make_shared<Button>()};
    bool console_requested_{false};
    std::shared_ptr<ListBox> accounts_{std::make_shared<ListBox>()};
    std::shared_ptr<TextBox> password_{std::make_shared<TextBox>()};
    std::shared_ptr<CheckBox> system_only_{std::make_shared<CheckBox>()};
    std::shared_ptr<CheckBox> safe_display_{std::make_shared<CheckBox>()};
    std::shared_ptr<CheckBox> skip_autostart_{std::make_shared<CheckBox>()};
    std::shared_ptr<Button> sign_in_{std::make_shared<Button>()};
    std::shared_ptr<Button> region_{std::make_shared<Button>()};
    std::shared_ptr<Button> restart_{std::make_shared<Button>()};
    std::shared_ptr<Button> power_off_{std::make_shared<Button>()};
    std::shared_ptr<Button> leave_{std::make_shared<Button>()};
    std::shared_ptr<Button> console_{std::make_shared<Button>()};
    bool confirm_off_{false};
    std::shared_ptr<DialogPanel> dialog_{std::make_shared<DialogPanel>()};
    std::vector<UserInfo> users_;
    size_t selected_{0};
    time_t last_scan_{0};
    ino_t shadow_inode_{0};
    Rect card_, clock_rect_;
    std::unique_ptr<BitmapSurface> wallpaper_;
    std::string wallpaper_path_, time_, date_, short_date_;
    LoginText status_;
    pid_t session_{-1};
    Phase phase_{Phase::Idle};
    int reply_{-1};
    bool cancelled_{false};
    bool rotate_{false};
    bool native_desktop_{false};
    bool caps_{false};
    bool error_{false};
};

class LoginWindow final : public SzpontUI::Window {
public:
    LoginWindow(Size size, LoginLanguage tr) : Window(size, tr("SzpontOS Sign In", "Logowanie do SzpontOS")) {}
    LoginView *view{nullptr};

protected:
    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_Escape && view) view->handle_escape();
    }
};

int main(int argc, char **argv) {
    if (argc > 1 && (!strcmp(argv[1], "--profile-choice") || !strcmp(argv[1], "--session-region")))
        return profile_choice(argc, argv);
    session_parent_t parent;
    auto system_region = session_settings(0);
    if (geteuid() || !getenv("XAUTHORITY") || session_parent(&parent) ||
        export_session_settings(&system_region) || load_session_settings()) return 1;
    const char *resume = getenv(SESSION_RESUME);
    bool install = resume && !strcmp(resume, "install");
    int power = resume && !strcmp(resume, "restart") ? SESSION_CONFIRM_RESTART :
                resume && !strcmp(resume, "poweroff") ? SESSION_CONFIRM_POWER_OFF : 0;
    bool returning = power || (resume && !strcmp(resume, "login"));
    unsetenv(SESSION_RESUME);
    Application app(argc, argv, false);
    auto &backend = X11Backend::instance();
    if (!backend.display()) return 1;
    const LoginLanguage language{!strcmp(system_region.lang, "LANG=pl_PL.UTF-8")};
    auto window = std::make_shared<LoginWindow>(backend.screen_size(), language);
    window->set_app_id("szpontlogin");
    window->set_override_redirect(true);
    window->set_position({0, 0});
    auto config = LoginConfig::load("/etc/szpontlogin.conf");
    if (!getenv("SZPONT_LIVE")) {
        config.allow_root = false;
        if (config.min_uid < 1000) config.min_uid = 1000;
        config.default_user.clear();
    }
    auto view = std::make_shared<LoginView>(*window, config, language, session_layout(&system_region));
    window->view = view.get();
    window->set_root_widget(view);
    XSelectInput(backend.display(), backend.root_window(), StructureNotifyMask);
    backend.set_raw_event_filter([&](const void *native) {
        const auto &event = *static_cast<const XEvent *>(native);
        if (language_key(event)) {
            view->switch_language();
            return true;
        }
        if (view->busy() && (event.type == KeyPress || event.type == ButtonPress)) {
            if (event.type == KeyPress && !event.xkey.send_event &&
                event.xkey.keycode == XKeysymToKeycode(backend.display(), XK_Escape)) view->handle_escape();
            return true;
        }
        if (event.type == KeyPress && !event.xkey.send_event &&
            event.xkey.keycode == XKeysymToKeycode(backend.display(), XK_F6)) {
            view->switch_layout();
            return true;
        }
        if (event.type == KeyPress && !event.xkey.send_event &&
            event.xkey.keycode == XKeysymToKeycode(backend.display(), XK_F7)) {
            view->regional_login();
            return true;
        }
        if (event.type == KeyPress && !event.xkey.send_event &&
            event.xkey.keycode == XKeysymToKeycode(backend.display(), XK_F8)) {
            view->install();
            return true;
        }
        if (event.type == ConfigureNotify && event.xconfigure.window == backend.root_window()) {
            window->resize({event.xconfigure.width, event.xconfigure.height});
            return true;
        }
        return false;
    });
    view->tick();
    window->show();
    view->focus_login();
    app.set_interval(250, [&]() { view->tick(); });
    puts("[szpontlogin] Display Manager ready.");
    if (returning) puts("[szpontlogin] Returned to sign-in.");
    fflush(stdout);
    if (install) view->install();
    else if (power) view->resume_power(power);
    app.exec();
    backend.set_raw_event_filter({});
    return view->console_requested() ? SESSION_TEXT_CONSOLE : 1;
}
