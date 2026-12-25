#include <SzpontUI/SzpontUI.hpp>
#include <SzpontUI/Platform/X11Backend.hpp>
#include <cstdio>
#include <cstdlib>
#include <unistd.h>
#include "install_gui_controller.h"

using namespace SzpontUI;

extern "C" bool install_gui_filter(const void *native_event, unsigned long window, const char *path);

class InstallerWindow final : public Window {
    install_view_t view{};
    std::shared_ptr<ListBox> disks = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> partitions = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> profiles = std::make_shared<ListBox>();
    std::shared_ptr<Button> refresh = std::make_shared<Button>("Refresh (F5)");
    std::shared_ptr<Button> check = std::make_shared<Button>("Check profile");
    std::string status, layout, ranges;
    enum { Select, Checking, Confirm, Installing, Finished } page = Select;
    std::string path, input;
    install_gui_controller_t *controller = nullptr;

    void show_selection(bool visible) {
        set_focused_widget(nullptr);
        disks->set_visible(visible);
        partitions->set_visible(visible);
        profiles->set_visible(visible);
        refresh->set_visible(visible);
        check->set_visible(visible);
        if (visible) set_focused_widget(disks.get());
    }

    void reset(const std::string &message) {
        page = Select;
        input.clear();
        status = message;
        layout.clear();
        ranges.clear();
        check->set_enabled(view.selected != nullptr);
        update();
    }

    void reload(bool initial = false) {
        path.clear();
        install_refresh(&view, nullptr);
        std::vector<ListEntry> entries;
        for (int i = 0; i < view.count; ++i) {
            const auto &d = view.devices[i];
            if (d.is_partition) continue;
            char size[32];
            entries.push_back({std::string("/dev/") + d.name + "   " + install_capacity(d.size, size),
                               std::string(d.model[0] ? d.model : "Unknown model") + "   /   " + d.table, {}});
        }
        disks->set_entries(std::move(entries));
        disks->set_selected(-1);
        partitions->set_entries({});
        std::vector<ListEntry> choices{{install_profile_label(PROFILE_CLI), "Command line system", {}}};
        if (view.desktop) choices.push_back({install_profile_label(PROFILE_DESKTOP), {}, {}});
        else choices[0].detail = "Desktop profile unavailable on this medium";
        profiles->set_entries(std::move(choices));
        profiles->set_selected(view.desktop ? 1 : 0);
        if (install_disk_at(&view, 0)) {
            if (initial) disks->set_selected(0, true);
            else reset("Select a disk and run Check profile again.");
        } else reset(view.count < 0 ? "Cannot read device inventory. Refresh to retry." : "No whole disks detected.");
    }

    void select_disk(int index) {
        view.selected = install_disk_at(&view, index);
        path = view.selected ? std::string("/dev/") + view.selected->name : "";
        std::vector<ListEntry> rows;
        for (int i = 0; view.selected && i < view.count; ++i) {
            const auto &p = view.devices[i];
            if (!p.is_partition || p.disk != view.selected) continue;
            char size[32];
            rows.push_back({std::string("/dev/") + p.name + "   " + install_capacity(p.size, size),
                            p.partuuid[0] ? p.partuuid : "Unknown partition ID", {}});
        }
        if (view.selected && rows.empty()) rows.push_back({"No partitions detected", "Contents unknown", {}});
        partitions->set_entries(std::move(rows));
        partitions->set_selected(-1);
        reset("Check the selected profile to preview the GPT layout.");
    }

    void return_to_selection(const std::string &message, bool stale = false) {
        install_gui_finish(controller);
        controller = nullptr;
        if (stale) reload();
        reset(message);
        show_selection(true);
        fprintf(stderr, "GUI select %s: %s\n", path.c_str(), status.c_str());
    }

    void watch() {
        int fd = install_gui_fd(controller);
        Application::instance()->watch_fd(fd, [this, fd] {
            install_gui_update_t event{};
            if (!install_gui_receive(controller, &event)) return;
            fprintf(stderr, "GUI %s %s\n", event.message, event.outcome);
            status = event.message;
            layout = event.outcome;
            if (event.final) {
                Application::instance()->unwatch_fd(fd);
                if (page == Installing) {
                    if (event.safe_to_reselect) {
                        return_to_selection(event.message, true);
                        layout = event.outcome;
                        ranges = event.preview.advice[0] ? event.preview.advice :
                            "Select the disk and profile, then run Check profile again.";
                        return update();
                    }
                    page = Finished;
                    ranges = event.success ? "Power off, remove the ISO and boot via UEFI." : "Installation failed.";
                } else if (event.success) {
                    page = Confirm;
                    status = event.preview.layout;
                    layout = event.preview.ranges;
                    ranges = "ALL DATA ON " + path + " WILL BE ERASED. Type " + path + " exactly:";
                    fprintf(stderr, "GUI confirm %s\n", path.c_str());
                } else {
                    return_to_selection(event.preview.status[0] ? event.preview.status : event.message,
                                        event.preview.stale);
                    layout = event.preview.advice[0] ? event.preview.advice : event.outcome;
                    ranges = event.preview.command;
                }
            }
            update();
        });
    }

    void start_check() {
        if (page != Select || !view.selected) return;
        auto profile = profiles->selected() == 1 ? PROFILE_DESKTOP : PROFILE_CLI;
        const char *error;
        controller = install_gui_preflight(&view, profile, Application::instance()->backend().connection_fd(), &error);
        if (!controller) return reset(error ? error : "Cannot start preflight.");
        fprintf(stderr, "GUI checking %s profile=%s\n", path.c_str(), profile == PROFILE_DESKTOP ? "desktop" : "cli");
        reset("Checking disk layout, system files and UEFI boot files...");
        page = Checking;
        show_selection(false);
        watch();
    }

    void confirm() {
        const char *error;
        if (!install_gui_install(controller, input.c_str(), &error)) {
            if (error) {
                page = Finished;
                status = error;
                layout.clear();
                ranges = "Installation did not start.";
                return update();
            }
            return return_to_selection(input == path ? "Cannot start installation. Run the check again."
                                                     : "Request failed: confirmation did not match");
        }
        page = Installing;
        status = "Installing - do not power off";
        layout.clear();
        ranges = "Log: " INSTALL_GUI_LOG;
        update();
        watch();
    }

public:
    InstallerWindow() : Window({ui_px(800), ui_px(510)}, "SzpontOS Installer") {
        set_app_id("szpontinstall-gui");
        for (auto &w : std::vector<std::shared_ptr<Widget>>{disks, partitions, profiles, refresh, check}) add_child(w);
        disks->on_selected.connect([this](int i) { select_disk(i); });
        disks->on_activated.connect([this](int) { start_check(); });
        profiles->on_activated.connect([this](int) { start_check(); });
        profiles->on_selected.connect([this](int) { if (view.selected) reset("Profile changed. Run the check again."); });
        refresh->on_click.connect([this] { reload(); });
        check->on_click.connect([this] { start_check(); });
        on_close.connect([this] {
            fprintf(stderr, "GUI closed%s\n", page == Installing ? "; installation continues" : "");
        });
        refresh_style();
        reload(true);
    }

    int run() {
        auto *data = static_cast<X11WindowData *>(backend_handle());
        if (!data) return 1;
        X11Backend::instance().set_raw_event_filter([this, data](const void *event) {
            // The backend can still dispatch queued keys after Esc closes the window.
            return !is_visible() || install_gui_filter(event, data->x_win, path.c_str());
        });
        show();
        set_focused_widget(disks.get());
        Application::instance()->exec();
        X11Backend::instance().set_raw_event_filter({});
        int fd = install_gui_fd(controller);
        if (fd >= 0) Application::instance()->unwatch_fd(fd);
        // Closing the last window ends the UI loop, not the installation.
        return install_gui_finish(controller) ? 0 : 1;
    }

    ~InstallerWindow() override { free(view.devices); }

    void on_resize(ResizeEvent &event) override {
        Window::on_resize(event);
        int pad = ui_px(16), half = (width() - 3 * pad) / 2;
        int row = ThemeManager::instance().control_height();
        int y = height() - 2 * row - ui_px(146);
        disks->set_bounds({pad, ui_px(48), half, y - ui_px(92)});
        partitions->set_bounds({2 * pad + half, ui_px(48), half, y - ui_px(92)});
        profiles->set_bounds({pad, y, width() - 2 * pad - ui_px(178), 2 * row + ui_px(10)});
        refresh->set_bounds({width() - pad - ui_px(160), y, ui_px(160), row});
        check->set_bounds({width() - pad - ui_px(160), y + row + ui_px(10), ui_px(160), row});
    }

    void on_paint(Painter &p) override {
        Window::on_paint(p);
        auto &theme = current_theme();
        int pad = ui_px(16), half = (width() - 3 * pad) / 2;
        auto line = [&](int x, int y, const std::string &s) {
            p.draw_text({x, y, width() - x - pad, ui_px(24)}, s, theme.default_font(), theme.text_primary());
        };
        if (page == Select) {
            line(pad, pad, "Whole disks");
            line(2 * pad + half, pad, "Existing partitions (information only)");
            line(pad, profiles->bounds().y - ui_px(32), "Installation profile");
        } else {
            char size[32];
            line(pad, pad, "SzpontOS  /  UEFI installation");
            line(pad, ui_px(54), path + "   " + install_capacity(view.selected->size, size) + "   " + view.selected->model);
            line(pad, ui_px(84), std::string("Profile: ") + install_profile_label(profiles->selected() == 1 ? PROFILE_DESKTOP : PROFILE_CLI));
        }
        line(pad, height() - ui_px(120), status);
        line(pad, height() - ui_px(94), layout);
        line(pad, height() - ui_px(68), ranges);
        line(pad, height() - ui_px(36), page == Confirm ? "> " + input + "_    Enter: erase and install / Esc: back to selection" :
             page == Installing ? "Do not power off. Esc: hide and continue installation" :
             page == Select ? "Enter: run read-only check   /   F5: refresh   /   Esc: close" : "Esc: close");
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == 0xff1b) {
            if (page == Confirm) return return_to_selection("Confirmation cancelled. Run the check again.");
            close();
        } else if (page == Confirm) {
            if (event.keysym() == 0xff0d) return confirm();
            if (event.keysym() == 0xff08) {
                if (!input.empty()) input.pop_back();
            } else if (!event.text().empty()) {
                if (event.text().size() != 1 || input.size() >= 79 || event.text()[0] < ' ' || event.text()[0] > '~') {
                    return return_to_selection("Invalid confirmation. Run the check again.");
                }
                input += event.text();
            }
            update();
        } else if (page == Select && event.keysym() == 0xffc2) reload();
        else if (page == Select && event.keysym() == 0xff0d) start_check();
        else Window::on_key_down(event);
    }
};

int main(int argc, char **argv) {
    if (geteuid()) { fputs("szpontinstall-gui requires root\n", stderr); return 1; }
    if (!getenv("DISPLAY")) setenv("DISPLAY", ":0", 1);
    Application app(argc, argv);
    auto window = std::make_shared<InstallerWindow>();
    return window->run();
}
