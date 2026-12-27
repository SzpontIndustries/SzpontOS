#pragma once
#include <string>
#include <string_view>

namespace SzpontDesktop {
struct StartupSchedule {
    static constexpr int max_order = 99, max_delay = 120;
    int order{50}, delay{};

    bool operator==(StartupSchedule other) const { return order == other.order && delay == other.delay; }
    bool valid() const { return order >= 0 && order <= max_order && delay >= 0 && delay <= max_delay; }
    std::string encode() const { return std::to_string(order) + ":" + std::to_string(delay); }
    bool parse(std::string_view text) {
        auto sep = text.find(':');
        if (sep == text.npos || !sep || sep + 1 == text.size() || text.size() > 6) return false;
        StartupSchedule result{0, 0};
        for (size_t i = 0; i < text.size(); ++i) {
            if (i == sep) continue;
            if (text[i] < '0' || text[i] > '9') return false;
            int &value = i < sep ? result.order : result.delay;
            value = value * 10 + (text[i] - '0');
        }
        if (!result.valid()) return false;
        *this = result;
        return true;
    }
};

struct StartupPreference {
    bool enabled{};
    StartupSchedule schedule;
    bool operator==(StartupPreference other) const { return enabled == other.enabled && schedule == other.schedule; }
    bool operator!=(StartupPreference other) const { return !(*this == other); }
};
}
