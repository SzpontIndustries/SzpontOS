/*
 * SzpontOS — SzponTerm Modern Tabbed Terminal Emulator
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "TerminalTabs.hpp"
#include "TerminalLocale.hpp"
#include <SzpontSession/session_settings.h>
#include <SzpontUI/Theme/ProfileIO.hpp>
#include "../szpontdesktop/include/NanoCompletion.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <vector>

using namespace SzpontUI;

// Read the account snapshot without exporting LANG or changing any child PTY.
static bool refresh_language() {
    session_settings_t settings{};
    if (session_system_only()) settings = session_system_settings();
    else {
        ProfileIO::CommittedRead read;
        if (!read.begin()) return false;
        if (session_read_profile(getenv("HOME"), &settings)) {
            if (errno == EAGAIN || errno == EINTR) return false;
            settings = session_system_settings();
        }
        if (!read.stable()) return false;
    }
    bool next = !strcmp(settings.lang, "LANG=pl_PL.UTF-8");
    if (next == SzponTerm::polish) return false;
    SzponTerm::polish = next;
    return true;
}

// Backend focus events update the Window without changing its focused child.
class TerminalWindow final : public Window {
public:
    using Window::Window;

private:
    void sync_focus() {
        if (auto *tabs = dynamic_cast<SzponTerm::TerminalTabs *>(root_widget()))
            tabs->sync_attention();
        if (auto *terminal = dynamic_cast<SzpontTerminal::TerminalWidget *>(focused_widget()))
            terminal->sync_input_focus();
    }
    void on_focus_in(Event &) override { sync_focus(); }
    void on_focus_out(Event &) override { sync_focus(); }
};

SzponTerm::TerminalTabs *SzponTerm::Workspace::create(const std::string &title) {
    auto window = std::make_shared<TerminalWindow>(size, title.empty() ? "SzponTerm" : title);
    if (!window->backend_handle()) return nullptr;
    window->set_app_id("szponterm");
    auto terminal = std::make_shared<TerminalTabs>(*window, *this);
    window->set_file_drop_handler([terminal](const std::vector<std::string> &paths) {
        return terminal->paste_paths(paths);
    });
    window->set_close_guard([terminal] {
        terminal->close_window();
        return false;
    });
    windows.emplace(terminal.get(), window);
    window->set_root_widget(terminal);
    window->show();
    return terminal.get();
}

void SzponTerm::Workspace::retire(TerminalTabs *tabs, int status) {
    // Leave the current input/PTY callback before destroying its window.
    Application::instance()->set_timeout(0, [this, tabs, status] {
        auto it = windows.find(tabs);
        if (it == windows.end()) return;
        // Application::exec still services clipboard requests on shutdown.
        if (windows.size() == 1) return Application::instance()->quit(status);
        it->second->set_close_guard({});
        it->second->close();
        windows.erase(it);
    });
}

int main(int argc, char *argv[]) {
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);

    std::string disp_name;
    std::string custom_title;
    std::string session_set;
    std::string collection, base, old_base;
    bool positions = false, folders = false;
    std::vector<std::string> directories;
    std::vector<std::string> exec_cmd;
    const char *setting = getenv("SZPONTERM_RESTORE");
    bool restore = !setting || strcmp(setting, "0") != 0;
    bool explicit_restore = false;
    int completion = -1;

    for (int i = 1; i < argc; ++i) {
        std::string option = argv[i];
        auto equal = option.find('=');
        option.resize(equal == option.npos ? option.size() : equal);
        if (option == "--files0-from" || option == "--positions0-from" || option == "--folders0-from" ||
            option == "--base-directory" || option == "--old-base-directory") {
            auto &target = option == "--base-directory" ? base : option == "--old-base-directory" ? old_base : collection;
            const char *value = equal != option.npos ? argv[i] + equal + 1 :
                (i + 1 < argc && argv[i + 1][0] != '-' ? argv[++i] : nullptr);
            if (!target.empty() || !value || !*value) {
                std::fprintf(stderr, "szponterm: provide one nonempty collection and each base at most once\n");
                return 1;
            }
            target = value;
            if (&target == &collection) {
                positions = option == "--positions0-from";
                folders = option == "--folders0-from";
            }
        } else if (!strcmp(argv[i], "--nano-completion-fd")) {
            if (completion >= 0 || ++i == argc || (completion = NanoCompletion::receive_fd(argv[i])) < 0) return 1;
        } else if (strcmp(argv[i], "-display") == 0 && i + 1 < argc) {
            disp_name = argv[++i];
        } else if (strcmp(argv[i], "-title") == 0 && i + 1 < argc) {
            custom_title = argv[++i];
        } else if (strcmp(argv[i], "--working-directory") == 0 ||
                   strncmp(argv[i], "--working-directory=", sizeof("--working-directory=") - 1) == 0) {
            if (directories.size() == SzponTerm::max_tabs) {
                std::fprintf(stderr, "szponterm: at most %zu working directories allowed\n", SzponTerm::max_tabs);
                return 1;
            }
            const char *value = strchr(argv[i], '=');
            if (value) ++value;
            else if (i + 1 < argc && argv[i + 1][0] != '-') value = argv[++i];
            if (!value || !*value) {
                std::fprintf(stderr, "szponterm: --working-directory requires a path\n");
                return 1;
            }
            directories.emplace_back(value);
        } else if (strcmp(argv[i], "--session") == 0 || strcmp(argv[i], "--restore") == 0 ||
                   strcmp(argv[i], "--no-restore") == 0) {
            if (explicit_restore) {
                std::fprintf(stderr, "szponterm: specify only one of --session, --restore or --no-restore\n");
                return 1;
            }
            explicit_restore = true;
            restore = strcmp(argv[i], "--no-restore") != 0;
            if (strcmp(argv[i], "--session") == 0) {
                if (++i >= argc || !*argv[i] || argv[i][0] == '-') {
                    std::fprintf(stderr, "szponterm: --session requires a set name\n");
                    return 1;
                }
                session_set = argv[i];
            }
        } else if (strcmp(argv[i], "-e") == 0 || strcmp(argv[i], "--") == 0) {
            if (i + 1 == argc || !*argv[i + 1]) {
                std::fprintf(stderr, "szponterm: %s requires a program name\n", argv[i]);
                return 1;
            }
            for (int j = i + 1; j < argc; ++j) exec_cmd.emplace_back(argv[j]);
            break;
        } else {
            std::fprintf(stderr, "szponterm: unknown or incomplete option: %s\n", argv[i]);
            return 1;
        }
    }

    if ((!old_base.empty() && (!folders || base.empty())) || (!base.empty() && collection.empty()) || (!collection.empty() &&
        (!directories.empty() || !exec_cmd.empty() || completion >= 0 || (explicit_restore && restore)))) {
        std::fprintf(stderr, "Usage: szponterm [--base-directory DIR] (--files0-from FILE | --positions0-from FILE)\n"
                             "       szponterm --folders0-from FILE [--base-directory NEW [--old-base-directory OLD]]\n");
        return 1;
    }
    const bool isolated = !collection.empty() || !directories.empty() || !exec_cmd.empty();
    if (completion >= 0 && (!directories.empty() || exec_cmd.empty() || exec_cmd.front() != "/bin/nano")) return 1;
    if (isolated && explicit_restore && restore) {
        std::fprintf(stderr, "szponterm: --working-directory and -e cannot be used with --restore or --session\n");
        return 1;
    }
    if (!exec_cmd.empty() && directories.size() > 1) {
        std::fprintf(stderr, "szponterm: -e accepts at most one working directory\n");
        return 1;
    }

    if (disp_name.empty() && (!getenv("DISPLAY") || !*getenv("DISPLAY"))) disp_name = ":0";
    if (!disp_name.empty() && setenv("DISPLAY", disp_name.c_str(), 1)) {
        std::perror("szponterm: DISPLAY");
        return 1;
    }

    Application app(argc, argv);
    auto &backend = X11Backend::instance();
    if (!backend.display()) {
        std::fprintf(stderr, "szponterm: cannot open display %s\n", getenv("DISPLAY"));
        return 1;
    }

    Size screen = backend.screen_size();
    int init_w = std::min(ui_px(860), std::max(ui_px(420), screen.width - ui_px(80)));
    int init_h = std::min(ui_px(560), std::max(ui_px(280), screen.height - ui_px(120)));

    SzponTerm::Workspace workspace{};
    SzponTerm::polish = !strcmp(session_settings(1).lang, "LANG=pl_PL.UTF-8");
    refresh_language();
    workspace.size = {init_w, init_h};
    // Project shells can be saved as a named set. Automatic saving stays off.
    workspace.isolated = isolated && !folders;
    auto *terminal = workspace.create(custom_title);
    if (!terminal) return 1;
    if (folders) terminal->open_project(collection, old_base, base, custom_title);
    else if (!collection.empty()) terminal->open_documents(collection, positions, base, custom_title);
    else if (!directories.empty()) terminal->open_directories(directories, exec_cmd, custom_title);
    else if (workspace.isolated || !restore || (!custom_title.empty() && !explicit_restore))
        terminal->add_tab(exec_cmd, custom_title, completion);
    else terminal->restore_session(custom_title, session_set, true);

    auto &changes = ThemeManager::instance().configuration_changed;
    auto connection = changes.connect([&workspace](const std::string &) {
        if (refresh_language())
            for (auto &entry : workspace.windows) entry.first->language_changed();
    });
    int status = app.exec();
    changes.disconnect(connection);
    for (auto &entry : workspace.windows) entry.first->finish_session_write();
    return status;
}
