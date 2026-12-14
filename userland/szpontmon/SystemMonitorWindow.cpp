#include "SystemMonitorWindow.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <signal.h>
#include <algorithm>
#include <cctype>
#include <cmath>
#include <X11/keysym.h>

namespace SzpontMon {

using namespace SzpontUI;

SystemMonitorWindow::SystemMonitorWindow(int width, int height)
    : Window(Size{ui_px(width), ui_px(height)}, "System Monitor") {
    set_app_id("szpontmon");
    for (auto &item : std::vector<std::shared_ptr<Widget>>{search_, refresh_, terminate_, processes_, dialog_})
        add_child(item);
    search_->set_placeholder("Find a process by name or PID");
    search_->on_text_changed.connect([this](const std::string &) { update_filter(); });
    refresh_->on_click.connect([this]() { refresh_data(); });
    terminate_->set_style(ButtonStyle::Danger);
    terminate_->set_enabled(false);
    terminate_->on_click.connect([this]() { kill_selected_process(); });
    dialog_->on_dismissed.connect([this]() { processes_->set_focus(); });
    processes_->on_selected.connect([this](int index) {
        selected_pid_ = filtered_processes_[index].pid;
        terminate_->set_enabled(selected_pid_ > 1 && selected_pid_ != getpid());
    });
    cpu_history_.assign(30, 0.0f);
    refresh_style();
    refresh_data();
}

std::string SystemMonitorWindow::format_uptime(uint32_t sec) const {
    uint32_t h = sec / 3600;
    uint32_t m = (sec % 3600) / 60;
    uint32_t s = sec % 60;
    char buf[64];
    snprintf(buf, sizeof(buf), "%02uh %02um %02us", h, m, s);
    return std::string(buf);
}

std::string SystemMonitorWindow::format_kb(size_t kb) const {
    char buf[32];
    if (kb < 1024) {
        snprintf(buf, sizeof(buf), "%zu KB", kb);
    } else {
        snprintf(buf, sizeof(buf), "%.1f MB", (double)kb / 1024.0);
    }
    return std::string(buf);
}

void SystemMonitorWindow::read_system_stats() {
    // 1. /proc/stat for CPU load
    FILE *f_stat = fopen("/proc/stat", "r");
    if (f_stat) {
        char line[256];
        if (fgets(line, sizeof(line), f_stat)) {
            if (strncmp(line, "cpu ", 4) == 0) {
                unsigned long u = 0, n = 0, s = 0, idle = 0, iowait = 0, irq = 0, softirq = 0;
                sscanf(line + 4, "%lu %lu %lu %lu %lu %lu %lu",
                       &u, &n, &s, &idle, &iowait, &irq, &softirq);
                uint64_t work = u + n + s + irq + softirq;
                uint64_t total = work + idle + iowait;

                if (prev_cpu_total_ > 0 && total > prev_cpu_total_ && work >= prev_cpu_work_) {
                    uint64_t delta_work = work - prev_cpu_work_;
                    uint64_t delta_total = total - prev_cpu_total_;
                    stats_.cpu_usage_pct = ((float)delta_work / (float)delta_total) * 100.0f;
                    if (stats_.cpu_usage_pct < 0.0f) stats_.cpu_usage_pct = 0.0f;
                    if (stats_.cpu_usage_pct > 100.0f) stats_.cpu_usage_pct = 100.0f;
                }
                prev_cpu_work_ = work;
                prev_cpu_total_ = total;
            }
        }
        fclose(f_stat);
    }

    // Update history
    cpu_history_.push_back(stats_.cpu_usage_pct);
    if (cpu_history_.size() > 30) {
        cpu_history_.pop_front();
    }

    // 2. /proc/meminfo for Memory stats
    FILE *f_mem = fopen("/proc/meminfo", "r");
    if (f_mem) {
        char line[256];
        while (fgets(line, sizeof(line), f_mem)) {
            if (strncmp(line, "MemTotal:", 9) == 0) {
                sscanf(line + 9, "%lu", &stats_.mem_total_kb);
            } else if (strncmp(line, "MemFree:", 8) == 0) {
                sscanf(line + 8, "%lu", &stats_.mem_free_kb);
            }
        }
        fclose(f_mem);

        if (stats_.mem_total_kb > 0) {
            stats_.mem_used_kb = (stats_.mem_total_kb > stats_.mem_free_kb) ?
                                  (stats_.mem_total_kb - stats_.mem_free_kb) : 0;
            stats_.mem_usage_pct = ((float)stats_.mem_used_kb / (float)stats_.mem_total_kb) * 100.0f;
        }
    }

    // 3. /proc/uptime for Uptime
    FILE *f_up = fopen("/proc/uptime", "r");
    if (f_up) {
        double up = 0.0;
        if (fscanf(f_up, "%lf", &up) == 1) {
            stats_.uptime_sec = (uint32_t)up;
        }
        fclose(f_up);
    }
}

void SystemMonitorWindow::scan_processes() {
    all_processes_.clear();
    stats_.total_tasks = 0;
    stats_.running_tasks = 0;

    DIR *dir = opendir("/proc");
    if (!dir) return;

    struct dirent *ent;
    while ((ent = readdir(dir)) != nullptr) {
        if (!isdigit((unsigned char)ent->d_name[0])) continue;

        pid_t pid = (pid_t)atoi(ent->d_name);
        if (pid <= 0) continue;

        char status_path[64];
        snprintf(status_path, sizeof(status_path), "/proc/%d/status", pid);

        FILE *f = fopen(status_path, "r");
        if (!f) continue;

        ProcessInfo p;
        p.pid = pid;
        p.ppid = 0;
        p.threads = 1;
        p.state = "?";

        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (strncmp(line, "Name:\t", 6) == 0) {
                char *s = line + 6;
                char *end = s + strlen(s) - 1;
                while (end > s && (*end == '\n' || *end == '\r' || *end == ' ')) *end-- = '\0';
                p.name = s;
            } else if (strncmp(line, "State:\t", 7) == 0) {
                p.state = std::string(1, line[7]);
            } else if (strncmp(line, "PPid:\t", 6) == 0) {
                p.ppid = (pid_t)atoi(line + 6);
            } else if (strncmp(line, "Threads:\t", 9) == 0) {
                p.threads = atoi(line + 9);
            } else if (strncmp(line, "VmRSS:\t", 7) == 0) {
                p.mem_kb = (size_t)strtoul(line + 7, nullptr, 10);
            } else if (strncmp(line, "VmSize:\t", 8) == 0 && p.mem_kb == 0) {
                p.mem_kb = (size_t)strtoul(line + 8, nullptr, 10);
            }
        }
        fclose(f);

        stats_.total_tasks++;
        if (p.state == "R" || p.state.empty()) stats_.running_tasks++;

        all_processes_.push_back(p);
    }
    closedir(dir);

    // Sort by PID
    std::sort(all_processes_.begin(), all_processes_.end(), [](const ProcessInfo &a, const ProcessInfo &b) {
        return a.pid < b.pid;
    });

    update_filter();
}

void SystemMonitorWindow::update_filter() {
    filtered_processes_.clear();
    std::vector<ListEntry> rows;
    auto query = search_->text();
    auto lower = [](unsigned char ch) { return static_cast<char>(tolower(ch)); };
    std::transform(query.begin(), query.end(), query.begin(), lower);
    int index = -1;
    for (const auto &process : all_processes_) {
        auto name = process.name.empty() ? std::string{"Process"} : process.name;
        auto filter = name;
        std::transform(filter.begin(), filter.end(), filter.begin(), lower);
        auto pid = std::to_string(process.pid);
        if (!query.empty() && filter.find(query) == std::string::npos && pid.find(query) == std::string::npos)
            continue;
        if (process.pid == selected_pid_) index = static_cast<int>(rows.size());
        rows.push_back({name, "PID " + pid + "   ·   " + process.state + "   ·   " +
                             format_kb(process.mem_kb) + "   ·   " + std::to_string(process.threads) + " threads", {}});
        filtered_processes_.push_back(process);
    }
    processes_->set_entries(std::move(rows), true);
    if (index != processes_->selected()) processes_->set_selected(index);
    if (index < 0) selected_pid_ = 0;
    terminate_->set_enabled(selected_pid_ > 1 && selected_pid_ != getpid());
}

void SystemMonitorWindow::refresh_data() {
    read_system_stats();
    scan_processes();
    update();
}

void SystemMonitorWindow::kill_selected_process() {
    auto item = std::find_if(filtered_processes_.begin(), filtered_processes_.end(),
                             [this](const ProcessInfo &process) { return process.pid == selected_pid_; });
    if (item == filtered_processes_.end() || item->pid <= 1 || item->pid == getpid()) return;
    auto selected = *item;
    dialog_->present("End this task?", "The application may have unsaved work.", "End task", [this, selected]() {
        auto current = std::find_if(all_processes_.begin(), all_processes_.end(),
                                    [&](const ProcessInfo &process) {
            return process.pid == selected.pid && process.name == selected.name && process.ppid == selected.ppid;
        });
        if (current == all_processes_.end() || kill(selected.pid, SIGTERM) != 0)
            status_ = "The task could not be ended.";
        else status_ = "Termination requested for " + selected.name;
        refresh_data();
    });
}

void SystemMonitorWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(14), gap = ThemeManager::instance().spacing(), row = ThemeManager::instance().control_height();
    dashboard_ = {pad, pad, width() - 2 * pad, std::min(ui_px(116), height() / 3)};
    int y = dashboard_.bottom() + gap, button = ui_px(89);
    search_->set_bounds({pad, y, width() - 2 * pad - 2 * button - 2 * gap, row});
    refresh_->set_bounds({width() - pad - 2 * button - gap, y, button, row});
    terminate_->set_bounds({width() - pad - button, y, button, row});
    y += row + gap;
    status_rect_ = {pad, height() - ui_px(28), width() - 2 * pad, ui_px(24)};
    processes_->set_bounds({pad, y, width() - 2 * pad, status_rect_.y - y - gap});
    dialog_->arrange({0, 0, width(), height()});
}

void SystemMonitorWindow::on_paint(Painter &painter) {
    Window::on_paint(painter);
    auto &theme = current_theme();
    auto text = theme.default_font(), caption = theme.caption_font();
    int gap = ThemeManager::instance().spacing(), card_width = (dashboard_.width - gap * 2) / 3;
    Rect cards[] = {{dashboard_.x, dashboard_.y, card_width, dashboard_.height},
                    {dashboard_.x + card_width + gap, dashboard_.y, card_width, dashboard_.height},
                    {dashboard_.x + (card_width + gap) * 2, dashboard_.y, card_width, dashboard_.height}};
    const char *names[] = {"CPU", "Memory", "Uptime"};
    for (int i = 0; i < 3; ++i) {
        const auto &card = cards[i];
        painter.fill_rounded_rect(card, theme.corner_radius_card(), theme.surface());
        painter.draw_rounded_rect(card, theme.corner_radius_card(), theme.surface_border());
        painter.draw_text({card.x + gap, card.y + gap, card.width - 2 * gap, ui_px(20)}, names[i], caption,
                          theme.text_secondary());
    }

    char cpu[32]{};
    snprintf(cpu, sizeof(cpu), "%.1f%%", stats_.cpu_usage_pct);
    painter.draw_text({cards[0].x + gap, cards[0].y + ui_px(29), card_width - 2 * gap, ui_px(26)},
                      cpu, theme.title_font(), theme.accent());
    Rect graph{cards[0].x + gap, cards[0].y + ui_px(62), card_width - 2 * gap,
               cards[0].height - ui_px(62) - gap};
    if (!graph.is_empty()) {
        painter.fill_rounded_rect(graph, theme.corner_radius_input(), theme.control_bg());
        for (size_t i = 1; i < cpu_history_.size(); ++i) {
            auto point = [&](size_t index) {
                return Point{graph.x + 2 + (graph.width - 4) * static_cast<int>(index) /
                                           static_cast<int>(cpu_history_.size() - 1),
                             graph.bottom() - 2 - static_cast<int>((graph.height - 4) * cpu_history_[index] / 100)};
            };
            painter.draw_line(point(i - 1), point(i), theme.accent(), ui_px(2));
        }
    }

    painter.draw_text({cards[1].x + gap, cards[1].y + ui_px(29), card_width - 2 * gap, ui_px(26)},
                      format_kb(stats_.mem_used_kb), theme.title_font(), theme.text_primary());
    painter.draw_text({cards[1].x + gap, cards[1].y + ui_px(56), card_width - 2 * gap, ui_px(22)},
                      "of " + format_kb(stats_.mem_total_kb), text, theme.text_secondary());
    Rect bar{cards[1].x + gap, cards[1].bottom() - ui_px(23), card_width - 2 * gap, ui_px(8)};
    painter.fill_rounded_rect(bar, ui_px(4), theme.control_hover());
    bar.width = static_cast<int>(bar.width * stats_.mem_usage_pct / 100);
    painter.fill_rounded_rect(bar, ui_px(4), theme.accent());

    painter.draw_text({cards[2].x + gap, cards[2].y + ui_px(29), card_width - 2 * gap, ui_px(26)},
                      format_uptime(stats_.uptime_sec), theme.title_font(), theme.text_primary());
    painter.draw_text({cards[2].x + gap, cards[2].y + ui_px(56), card_width - 2 * gap, ui_px(22)},
                      std::to_string(stats_.total_tasks) + " tasks  ·  " +
                      std::to_string(stats_.running_tasks) + " running", text, theme.text_secondary());
    painter.draw_text(status_rect_, status_, caption, theme.text_secondary());
}

void SystemMonitorWindow::on_key_down(KeyEvent &event) {
    if (event.keysym() == XK_F5) refresh_data();
    else if (event.keysym() == XK_Delete && !dialog_->is_visible()) kill_selected_process();
    else if (event.modifiers().ctrl && event.keysym() == XK_f) search_->set_focus();
}

} // namespace SzpontMon
