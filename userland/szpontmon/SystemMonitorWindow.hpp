#pragma once

#include <SzpontUI/SzpontUI.hpp>
#include "MonitorProfile.hpp"
#include <string>
#include <vector>
#include <deque>
#include <map>
#include <tuple>
#include <sys/types.h>
#include <atomic>
#include <pthread.h>

namespace SzpontMon {

struct ProcessInfo {
    pid_t pid{0};
    pid_t ppid{-1};
    pid_t sid{-1}, pgid{-1}, tpgid{-1};
    auto job() const { return std::make_tuple(sid, tty, pgid); }
    bool has_job() const { return sid > 0 && pgid > 0; }
    uint32_t tty{}; // stat field 7; zero means no controlling terminal.
    std::string uid, credentials, start_ticks;
    uint64_t cpu_ticks{}, sampled_ms{};
    double cpu_percent{-1.0}; // 100% per core; negative until two valid samples.
    std::string name;
    std::string state{"?"};
    size_t mem_kb{SIZE_MAX};
    int threads{-1};
    std::string command, executable, cwd;
    bool command_denied{}, executable_denied{}, cwd_denied{};
    bool details_loaded{false};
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
    ~SystemMonitorWindow() override;

    void refresh_data();
    void kill_selected_process();

protected:
    void on_paint(SzpontUI::Painter &painter) override;
    void on_resize(SzpontUI::ResizeEvent &event) override;
    void on_key_down(SzpontUI::KeyEvent &event) override;

private:
    struct Family {
        size_t parent{SIZE_MAX}, depth{}, descendants{}, branch_size{};
        std::vector<size_t> children;
        size_t memory_kb{};
        double cpu{};
        bool collapsed{};
        bool job_anchor{}; // The process kept visible when its job is folded.
    };
    struct Snapshot {
        SystemStats stats;
        std::vector<ProcessInfo> processes;
        std::vector<Family> families; // Same indices as processes, stable after scan.
        std::vector<size_t> roots, parent_first;
        using Job = std::tuple<pid_t, uint32_t, pid_t>; // session, terminal, process group
        std::map<Job, std::vector<size_t>> jobs;
        void build_tree();
        pid_t inspected{};
        uint64_t generation{};
        bool complete{};
    } snapshot_;
    std::vector<size_t> filtered_processes_;
    size_t sid_prefix_{}; // Length of the exact SID qualifier in the search box.
    bool text_filter_{};
    std::deque<float> cpu_history_; // last 30 values for sparkline

    uint64_t prev_cpu_work_{0};
    uint64_t prev_cpu_total_{0};

    pthread_t worker_{};
    pthread_mutex_t lock_ = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t wake_ = PTHREAD_COND_INITIALIZER;
    std::atomic<bool> stopping_{false};
    bool requested_{false};
    int ready_fd_{-1};
    std::unique_ptr<Snapshot> pending_;
    std::atomic<pid_t> selected_pid_{0};
    std::string selected_start_; // UI thread only
    std::atomic<uint64_t> generation_{0};
    struct Operation {
        ProcessInfo target;
        int signal{};
        uint64_t deadline_ms{}; // Zero until confirmed and sent.
    } operation_;
    MonitorProfile saved_profile_, active_profile_;
    std::string profile_notice_;
    SzpontUI::TimerId timer_{};
    bool paused_{}, profile_unreadable_{};
    int remaining_ms_{}, profile_check_ms_{};
    void reload_profile();
    void apply_profile(const MonitorProfile &profile);
    void save_profile(const MonitorProfile &profile);
    void tick();
    std::shared_ptr<SzpontUI::SegmentedControl> interval_{std::make_shared<SzpontUI::SegmentedControl>()};
    std::shared_ptr<SzpontUI::Button> pause_{std::make_shared<SzpontUI::Button>("Pause auto")};
    std::shared_ptr<SzpontUI::Button> defaults_{std::make_shared<SzpontUI::Button>("Defaults")};
    std::shared_ptr<SzpontUI::SegmentedControl> view_{std::make_shared<SzpontUI::SegmentedControl>()};
    std::shared_ptr<SzpontUI::SegmentedControl> sort_{std::make_shared<SzpontUI::SegmentedControl>()};
    std::shared_ptr<SzpontUI::ListBox> processes_{std::make_shared<SzpontUI::ListBox>()};
    std::shared_ptr<SzpontUI::TextBox> search_{std::make_shared<SzpontUI::TextBox>()};
    std::shared_ptr<SzpontUI::Button> refresh_{std::make_shared<SzpontUI::Button>("Refresh")};
    std::shared_ptr<SzpontUI::Button> parent_{std::make_shared<SzpontUI::Button>("Parent")};
    std::shared_ptr<SzpontUI::Button> branch_{std::make_shared<SzpontUI::Button>("Expand")};
    std::shared_ptr<SzpontUI::Button> stop_{std::make_shared<SzpontUI::Button>("Stop")};
    std::shared_ptr<SzpontUI::Button> resume_{std::make_shared<SzpontUI::Button>("Resume")};
    std::shared_ptr<SzpontUI::Button> terminate_{std::make_shared<SzpontUI::Button>("Terminate")};
    std::shared_ptr<SzpontUI::Button> force_{std::make_shared<SzpontUI::Button>("Force Quit")};
    std::shared_ptr<SzpontUI::DialogPanel> dialog_{std::make_shared<SzpontUI::DialogPanel>()};
    std::string status_;
    bool scan_failed_{false};
    SzpontUI::Rect dashboard_, details_, status_rect_;
    void worker_loop();
    void stop_worker();
    void publish_snapshot();
    void read_system_stats(SystemStats &stats);
    void scan_processes(Snapshot &result);
    const ProcessInfo *selection() const;
    void request_action(int signal);
    void send_action(const ProcessInfo &target, int signal);
    void finish_action(std::string message);
    void observe_action();
    void update_selection();
    void update_filter();
    void navigate_tree(int direction);
    void select_parent();
    std::string format_uptime(uint32_t sec) const;
    std::string format_kb(size_t kb) const;
};

} // namespace SzpontMon
