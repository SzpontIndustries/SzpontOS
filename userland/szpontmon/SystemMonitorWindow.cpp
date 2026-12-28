#include "SystemMonitorWindow.hpp"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <unistd.h>
#include <signal.h>
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <fcntl.h>
#include <sys/eventfd.h>
#include <sys/stat.h>
#include <time.h>
#include <X11/keysym.h>

namespace SzpontMon {

using namespace SzpontUI;

static uint64_t monotonic_ms() {
    timespec now{};
    clock_gettime(CLOCK_MONOTONIC, &now);
    return uint64_t(now.tv_sec) * 1000 + now.tv_nsec / 1000000;
}

SystemMonitorWindow::SystemMonitorWindow(int width, int height)
    : Window(Size{ui_px(width), ui_px(height)}, "System Monitor") {
    set_app_id("szpontmon");
    for (auto &item : std::vector<std::shared_ptr<Widget>>{search_, view_, sort_, refresh_, processes_, parent_, branch_, stop_, resume_,
                                                         terminate_, force_, interval_, pause_, defaults_, dialog_})
        add_child(item);
    view_->set_options({"List", "Tree", "Sessions"});
    processes_->on_activated.connect([this](int) { navigate_tree(0); });
    parent_->on_click.connect([this] {
        if (view_->selected() != 2) return select_parent();
        if (sid_prefix_) {
            search_->set_text(search_->text().substr(sid_prefix_));
        } else if (auto *p = selection(); p && p->sid > 0) {
            search_->set_text("sid:" + std::to_string(p->sid) + (search_->text().empty() ? "" : " " + search_->text()));
        }
        update_filter();
        processes_->set_focus();
    });
    branch_->on_click.connect([this] {
        navigate_tree(0);
        processes_->set_focus();
    });
    sort_->set_options({"PID", "Name", "Memory", "Threads", "CPU"});
    interval_->set_options({"0.5 s", "1 s", "2 s", "5 s"});
    auto changed = [this](int) {
        save_profile({view_->selected(), sort_->selected(), MonitorProfile::intervals[interval_->selected()]});
    };
    view_->on_selected.connect(changed);
    sort_->on_selected.connect(changed);
    interval_->on_selected.connect(changed);
    pause_->on_click.connect([this] {
        paused_ = !paused_;
        pause_->set_text(paused_ ? "Resume auto" : "Pause auto");
        if (!paused_) refresh_data();
    });
    defaults_->on_click.connect([this] {
        save_profile({});
        if (paused_) {
            paused_ = false;
            pause_->set_text("Pause auto");
            refresh_data();
        }
    });
    search_->set_placeholder("Name, PID, sid:42, PGID");
    search_->on_text_changed.connect([this](const std::string &) { update_filter(); });
    refresh_->on_click.connect([this]() { refresh_data(); });
    stop_->on_click.connect([this] { request_action(SIGSTOP); });
    resume_->on_click.connect([this] { request_action(SIGCONT); });
    terminate_->on_click.connect([this]() { kill_selected_process(); });
    force_->set_style(ButtonStyle::Danger);
    force_->on_click.connect([this] { request_action(SIGKILL); });
    dialog_->on_dismissed.connect([this]() {
        operation_ = {};
        processes_->set_focus();
        update_selection();
    });
    update_selection();
    processes_->on_selected.connect([this](int index) {
        auto *item = index >= 0 && index < static_cast<int>(filtered_processes_.size())
                         ? &snapshot_.processes[filtered_processes_[index]] : nullptr;
        pid_t pid = item ? item->pid : 0;
        std::string start = item ? item->start_ticks : "";
        if (selected_pid_ == pid && selected_start_ == start) return;
        // Returning to a row before the next scan must not reactivate old details.
        if (item) item->details_loaded = false;
        selected_start_ = std::move(start);
        selected_pid_ = pid;
        if (operation_.signal) finish_action("Selection changed. Operation tracking canceled.");
        else status_.clear();
        update_selection();
        if (!selected_start_.empty()) refresh_data();
    });
    cpu_history_.assign(30, 0.0f);
    apply_profile({});
    reload_profile();
    refresh_style();
    on_close.connect([this] { stop_worker(); });
    ready_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (ready_fd_ < 0 || pthread_create(&worker_, nullptr, [](void *arg) -> void * {
            static_cast<SystemMonitorWindow *>(arg)->worker_loop();
            return nullptr;
        }, this) != 0) {
        if (ready_fd_ >= 0) ::close(ready_fd_);
        ready_fd_ = -1;
        status_ = "Could not start process monitoring.";
        refresh_->set_enabled(false);
        return;
    }
    Application::instance()->watch_fd(ready_fd_, [this] { publish_snapshot(); });
    refresh_data();
    timer_ = Application::instance()->set_interval(MonitorProfile::intervals.front(), [this] { tick(); });
}

void SystemMonitorWindow::apply_profile(const MonitorProfile &profile) {
    if (profile.interval_ms != active_profile_.interval_ms) remaining_ms_ = profile.interval_ms;
    active_profile_ = profile;
    view_->set_selected(profile.view);
    sort_->set_selected(profile.sort);
    interval_->set_selected(profile.interval_index());
    update_filter();
}

void SystemMonitorWindow::reload_profile() {
    ProfileRead state;
    auto profile = ProfileIO::read_profile(MonitorProfile::name, saved_profile_, MonitorProfile::load, &state);
    if (state == ProfileRead::Conflict) return; // Retry the stable snapshot on the next tick.
    if (state == ProfileRead::Unreadable) {
        if (!profile_unreadable_) {
            profile_unreadable_ = true;
            profile_notice_ = "Cannot read monitor settings. Keeping current preferences.";
            update();
        }
        return;
    }
    if (profile_unreadable_ || !(profile == saved_profile_)) {
        profile_unreadable_ = false;
        saved_profile_ = profile;
        profile_notice_.clear();
        apply_profile(profile);
    }
}

void SystemMonitorWindow::save_profile(const MonitorProfile &profile) {
    MonitorProfile published;
    std::string error;
    auto result = ProfileIO::publish_profile(MonitorProfile::name, saved_profile_, published, MonitorProfile::load,
        [&](FILE *file) { return profile.write(file); }, error, "Monitor settings changed elsewhere.");
    if (result == ProfileSave::Saved || result == ProfileSave::PublishedUnsynced) {
        profile_unreadable_ = false;
        saved_profile_ = published;
        profile_notice_ = result == ProfileSave::Saved ? "" : "Monitor settings published but not synced.";
        apply_profile(published);
    } else if (result == ProfileSave::Failed) {
        // Keep controls usable even with a damaged or read-only account profile.
        profile_notice_ = "Monitor settings not saved. Changes apply to this window only.";
        apply_profile(profile);
    } else {
        reload_profile();
        profile_notice_ = result == ProfileSave::Conflict ? "Monitor settings changed elsewhere. Retry your change."
                                                         : "Could not confirm monitor settings. Check before retrying.";
        apply_profile(saved_profile_);
    }
}

void SystemMonitorWindow::tick() {
    // One clock for all supported periods. Never replay missed scans after a slow frame.
    constexpr int step = MonitorProfile::intervals.front();
    profile_check_ms_ += step;
    if (profile_check_ms_ >= 2000) {
        profile_check_ms_ = 0;
        reload_profile();
    }
    // A sent signal still needs a bounded follow-up even while auto refresh is paused.
    if (!paused_) remaining_ms_ -= step;
    if (operation_.deadline_ms || (!paused_ && remaining_ms_ <= 0)) refresh_data();
}

SystemMonitorWindow::~SystemMonitorWindow() {
    stop_worker();
    pthread_cond_destroy(&wake_);
    pthread_mutex_destroy(&lock_);
}

void SystemMonitorWindow::stop_worker() {
    if (ready_fd_ < 0) return;
    if (auto *app = Application::instance()) {
        app->cancel_timer(timer_);
        app->unwatch_fd(ready_fd_);
    }
    pthread_mutex_lock(&lock_);
    stopping_ = true;
    pthread_cond_signal(&wake_);
    pthread_mutex_unlock(&lock_);
    pthread_join(worker_, nullptr);
    ::close(ready_fd_);
    ready_fd_ = -1;
    pending_.reset();
}

void SystemMonitorWindow::refresh_data() {
    if (ready_fd_ < 0) return;
    remaining_ms_ = active_profile_.interval_ms;
    pthread_mutex_lock(&lock_);
    requested_ = true;
    pthread_cond_signal(&wake_);
    pthread_mutex_unlock(&lock_);
}

void SystemMonitorWindow::worker_loop() {
    struct Sample { uint64_t ticks, ms; double percent; };
    std::map<std::pair<pid_t, std::string>, Sample> previous;
    const long hz = sysconf(_SC_CLK_TCK);
    // One pending request and one completed snapshot, even if refreshes pile up.
    while (true) {
        pthread_mutex_lock(&lock_);
        while (!requested_ && !stopping_) pthread_cond_wait(&wake_, &lock_);
        requested_ = false;
        pthread_mutex_unlock(&lock_);
        if (stopping_) return;

        auto result = std::make_unique<Snapshot>();
        result->generation = generation_.load();
        read_system_stats(result->stats);
        scan_processes(*result);
        if (stopping_) return;
        if (result->complete && hz > 0) {
            decltype(previous) samples;
            for (auto &p : result->processes) {
                if (p.start_ticks.empty() || !p.sampled_ms) continue;
                auto key = std::make_pair(p.pid, p.start_ticks);
                auto it = previous.find(key);
                if (it != previous.end() && p.cpu_ticks >= it->second.ticks && p.sampled_ms >= it->second.ms) {
                    const auto &old = it->second;
                    uint64_t elapsed = p.sampled_ms - old.ms;
                    // Detail requests and F5 can arrive within a few clock ticks.
                    // Keep the baseline until tick rounding is small enough.
                    if (elapsed < 200) {
                        p.cpu_percent = old.percent;
                        samples.emplace(key, old);
                        continue;
                    }
                    p.cpu_percent = 100000.0 * (p.cpu_ticks - old.ticks) / hz / elapsed;
                }
                samples.emplace(key, Sample{p.cpu_ticks, p.sampled_ms, p.cpu_percent});
            }
            previous.swap(samples);
        }
        if (result->complete) result->build_tree();
        pthread_mutex_lock(&lock_);
        pending_.swap(result);
        pthread_mutex_unlock(&lock_);
        uint64_t one = 1;
        while (write(ready_fd_, &one, sizeof(one)) < 0 && errno == EINTR) {}
    }
}

void SystemMonitorWindow::Snapshot::build_tree() {
    // scan_processes emits unique PIDs in ascending order. Resolve only after
    // enumeration; a parent may follow its children after PID wraparound.
    families.resize(processes.size());
    for (size_t i = 0; i < processes.size(); ++i) {
        const auto &p = processes[i];
        auto &node = families[i];
        node.cpu = p.cpu_percent;
        node.memory_kb = p.mem_kb;
        if (p.ppid <= 0 || p.ppid == p.pid) continue;
        auto it = std::lower_bound(processes.begin(), processes.end(), p.ppid,
                                   [](const ProcessInfo &a, pid_t id) { return a.pid < id; });
        if (it == processes.end() || it->pid != p.ppid) continue;
        // A newer process cannot be the original parent (PID reused during scan).
        if (p.start_ticks.empty() || it->start_ticks.empty() || it->state == "Z" || it->state == "X" ||
            strtoull(it->start_ticks.c_str(), nullptr, 10) > strtoull(p.start_ticks.c_str(), nullptr, 10)) continue;
        node.parent = it - processes.begin();
    }

    // Iterative parent walks bound stack usage even on a long, cyclic chain.
    enum Mark { Unseen, Visiting, Done };
    std::vector<Mark> marks(processes.size());
    std::vector<size_t> path;
    for (size_t i = 0; i < processes.size(); ++i) {
        size_t next = i;
        while (next != SIZE_MAX && marks[next] == Unseen) {
            marks[next] = Visiting;
            path.push_back(next);
            next = families[next].parent;
        }
        if (next != SIZE_MAX && marks[next] == Visiting) families[path.back()].parent = SIZE_MAX;
        while (!path.empty()) {
            size_t id = path.back();
            path.pop_back();
            marks[id] = Done;
            parent_first.push_back(id);
            auto &node = families[id];
            if (node.parent == SIZE_MAX) roots.push_back(id);
            else {
                auto &parent = families[node.parent];
                parent.children.push_back(id);
            }
        }
    }
    // Totals include self and all observed descendants, even hidden ones.
    // Never present a partial sum as the total when a sample is unavailable.
    for (auto it = parent_first.rbegin(); it != parent_first.rend(); ++it) {
        const auto &node = families[*it];
        if (node.parent == SIZE_MAX) continue;
        auto &parent = families[node.parent];
        parent.descendants += 1 + node.descendants;
        parent.cpu = parent.cpu < 0 || node.cpu < 0 ? -1 : parent.cpu + node.cpu;
        parent.memory_kb = node.memory_kb > SIZE_MAX - parent.memory_kb ? SIZE_MAX : parent.memory_kb + node.memory_kb;
    }
}

void SystemMonitorWindow::publish_snapshot() {
    uint64_t count;
    if (read(ready_fd_, &count, sizeof(count)) < 0) return;
    pthread_mutex_lock(&lock_);
    auto result = std::move(pending_);
    pthread_mutex_unlock(&lock_);
    // A scan already in flight when kill() succeeded cannot confirm its effect.
    if (!result || result->generation != generation_) return;
    scan_failed_ = !result->complete;
    if (scan_failed_) {
        if (dialog_->is_visible()) finish_action("Cannot verify the process. No signal sent.");
        else if (operation_.signal && monotonic_ms() >= operation_.deadline_ms)
            finish_action("Timed out verifying the process state.");
        update_selection();
        return;
    }
    if (selected_pid_ && result->inspected != selected_pid_) return;
    // Never transfer UI state across an unverified process lifetime.
    size_t old = 0;
    for (size_t i = 0; i < result->processes.size(); ++i) {
        const auto &p = result->processes[i];
        while (old < snapshot_.processes.size() && snapshot_.processes[old].pid < p.pid) ++old;
        if (old == snapshot_.processes.size()) break;
        const auto &prior = snapshot_.processes[old];
        if (prior.pid == p.pid && !p.start_ticks.empty() && prior.start_ticks == p.start_ticks) {
            result->families[i].collapsed = snapshot_.families[old].collapsed;
            result->families[i].job_anchor = snapshot_.families[old].job_anchor && prior.job() == p.job();
        }
    }
    if (selected_pid_ && selected_start_.empty()) {
        selected_pid_ = 0;
        status_ = "Start time unavailable. Selection cleared.";
    }
    snapshot_ = std::move(*result);
    cpu_history_.push_back(snapshot_.stats.cpu_usage_pct);
    cpu_history_.pop_front();
    update_filter();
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

void SystemMonitorWindow::read_system_stats(SystemStats &stats_) {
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

static std::string proc_text(pid_t pid, const char *file, bool link = false, bool *denied = nullptr) {
    char path[64], data[4096];
    snprintf(path, sizeof(path), "/proc/%d/%s", pid, file);
    // Native procfs exposes exe and cwd as text; Linux exposes symlinks.
    auto failure = [&](int error) {
        if (denied) *denied = error == EACCES || error == EPERM;
        errno = error;
        return std::string{};
    };
    ssize_t n = -1;
    if (link) {
        do { n = readlink(path, data, sizeof(data)); } while (n < 0 && errno == EINTR);
        if (n < 0 && errno != EINVAL && errno != ENOSYS) return failure(errno);
    }
    if (n < 0) {
        int fd;
        do { fd = open(path, O_RDONLY | O_CLOEXEC); } while (fd < 0 && errno == EINTR);
        if (fd < 0) return failure(errno);
        do { n = read(fd, data, sizeof(data)); } while (n < 0 && errno == EINTR);
        int error = errno;
        ::close(fd);
        if (n < 0) return failure(error);
    }
    if (link && n == sizeof(data)) return failure(ENAMETOOLONG);
    if (n <= 0) return {};
    while (n && (data[n-1] == '\0' || data[n-1] == '\n' || data[n-1] == '\r')) --n;
    std::string value(data, n);
    if (strcmp(file, "status") != 0)
        for (auto &ch : value) if (static_cast<unsigned char>(ch) < 32) ch = ' ';
    return value;
}

static bool read_status(pid_t pid, ProcessInfo &p) {
    auto status = proc_text(pid, "status");
    if (status.empty()) return false;
    char *save = nullptr;
    for (char *line = strtok_r(status.data(), "\n", &save); line; line = strtok_r(nullptr, "\n", &save)) {
        char *value = strchr(line, ':');
        if (!value) continue;
        *value++ = 0;
        value += strspn(value, " \t");
        if (!*value) continue;
        if (!strcmp(line, "Name")) p.name = value;
        else if (!strcmp(line, "State")) p.state.assign(1, *value);
        else if (isdigit(static_cast<unsigned char>(*value))) {
            if (!strcmp(line, "Pid") || !strcmp(line, "PPid") || !strcmp(line, "PGid") || !strcmp(line, "Sid")) {
                char *end;
                long id = strtol(value, &end, 10);
                if (*end || id < 0 || id > INT32_MAX) continue;
                if (!strcmp(line, "Pid")) p.pid = id;
                else if (!strcmp(line, "PPid")) p.ppid = id;
                else if (!strcmp(line, "PGid")) p.pgid = id;
                else p.sid = id;
            } else if (!strcmp(line, "Uid")) {
                p.uid.assign(value, strspn(value, "0123456789"));
                p.credentials = value;
            }
            else if (!strcmp(line, "Threads")) p.threads = atoi(value);
            else if (!strcmp(line, "VmRSS") || (!strcmp(line, "VmSize") && p.mem_kb == SIZE_MAX))
                p.mem_kb = strtoul(value, nullptr, 10);
        }
    }
    return p.pid == pid;
}

static void read_stat(pid_t pid, ProcessInfo &p) {
    // Field 22 follows the parenthesized comm, which may itself contain ')' or spaces.
    auto stat = proc_text(pid, "stat");
    auto end = stat.rfind(')');
    auto prefix = std::to_string(pid) + " (";
    if (end == std::string::npos || end < prefix.size() || stat.find(prefix) != 0 || stat[end + 1] != ' ') return;
    char *save = nullptr;
    char *field = strtok_r(stat.data() + end + 1, " ", &save);
    uint64_t ticks = 0;
    // Commit the entire sample only once the start time has been validated.
    char state = '?';
    long ids[5]{}; // PPID, PGID, SID, tty_nr, TPGID
    for (int i = 3; field && i <= 22; ++i, field = strtok_r(nullptr, " ", &save)) {
        if (i == 3) {
            if (field[1]) return;
            state = field[0];
        } else if (i <= 8) {
            char *tail;
            long id = strtol(field, &tail, 10);
            if (*tail || id < (i == 7 ? INT32_MIN : -1) || id > (i == 7 ? long(UINT32_MAX) : INT32_MAX)) return;
            ids[i - 4] = id;
        }
        if (i != 14 && i != 15 && i != 22) continue;
        uint64_t value = 0;
        for (const char *digit = field; *digit; ++digit) {
            unsigned d = *digit - '0';
            if (d > 9 || value > (UINT64_MAX - d) / 10) return;
            value = value * 10 + d;
        }
        if (i == 22) {
            p.pid = pid;
            if (p.name.empty()) p.name = stat.substr(prefix.size(), end - prefix.size());
            p.state.assign(1, state);
            p.ppid = ids[0];
            p.pgid = ids[1];
            p.sid = ids[2];
            p.tty = static_cast<uint32_t>(ids[3]);
            p.tpgid = ids[4];
            p.start_ticks = field;
            p.cpu_ticks = ticks;
            p.sampled_ms = monotonic_ms();
            return;
        }
        if (value > UINT64_MAX - ticks) return;
        ticks += value;
    }
}

static bool is_pts(uint32_t tty) {
    return (tty >> 8) == 136;
}

static pid_t pts_foreground(uint32_t tty) {
    auto path = "/dev/pts/" + std::to_string(tty & 255);
    int fd = open(path.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0) return -1;
    pid_t group = tcgetpgrp(fd);
    ::close(fd);
    return group;
}

void SystemMonitorWindow::scan_processes(Snapshot &result) {
    DIR *dir = opendir("/proc");
    if (!dir) return;
    std::vector<pid_t> ids;
    while (!stopping_) {
        errno = 0;
        auto *entry = readdir(dir);
        if (!entry) {
            if (errno == EINTR) continue;
            result.complete = errno == 0;
            break;
        }
        if (!isdigit(static_cast<unsigned char>(entry->d_name[0]))) continue;
        char *end;
        long id = strtol(entry->d_name, &end, 10);
        if (!*end && id > 0 && id <= INT32_MAX) ids.push_back(id);
    }
    closedir(dir);
    if (!result.complete || stopping_) return;

    // The directory is indexed over a changing process table. Deduplicate and
    // explicitly probe the selection even if it moved past the enumeration.
    result.inspected = selected_pid_.load();
    if (result.inspected) ids.push_back(result.inspected);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    std::map<uint32_t, pid_t> foreground;
    for (auto pid : ids) {
        if (stopping_) return;
        ProcessInfo p;
        ProcessInfo before;
        if (pid == result.inspected) read_stat(pid, before);
        if (!read_status(pid, p)) {
            // Retain inaccessible entries without trusting them for signals.
            if (p.pid) continue;
            char path[48];
            snprintf(path, sizeof(path), "/proc/%d", pid);
            struct stat info{};
            if (stat(path, &info) != 0 && errno != EACCES && errno != EPERM) {
                // A failed procfs lookup alone does not establish that the target exited.
                if (pid != result.inspected || (kill(pid, 0) < 0 && errno == ESRCH)) continue;
            }
            p = ProcessInfo{};
            p.pid = pid;
            p.name = proc_text(pid, "comm");
        }
        if (pid == result.inspected) {
            p.command = proc_text(pid, "cmdline", false, &p.command_denied);
            p.executable = proc_text(pid, "exe", true, &p.executable_denied);
            p.cwd = proc_text(pid, "cwd", true, &p.cwd_denied);
            p.details_loaded = true;
        }
        read_stat(pid, p);
        // A zombie can still have a procfs entry even when kill(pid, 0) fails.
        if (p.start_ticks.empty() && p.state != "Z" && p.state != "X" &&
            kill(pid, 0) < 0 && errno == ESRCH) continue;
        if (pid == result.inspected) {
            // Never combine credentials or paths from different PID owners.
            if (before.start_ticks != p.start_ticks) {
                p = ProcessInfo{};
                read_stat(pid, p);
                if (!p.pid) continue;
            }
        }
        // When procfs lacks a foreground ID, sample each slave once per scan
        // so all pipeline members see the same foreground group after fg/bg.
        if (p.tpgid == -1 && is_pts(p.tty)) {
            auto [it, inserted] = foreground.try_emplace(p.tty, -1);
            if (inserted) it->second = pts_foreground(p.tty);
            p.tpgid = it->second;
        }
        result.jobs[p.job()].push_back(result.processes.size());
        if (p.state == "R") ++result.stats.running_tasks;
        result.processes.push_back(std::move(p));
    }
    result.stats.total_tasks = result.processes.size();
}

const ProcessInfo *SystemMonitorWindow::selection() const {
    int index = processes_->selected();
    if (index < 0 || index >= static_cast<int>(filtered_processes_.size())) return nullptr;
    auto *p = &snapshot_.processes[filtered_processes_[index]];
    return p->pid == selected_pid_ && p->start_ticks == selected_start_ ? p : nullptr;
}

static const char *restriction(const ProcessInfo &p) {
    if (p.state == "Z") return "Zombie: exited, waiting for the parent to collect its status.";
    if (p.state == "X") return "Process has exited.";
    if (p.start_ticks.empty()) return "Start time unavailable. Cannot verify process identity.";
    if (p.pid <= 1 || p.pid == getpid()) return "Protected process.";
    if (!p.uid.empty() && geteuid() != 0 && p.uid != std::to_string(geteuid()))
        return "Permission denied: process belongs to another user.";
    if (!p.details_loaded) return "Loading process details…";
    if (p.ppid < 0 || p.name.empty() || p.uid.empty() || p.executable.empty() ||
        (p.state != "R" && p.state != "S" && p.state != "D" && p.state != "T"))
        return "Cannot verify process identity or state.";
    return nullptr;
}

static bool allowed(const ProcessInfo &p, int signal) {
    if (restriction(p)) return false;
    switch (signal) {
    case SIGSTOP:
    case SIGTERM: return p.state != "T";
    case SIGCONT: return p.state == "T";
    case SIGKILL: return true;
    default: return false;
    }
}

static bool same_process(const ProcessInfo &a, const ProcessInfo &b) {
    return a.pid > 1 && a.pid == b.pid && !a.start_ticks.empty() && a.start_ticks == b.start_ticks &&
           a.ppid == b.ppid && a.job() == b.job() &&
           a.credentials == b.credentials && a.name == b.name && a.executable == b.executable;
}

static const char *action_name(int signal) {
    switch (signal) {
    case SIGSTOP: return "Stop";
    case SIGCONT: return "Resume";
    case SIGTERM: return "Terminate";
    default: return "Force Quit";
    }
}

void SystemMonitorWindow::update_selection() {
    auto *p = selection();
    bool ready = p && !operation_.signal && !scan_failed_;
    const auto *node = p ? &snapshot_.families[filtered_processes_[processes_->selected()]] : nullptr;
    bool tree = view_->selected() == 1;
    bool sessions = view_->selected() == 2;
    bool has_parent = tree && node && node->parent != SIZE_MAX &&
                      (!sid_prefix_ || snapshot_.processes[node->parent].sid == p->sid);
    parent_->set_text(!sessions ? "Parent" : !sid_prefix_ ? "Only SID" : "All sessions");
    parent_->set_enabled(!dialog_->is_visible() && (has_parent ||
                         (sessions && (sid_prefix_ || (p && p->sid > 0)))));
    bool can_fold = node && !text_filter_ && ((tree && node->branch_size) ||
                    (sessions && p->has_job() && !p->start_ticks.empty() && snapshot_.jobs.at(p->job()).size() > 1));
    branch_->set_enabled(can_fold && !dialog_->is_visible());
    branch_->set_text(can_fold && !(sessions ? node->job_anchor : node->collapsed) ? "Collapse" : "Expand");
    stop_->set_enabled(ready && allowed(*p, SIGSTOP));
    resume_->set_enabled(ready && allowed(*p, SIGCONT));
    terminate_->set_enabled(ready && allowed(*p, SIGTERM));
    force_->set_enabled(ready && allowed(*p, SIGKILL));
    update();
}

void SystemMonitorWindow::select_parent() {
    if (view_->selected() != 1 || dialog_->is_visible() || !selection()) return;
    size_t id = filtered_processes_[processes_->selected()];
    size_t parent = snapshot_.families[id].parent;
    if (parent == SIZE_MAX) return;
    auto row = std::find(filtered_processes_.begin(), filtered_processes_.end(), parent);
    if (row == filtered_processes_.end()) return;
    processes_->set_selected(row - filtered_processes_.begin(), true);
    processes_->set_focus();
}

void SystemMonitorWindow::navigate_tree(int direction) {
    auto *p = selection();
    if (dialog_->is_visible() || !p) return;
    size_t row = processes_->selected();
    auto &node = snapshot_.families[filtered_processes_[row]];
    if (view_->selected() == 2) {
        if (text_filter_ || !p->has_job() || p->start_ticks.empty() || snapshot_.jobs.at(p->job()).size() < 2) return;
        node.job_anchor = direction == 0 ? !node.job_anchor : direction < 0;
        update_filter();
        return;
    }
    if (view_->selected() != 1) return;
    if (!text_filter_ && node.branch_size &&
        (direction == 0 || (direction > 0) == node.collapsed)) {
        node.collapsed = !node.collapsed;
        update_filter();
    } else if (direction < 0) {
        select_parent();
    } else if (direction > 0 && row + 1 < filtered_processes_.size() &&
               snapshot_.families[filtered_processes_[row + 1]].parent == filtered_processes_[row]) {
        processes_->set_selected(row + 1, true);
    }
}

static std::string format_cpu(double value) {
    if (value < 0) return "—";
    char cpu[32];
    snprintf(cpu, sizeof(cpu), "%.1f%%", value);
    return cpu;
}

static std::string state_label(const ProcessInfo &p) {
    if (p.state == "T") return "Stopped (T)";
    if (p.state == "Z") return "Zombie (Z)";
    if (p.state == "X") return "Dead (X)";
    return p.state;
}

static std::string job_label(const ProcessInfo &p) {
    if (!p.has_job()) return "Session unavailable";
    std::string tty = p.start_ticks.empty() ? "TTY unknown" : !p.tty ? "No TTY" : is_pts(p.tty) ? "pts/" + std::to_string(p.tty & 255)
                                                       : "TTY " + std::to_string(p.tty);
    auto label = "SID " + std::to_string(p.sid) + "  ·  " + tty + "  ·  PGID " + std::to_string(p.pgid);
    if (p.tty) {
        if (p.tpgid <= 0 || p.pgid <= 0) label += "  ·  FG unknown";
        else label += p.tpgid == p.pgid ? "  ·  Foreground" : "  ·  Background";
    }
    return label;
}

void SystemMonitorWindow::update_filter() {
    filtered_processes_.clear();
    const bool tree = view_->selected() == 1;
    const bool sessions = view_->selected() == 2;
    const auto &items = snapshot_.processes;
    auto &families = snapshot_.families;
    enum Visibility { Hidden, Ancestor, Match };
    std::vector<Visibility> visible(items.size(), Hidden);
    auto query = search_->text();
    auto lower = [](unsigned char ch) { return static_cast<char>(tolower(ch)); };
    std::transform(query.begin(), query.end(), query.begin(), lower);
    // Consume only the leading qualifier. A plain substring ("SID 1") would
    // also match SID 10, and would disable folding for the entire session.
    sid_prefix_ = 0;
    pid_t sid = -1;
    if (query.compare(0, 4, "sid:") == 0) {
        auto end = query.find(' ', 4);
        auto value = query.substr(4, end - 4);
        if (!value.empty() && value.find_first_not_of("0123456789") == std::string::npos) {
            long id = strtol(value.c_str(), nullptr, 10);
            if (id > 0 && id <= INT32_MAX) {
                sid = id;
                sid_prefix_ = std::min(query.size(), query.find_first_not_of(' ', end));
                query.erase(0, sid_prefix_);
            }
        }
    }
    text_filter_ = !query.empty();
    bool found = false, identity_changed = false;
    for (size_t i = 0; i < items.size(); ++i) {
        const auto &p = items[i];
        if (p.pid == selected_pid_) {
            found = p.start_ticks == selected_start_;
            identity_changed = !found;
            if (found && tree && query.empty() && (sid < 0 || sid == p.sid)) {
                for (size_t id = families[i].parent; id != SIZE_MAX; id = families[id].parent) {
                    if (sid >= 0 && items[id].sid != sid) break;
                    families[id].collapsed = false;
                }
            }
        }
        if (sid >= 0 && sid != p.sid) continue;
        if (!query.empty()) {
            auto fields = p.name + "  PID " + std::to_string(p.pid) + "  " + state_label(p) + "  " + job_label(p);
            std::transform(fields.begin(), fields.end(), fields.begin(), lower);
            if (fields.find(query) == std::string::npos) continue;
        }
        visible[i] = Match;
        if (!tree && !sessions) filtered_processes_.push_back(i);
    }
    if (!found && selected_pid_) {
        selected_pid_ = 0;
        selected_start_.clear();
        if (identity_changed) finish_action("Cannot verify process identity. Selection cleared.");
        else if (!operation_.signal) status_ = "The selected process disappeared.";
    }
    int key = sort_->selected();
    auto before = [&](size_t lhs, size_t rhs) {
        const auto *a = &items[lhs], *b = &items[rhs];
        if (key == 1) {
            int order = strcasecmp(a->name.c_str(), b->name.c_str());
            if (order) return order < 0;
        } else if (key == 2 && a->mem_kb != b->mem_kb) {
            return a->mem_kb != SIZE_MAX && (b->mem_kb == SIZE_MAX || a->mem_kb > b->mem_kb);
        } else if (key == 3 && a->threads != b->threads) return a->threads > b->threads;
        else if (key == 4 && a->cpu_percent != b->cpu_percent) return a->cpu_percent > b->cpu_percent;
        return a->pid < b->pid;
    };
    if (sessions) {
        // Sort within a job, never interleave unrelated pipelines. No leader
        // needs to survive for its session or process group to remain visible.
        for (const auto &job : snapshot_.jobs) {
            size_t start = filtered_processes_.size();
            size_t anchor = SIZE_MAX;
            bool selected_member = false;
            for (auto id : job.second) {
                if (!visible[id]) continue;
                if (items[id].pid == selected_pid_) selected_member = true;
                if (families[id].job_anchor) anchor = id;
                filtered_processes_.push_back(id);
            }
            // A different member may have been selected via search or the tree.
            if (anchor != SIZE_MAX && (job.second.size() == 1 || (selected_member && items[anchor].pid != selected_pid_))) {
                families[anchor].job_anchor = false;
            } else if (anchor != SIZE_MAX && !text_filter_) {
                filtered_processes_.resize(start);
                filtered_processes_.push_back(anchor);
            }
            if (key) std::sort(filtered_processes_.begin() + start, filtered_processes_.end(), before);
        }
    } else if (!tree) {
        if (key) std::sort(filtered_processes_.begin(), filtered_processes_.end(), before);
    } else {
        // Re-root at session boundaries without changing the true parent or
        // family totals shown in the details panel.
        for (auto &node : families) node.branch_size = 0;
        const auto &order = snapshot_.parent_first;
        for (auto it = order.rbegin(); it != order.rend(); ++it) {
            size_t parent = families[*it].parent;
            if (!visible[*it] || parent == SIZE_MAX || (sid >= 0 && items[parent].sid != sid)) continue;
            if (!visible[parent]) visible[parent] = Ancestor;
            families[parent].branch_size += 1 + families[*it].branch_size;
        }
        // Depth-first projection: sort only siblings, keeping each family together.
        std::vector<size_t> stack;
        auto push = [&](const std::vector<size_t> &siblings) {
            size_t start = stack.size();
            for (auto id : siblings) if (visible[id]) stack.push_back(id);
            std::sort(stack.begin() + start, stack.end(), [&](size_t a, size_t b) { return before(b, a); });
        };
        if (sid < 0) push(snapshot_.roots);
        else {
            std::vector<size_t> roots;
            for (auto id : snapshot_.parent_first) {
                auto parent = families[id].parent;
                if (visible[id] && (parent == SIZE_MAX || items[parent].sid != sid)) roots.push_back(id);
            }
            push(roots);
        }
        while (!stack.empty()) {
            size_t id = stack.back();
            stack.pop_back();
            auto parent = families[id].parent;
            families[id].depth = parent == SIZE_MAX || !visible[parent] ? 0 : families[parent].depth + 1;
            filtered_processes_.push_back(id);
            if (!families[id].collapsed || !query.empty()) push(families[id].children);
        }
    }
    int index = -1;
    std::vector<ListEntry> rows;
    for (auto id : filtered_processes_) {
        const auto *p = &items[id];
        if (p->pid == selected_pid_) index = rows.size();
        auto memory = p->mem_kb == SIZE_MAX ? "—" : format_kb(p->mem_kb);
        auto threads = p->threads < 0 ? "—" : std::to_string(p->threads);
        std::string title = p->name.empty() ? "Unavailable" : p->name;
        if (sessions) {
            auto count = snapshot_.jobs.at(p->job()).size();
            if (p->has_job() && count > 1 && !text_filter_ && !p->start_ticks.empty())
                title = (families[id].job_anchor ? "[+] " : "[-] ") + title + "  ·  " + std::to_string(count) + " members";
            title += "   |   " + job_label(*p);
        } else if (tree) {
            const auto &node = families[id];
            std::string prefix(std::min<size_t>(node.depth, 12) * 4, ' ');
            if (node.depth > 12) prefix += "[" + std::to_string(node.depth) + "] ";
            if (!node.branch_size) prefix += "·  ";
            else if (query.empty()) prefix += node.collapsed ? "[+]  " : "[-]  ";
            else prefix += "›  ";
            title = prefix + title;
            if (!query.empty()) title += visible[id] == Match ? "   ·   Match" : "   ·   Ancestor";
            if (node.branch_size) title += "   ·   " + std::to_string(node.branch_size) + " descendants";
            if (node.parent == SIZE_MAX && p->ppid > 0) title += "   ·   Parent unavailable";
        }
        rows.push_back({title,
                        "PID " + std::to_string(p->pid) + "   ·   " + state_label(*p) + "   ·   " +
                        "CPU " + format_cpu(p->cpu_percent) + "   ·   " + memory + "   ·   " + threads + " threads", {}});
    }
    processes_->set_entries(std::move(rows), true);
    if (index != processes_->selected()) processes_->set_selected(index, false);
    if (operation_.signal) observe_action();
    update_selection();
}

void SystemMonitorWindow::kill_selected_process() {
    request_action(SIGTERM);
}

void SystemMonitorWindow::request_action(int signal) {
    auto *item = selection();
    if (!item || scan_failed_ || operation_.signal || !allowed(*item, signal)) return;
    if (signal == SIGSTOP || signal == SIGCONT) return send_action(*item, signal);

    operation_ = {*item, signal, 0};
    status_.clear();
    update_selection();
    std::string action = action_name(signal);
    dialog_->present(action + " PID " + std::to_string(item->pid) + "?",
                     item->name + (signal == SIGKILL ? "\nKill only this PID. Unsaved work will be lost." :
                                                       "\nSend SIGTERM to this process only."),
                     action, [this, target = *item, signal] { send_action(target, signal); });
}

void SystemMonitorWindow::send_action(const ProcessInfo &target, int signal) {
    auto *current = selection();
    if (!current || scan_failed_ || !same_process(target, *current) || !allowed(*current, signal)) {
        finish_action("Selection changed. No signal sent.");
        update_selection();
        return;
    }
    ProcessInfo live;
    live.executable = proc_text(target.pid, "exe", true);
    live.details_loaded = true;
    errno = 0;
    bool has_status = read_status(target.pid, live);
    // Check both procfs samples. A reparent or job transition between them
    // must not be hidden by stat overwriting the earlier status fields.
    if (has_status && ((live.ppid >= 0 && live.ppid != target.ppid) ||
                       (live.sid >= 0 && live.sid != target.sid) ||
                       (live.pgid >= 0 && live.pgid != target.pgid))) {
        finish_action("Process parent or job changed. No signal sent.");
        update_selection();
        refresh_data();
        return;
    }
    if (has_status) read_stat(target.pid, live);
    if (!has_status) {
        if (errno == EACCES || errno == EPERM) status_ = "Permission denied reading process status.";
        else if (errno == ESRCH || errno == ENOENT || live.state == "Z" || live.state == "X")
            status_ = "Process disappeared. No signal sent.";
        else status_ = "Cannot verify process. No signal sent.";
    } else if (auto reason = restriction(live)) {
        status_ = reason;
    } else if (!same_process(target, live) || !allowed(live, signal)) {
        status_ = "Process identity or state changed. No signal sent.";
    } else if (kill(target.pid, signal) != 0) {
        if (errno == EPERM || errno == EACCES) status_ = "Permission denied sending signal.";
        else if (errno == ESRCH) status_ = "Process disappeared. No signal sent.";
        else status_ = std::string("Signal failed: ") + strerror(errno);
    } else {
        ++generation_;
        operation_ = {target, signal, monotonic_ms() + 5000};
        status_ = std::string(action_name(signal)) + " requested for PID " + std::to_string(target.pid) + "…";
    }
    update_selection();
    refresh_data();
}

void SystemMonitorWindow::finish_action(std::string message) {
    status_ = std::move(message);
    operation_ = {};
    if (dialog_->is_visible()) dialog_->dismiss();
}

void SystemMonitorWindow::observe_action() {
    auto *p = selection();
    int signal = operation_.signal;
    bool sent = operation_.deadline_ms != 0;
    auto label = "PID " + std::to_string(operation_.target.pid);
    if (!p) {
        if (selected_pid_) finish_action("Selection hidden. Operation tracking canceled.");
        else if (sent && (signal == SIGTERM || signal == SIGKILL)) finish_action(label + " exited.");
        else finish_action(label + " disappeared. Operation canceled.");
    } else if (sent && (signal == SIGTERM || signal == SIGKILL) && (p->state == "Z" || p->state == "X")) {
        finish_action(label + " exited (" + state_label(*p) + ").");
    } else if (auto reason = restriction(*p)) {
        finish_action(reason);
    } else if (!same_process(operation_.target, *p)) {
        finish_action("Process identity changed. Operation canceled.");
    } else if (!sent) {
        if (!allowed(*p, signal)) finish_action("Process state changed. No signal sent.");
    } else if (signal == SIGSTOP && p->state == "T") {
        finish_action(label + " stopped.");
    } else if (signal == SIGCONT && p->state != "T") {
        finish_action(label + " resumed.");
    } else if (monotonic_ms() >= operation_.deadline_ms) {
        finish_action(std::string(action_name(signal)) + " timed out for " + label +
                      (signal == SIGTERM ? ". You can use Force Quit." : "."));
    }
}

void SystemMonitorWindow::on_resize(ResizeEvent &event) {
    Window::on_resize(event);
    int pad = ui_px(14), gap = ThemeManager::instance().spacing(), row = ThemeManager::instance().control_height();
    dashboard_ = {pad, pad, width() - 2 * pad, std::min(ui_px(116), height() / 3)};
    int y = dashboard_.bottom() + gap, button = ui_px(89);
    int available = width() - 2 * pad;
    bool stacked = available < ui_px(820);
    bool narrow = available < ui_px(460);
    int view_width = narrow ? available : ui_px(216);
    int sort_width = stacked ? available : ui_px(342);
    int search_width = available - button - view_width - 2 * gap - (stacked ? 0 : sort_width + gap);
    if (narrow) search_width = available - button - gap;
    search_->set_bounds({pad, y, std::max(1, search_width), row});
    view_->set_bounds({narrow ? pad : pad + search_width + gap, narrow ? y + row + gap : y, view_width, row});
    refresh_->set_bounds({width() - pad - button, y, button, row});
    if (narrow) y += row + gap;
    sort_->set_bounds({stacked ? pad : pad + search_width + view_width + 2 * gap,
                       stacked ? y + row + gap : y, sort_width, row});
    y += (row + gap) * (stacked ? 2 : 1);
    int auto_width = ui_px(122), reset_width = ui_px(96);
    int interval_width = narrow ? available : std::min(ui_px(280), available - auto_width - reset_width - 2 * gap);
    interval_->set_bounds({pad, y, interval_width, row});
    if (narrow) y += row + gap;
    int pause_x = narrow ? pad : pad + interval_width + gap;
    pause_->set_bounds({pause_x, y, auto_width, row});
    defaults_->set_bounds({width() - pad - reset_width, y, reset_width, row});
    y += row + gap;
    status_rect_ = {pad, height() - ui_px(28), width() - 2 * pad, ui_px(24)};
    bool wrap = available < ui_px(440);
    int columns = wrap ? 2 : 4;
    int action_width = std::min(ui_px(116), (available + gap) / columns - gap);
    int action_y = status_rect_.y - (wrap ? 2 : 1) * (row + gap);
    int action_x = width() - pad - columns * (action_width + gap) + gap;
    int i = 0;
    for (auto &control : {stop_, resume_, terminate_, force_}) {
        control->set_bounds({action_x + (i % columns) * (action_width + gap),
                             action_y + (i / columns) * (row + gap), action_width, row});
        ++i;
    }
    int navigation_width = (action_x - pad - 2 * gap) / 2;
    for (auto &control : {parent_, branch_}) {
        control->set_visible(navigation_width >= ui_px(90));
        if (control->is_visible()) {
            int w = std::min(navigation_width, ui_px(116));
            control->set_bounds({pad + (control == parent_ ? 0 : w + gap), action_y, w, row});
        }
    }
    int panel = std::clamp(action_y - y - row - 3 * gap, 0, ui_px(150));
    details_ = {pad, action_y - gap - panel, available, panel};
    processes_->set_bounds({pad, y, available, std::max(1, details_.y - y - gap)});
    dialog_->arrange({0, 0, width(), height()});
}

void SystemMonitorWindow::on_paint(Painter &painter) {
    Window::on_paint(painter);
    const auto &stats_ = snapshot_.stats;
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
    if (!details_.is_empty()) {
        painter.fill_rounded_rect(details_, theme.corner_radius_card(), theme.surface());
        painter.draw_rounded_rect(details_, theme.corner_radius_card(), theme.surface_border());
        painter.push_clip(details_);
        Rect line{details_.x + gap, details_.y + gap, details_.width - 2 * gap, ui_px(22)};
        if (scan_failed_) {
            painter.draw_text(details_, "Process details unavailable. Retrying…", text,
                              theme.text_secondary(), TextAlignment::Center);
        } else if (auto *p = selection()) {
            const auto &family = snapshot_.families[filtered_processes_[processes_->selected()]];
            auto parent = p->ppid < 0 ? "—" : std::to_string(p->ppid);
            if (family.parent != SIZE_MAX) {
                const auto &name = snapshot_.processes[family.parent].name;
                if (!name.empty()) parent += " (" + name + ")";
            } else if (p->ppid > 0) parent += " (unavailable)";
            auto summary = (p->name.empty() ? "Unavailable" : p->name) + "   ·   PID " + std::to_string(p->pid) +
                "   ·   Parent " + parent +
                "   ·   UID " + (p->uid.empty() ? "—" : p->uid) + "   ·   State " + state_label(*p);
            painter.draw_text(line, summary, text, theme.text_primary());
            line.y += line.height;
            auto job = job_label(*p);
            if (p->has_job()) {
                auto members = snapshot_.jobs.at(p->job()).size();
                if (members > 1) job += "  ·  " + std::to_string(members) + " members";
            }
            if (!p->start_ticks.empty()) {
                job += "  ·  TPGID " + std::to_string(p->tpgid) + "  ·  Start " + p->start_ticks + " ticks";
            }
            painter.draw_text(line, job, caption, theme.text_primary());
            auto usage = [&](double cpu, size_t kb) {
                return "CPU " + format_cpu(cpu) + "  ·  " + (kb == SIZE_MAX ? "—" : format_kb(kb));
            };
            line.y += line.height;
            painter.draw_text(line, "Family (self + " + std::to_string(family.descendants) + "):  " +
                              usage(family.cpu, family.memory_kb) + "      |      Process:  " +
                              usage(p->cpu_percent, p->mem_kb) + "  ·  Threads " +
                              (p->threads < 0 ? "—" : std::to_string(p->threads)), caption, theme.text_primary());
            auto field = [&](const char *label, const std::string &value, bool denied) {
                line.y += line.height;
                painter.draw_text(line, label, caption, theme.text_secondary());
                Rect content{line.x + ui_px(112), line.y, line.width - ui_px(112), line.height};
                painter.draw_text(content, p->start_ticks.empty() ? "Unavailable" :
                                  !p->details_loaded ? "Loading…" : denied ? "Permission denied" :
                                  value.empty() ? "Unavailable" : value,
                                  caption, theme.text_primary());
            };
            field("Command", p->command, p->command_denied);
            field("Executable", p->executable, p->executable_denied);
            field("Working directory", p->cwd, p->cwd_denied);
        } else {
            painter.draw_text(details_, selected_pid_ ? "Selected process hidden by filter" :
                              "Select a process to see details", text, theme.text_secondary(), TextAlignment::Center);
        }
        painter.pop_clip();
    }
    auto message = status_.empty() ? profile_notice_ : status_;
    if (scan_failed_) message = "Cannot read /proc. Retrying… " + message;
    if (message.empty() && selection()) {
        if (auto reason = restriction(*selection())) message = reason;
    }
    if (message.empty()) message = snapshot_.complete ?
        std::to_string(filtered_processes_.size()) + " processes shown  ·  CPU: 100% per core" +
        (view_->selected() == 2 ? "  ·  sid:42 to filter  ·  Enter: toggle process group" :
         view_->selected() == 1 ? (!text_filter_ ? "  ·  Enter: toggle branch  ·  Left / Right: navigate" :
                                                      "  ·  Matches and ancestors") : "") : "Reading processes…";
    painter.draw_text(status_rect_, message, caption, theme.text_secondary());
}

void SystemMonitorWindow::on_key_down(KeyEvent &event) {
    if (processes_->is_focused() && view_->selected() != 0 && (event.keysym() == XK_Left || event.keysym() == XK_Right)) {
        navigate_tree(event.keysym() == XK_Left ? -1 : 1);
        event.accept();
    } else if (event.keysym() == XK_F5) refresh_data();
    else if (event.keysym() == XK_Delete && !dialog_->is_visible()) kill_selected_process();
    else if (event.modifiers().ctrl && event.keysym() == XK_f) search_->set_focus();
}

} // namespace SzpontMon
