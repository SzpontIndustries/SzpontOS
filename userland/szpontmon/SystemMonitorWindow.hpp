#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include <string>
#include <vector>
#include <deque>
#include <sys/types.h>

namespace SzpontMon {

struct ProcessInfo {
    pid_t pid{0};
    pid_t ppid{0};
    std::string name;
    std::string state;
    size_t mem_kb{0};
    int threads{1};
};

struct SystemStats {
    float cpu_usage_pct{0.0f};
    uint64_t mem_total_kb{0};
    uint64_t mem_free_kb{0};
    uint64_t mem_used_kb{0};
    float mem_usage_pct{0.0f};
    uint32_t uptime_sec{0};
    int total_tasks{0};
    int running_tasks{0};
};

class SystemMonitorWindow : public SzpontUI::Window {
public:
    SystemMonitorWindow(int width = 860, int height = 580);

    void refresh_data();
    void kill_selected_process();

protected:
    void on_paint(SzpontUI::Painter &painter) override;
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    SystemStats stats_;
    std::vector<ProcessInfo> all_processes_;
    std::vector<ProcessInfo> filtered_processes_;
    std::deque<float> cpu_history_; // last 30 values for sparkline

    uint64_t prev_cpu_work_{0};
    uint64_t prev_cpu_total_{0};

    pid_t selected_pid_{0};
    std::shared_ptr<SzpontUI::ListBox> processes_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::TextBox> search_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::Button> refresh_{std::make_shared<SzpontUI::Button>("Refresh")};
    std::shared_ptr<SzpontUI::Button> terminate_{std::make_shared<SzpontUI::Button>("End task")};
    std::shared_ptr<SzpontUI::DialogPanel> dialog_{std::make_shared<SzpontUI::DialogPanel>()};
    std::string status_;
    SzpontUI::Rect dashboard_, status_rect_;
    void read_system_stats();
    void scan_processes();
    void update_filter();
    std::string format_uptime(uint32_t sec) const;
    std::string format_kb(size_t kb) const;
};

} // namespace SzpontMon
