#pragma once

#include "StartupSchedule.hpp"
#include <map>
#include <chrono>

namespace SzpontDesktop {
// Only schedules belong here. Commands and Hidden always come from the
// destination's XDG catalog. Keep overrides for temporarily absent apps.
struct AutostartProfile {
    static constexpr auto filename = ".szpont-schedule";
    static constexpr std::string_view header = "SzpontSchedule/1\n";
    static constexpr size_t capacity = 1024;
    std::map<std::string, StartupSchedule> rows;

    static bool valid_id(std::string_view id) {
        if (id.empty() || id.size() > 247 || id == "." || id == "..") return false;
        for (unsigned char c : id) if (c < 32 || c == 127 || c == '/') return false;
        return true;
    }

    std::string encode() const {
        if (rows.size() > capacity) return {};
        std::string data(header);
        for (const auto &[id, schedule] : rows) {
            if (!valid_id(id) || !schedule.valid()) return {};
            data += schedule.encode() + '\t' + id + '\n';
        }
        return data + std::to_string(rows.size()) + '\n';
    }

    bool parse(std::string_view data) {
        if (data.size() > capacity * 256 + 64 || data.substr(0, header.size()) != header) return false;
        data.remove_prefix(header.size());
        decltype(rows) parsed;
        while (!data.empty()) {
            auto end = data.find('\n');
            if (end == data.npos) return false;
            auto line = data.substr(0, end);
            data.remove_prefix(end + 1);
            if (data.empty()) {
                if (line != std::to_string(parsed.size())) return false;
                rows.swap(parsed);
                return true;
            }
            auto tab = line.find('\t');
            StartupSchedule schedule;
            if (tab == line.npos || !schedule.parse(line.substr(0, tab)) || parsed.size() >= capacity ||
                !valid_id(line.substr(tab + 1)) || !parsed.emplace(line.substr(tab + 1), schedule).second) return false;
        }
        return false;
    }
};

// Explicit order is a barrier; delays are minimum offsets from the same
// monotonic epoch, not sleeps added to the preceding launch.
struct AutostartTimeline {
    using Clock = std::chrono::steady_clock;
    Clock::time_point epoch{};
    size_t cursor{};

    void restart() {
        if (epoch == Clock::time_point{}) epoch = Clock::now();
        cursor = 0;
    }

    int remaining(StartupSchedule schedule) const {
        auto due = epoch + std::chrono::seconds(schedule.delay);
        auto now = Clock::now();
        return now >= due ? 0 : int(std::chrono::ceil<std::chrono::milliseconds>(due - now).count());
    }

    static bool earlier(StartupSchedule a, std::string_view left, StartupSchedule b, std::string_view right) {
        if (a.order != b.order) return a.order < b.order;
        if (a.delay != b.delay) return a.delay < b.delay;
        return left < right;
    }
};
}
