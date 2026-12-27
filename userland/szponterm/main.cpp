/*
 * SzpontOS — SzponTerm Modern Tabbed Terminal Emulator
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include "TerminalTabs.hpp"
#include <SzpontUI/SzpontUI.hpp>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <signal.h>
#include <string>
#include <vector>

using namespace SzpontUI;

// Backend focus events update the Window without changing its focused child.
class TerminalWindow final : public Window {
public:
    using Window::Window;

private:
    void sync_focus() {
        if (auto *terminal = dynamic_cast<SzpontTerminal::TerminalWidget *>(focused_widget()))
            terminal->sync_input_focus();
    }
    void on_focus_in(Event &) override { sync_focus(); }
    void on_focus_out(Event &) override { sync_focus(); }
};

int main(int argc, char *argv[]) {
    signal(SIGINT, SIG_IGN);
    signal(SIGQUIT, SIG_IGN);
    signal(SIGTSTP, SIG_IGN);
    signal(SIGCHLD, SIG_DFL);

    std::string disp_name;
    std::string custom_title;
    std::vector<std::string> exec_cmd;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "-display") == 0 && i + 1 < argc) {
            disp_name = argv[++i];
        } else if (strcmp(argv[i], "-title") == 0 && i + 1 < argc) {
            custom_title = argv[++i];
        } else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc) {
            for (int j = i + 1; j < argc; ++j) exec_cmd.emplace_back(argv[j]);
            break;
        }
    }

    if (!disp_name.empty()) {
        setenv("DISPLAY", disp_name.c_str(), 1);
    } else if (!getenv("DISPLAY") || !*getenv("DISPLAY")) {
        setenv("DISPLAY", ":0", 1);
    }

    Application app(argc, argv);
    auto &backend = X11Backend::instance();
    if (!backend.display()) return 1;

    Size screen = backend.screen_size();
    int init_w = std::min(ui_px(860), std::max(ui_px(420), screen.width - ui_px(80)));
    int init_h = std::min(ui_px(560), std::max(ui_px(280), screen.height - ui_px(120)));

    auto window = std::make_shared<TerminalWindow>(Size{init_w, init_h},
                                           custom_title.empty() ? "SzponTerm" : custom_title);
    window->set_app_id("szponterm");
    auto terminal = std::make_shared<SzponTerm::TerminalTabs>(*window);
    window->set_file_drop_handler([terminal](const std::vector<std::string> &paths) {
        return terminal->paste_paths(paths);
    });
    // Desktop logout also negotiates through WM_DELETE_WINDOW. Keep the
    // window registered until the last PTY has drained and been reaped.
    window->set_close_guard([terminal] {
        terminal->close_window();
        return false;
    });
    window->set_root_widget(terminal);
    if (!terminal->add_tab(exec_cmd, custom_title)) return 1;
    window->show();

    return app.exec();
}
