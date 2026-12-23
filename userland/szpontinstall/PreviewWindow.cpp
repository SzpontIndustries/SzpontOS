#include <SzpontUI/SzpontUI.hpp>
#include <X11/keysym.h>
#include <cerrno>
#include <cstdlib>
#include <sys/wait.h>
#include <unistd.h>
#include "install_preview.h"

using namespace SzpontUI;

class PreviewWindow final : public Window {
    install_view_t view{};
    std::shared_ptr<ListBox> disks = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> partitions = std::make_shared<ListBox>();
    std::shared_ptr<ListBox> profiles = std::make_shared<ListBox>();
    std::shared_ptr<Button> refresh = std::make_shared<Button>("Refresh (F5)");
    std::shared_ptr<Button> check = std::make_shared<Button>("Check profile");
    std::string status, layout, ranges;
    unsigned generation = 0;
    int channel = -1;
    pid_t worker = -1;

    void reset(const std::string &message) {
        ++generation;
        status = message;
        layout.clear();
        ranges.clear();
        check->set_enabled(view.selected && channel < 0);
        update();
    }

    void reload() {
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
        reset(view.count < 0 ? "Cannot read device inventory. Refresh to retry." :
              install_disk_at(&view, 0) ? "Select a whole disk to check the proposed layout." : "No whole disks detected.");
    }

    void select_disk(int index) {
        view.selected = install_disk_at(&view, index);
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

    void start_check() {
        if (!view.selected || channel >= 0) return;
        int ends[2];
        if (pipe(ends)) return reset("Cannot create preview channel.");
        auto profile = profiles->selected() == 1 ? PROFILE_DESKTOP : PROFILE_CLI;
        worker = fork();
        if (!worker) {
            ::close(ends[0]);
            auto result = install_preview(&view, profile);
            ssize_t n;
            do n = write(ends[1], &result, sizeof(result)); while (n < 0 && errno == EINTR);
            _exit(n == sizeof(result) ? 0 : 1);
        }
        ::close(ends[1]);
        if (worker < 0) {
            ::close(ends[0]);
            return reset("Cannot start preflight.");
        }
        channel = ends[0];
        reset("Checking disk layout, system files and UEFI boot files...");
        Application::instance()->watch_fd(channel, [this, snapshot = generation] {
            preview_result_t result{};
            ssize_t n = read(channel, &result, sizeof(result));
            if (n < 0 && errno == EINTR) return;
            Application::instance()->unwatch_fd(channel);
            ::close(channel);
            channel = -1;
            int code;
            pid_t pid;
            do pid = waitpid(worker, &code, 0); while (pid < 0 && errno == EINTR);
            check->set_enabled(view.selected != nullptr);
            // A refresh or a new disk/profile selection supersedes this check.
            if (snapshot != generation) return;
            if (n != sizeof(result) || pid != worker || !WIFEXITED(code) || WEXITSTATUS(code))
                return reset("Preflight worker failed. Retry the check.");
            if (result.stale) reload();
            status = result.status;
            layout = result.layout;
            ranges = result.ranges;
            update();
        });
    }

public:
    PreviewWindow() : Window({ui_px(800), ui_px(510)}, "SzpontOS Installation Preview") {
        set_app_id("szpontinstall-preview");
        for (auto &w : std::vector<std::shared_ptr<Widget>>{disks, partitions, profiles, refresh, check}) add_child(w);
        disks->on_selected.connect([this](int i) { select_disk(i); });
        profiles->on_selected.connect([this](int) { if (view.selected) reset("Profile changed. Run the check again."); });
        refresh->on_click.connect([this] { reload(); });
        check->on_click.connect([this] { start_check(); });
        refresh_style();
        reload();
    }

    ~PreviewWindow() override {
        if (channel >= 0) {
            Application::instance()->unwatch_fd(channel);
            ::close(channel);
        }
        free(view.devices);
    }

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
        line(pad, pad, "Whole disks");
        line(2 * pad + half, pad, "Existing partitions (information only)");
        line(pad, profiles->bounds().y - ui_px(32), "Installation profile");
        line(pad, height() - ui_px(120), status);
        line(pad, height() - ui_px(94), layout);
        line(pad, height() - ui_px(68), ranges);
        line(pad, height() - ui_px(36), "Read-only preview   /   Esc to close");
    }

    void on_key_down(KeyEvent &event) override {
        if (event.keysym() == XK_F5) reload();
        else if (event.keysym() == XK_Escape) close();
        else Window::on_key_down(event);
    }
};

int main(int argc, char **argv) {
    if (!getenv("DISPLAY")) setenv("DISPLAY", ":0", 1);
    Application app(argc, argv);
    auto window = std::make_shared<PreviewWindow>();
    window->show();
    return app.exec();
}
