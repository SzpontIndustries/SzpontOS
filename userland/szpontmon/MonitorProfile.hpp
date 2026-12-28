#pragma once

#include <SzpontUI/Theme/ProfileIO.hpp>
#include <algorithm>

namespace SzpontMon {

// The order of these values is also the order of the segmented controls.
struct MonitorProfile {
    static constexpr const char *name = "monitor";
    static constexpr std::array<const char *, 3> views{"list", "tree", "sessions"};
    static constexpr std::array<const char *, 5> sorts{"pid", "name", "memory", "threads", "cpu"};
    static constexpr std::array<int, 4> intervals{500, 1000, 2000, 5000};

    int view{}, sort{}, interval_ms{1000};

    bool operator==(const MonitorProfile &other) const {
        return view == other.view && sort == other.sort && interval_ms == other.interval_ms;
    }

    int interval_index() const {
        return std::find(intervals.begin(), intervals.end(), interval_ms) - intervals.begin();
    }

    bool valid() const {
        return size_t(view) < views.size() && size_t(sort) < sorts.size() &&
               size_t(interval_index()) < intervals.size();
    }

    static bool decode(const SzpontUI::ProfileIO::Entries &entries, MonitorProfile &out) {
        auto value = [&](const char *key) {
            auto it = entries.find(key);
            return it == entries.end() ? std::string{} : it->second;
        };
        MonitorProfile p;
        if (entries.size() != 4 || value("Monitor.Version") != "1" ||
            !SzpontUI::ProfileIO::integer(value("Monitor.IntervalMs"), intervals.front(),
                                          intervals.back(), p.interval_ms)) return false;
        p.view = std::find(views.begin(), views.end(), value("Monitor.View")) - views.begin();
        p.sort = std::find(sorts.begin(), sorts.end(), value("Monitor.Sort")) - sorts.begin();
        if (!p.valid()) return false;
        out = p;
        return true;
    }

    static bool load(int fd, MonitorProfile &out) {
        SzpontUI::ProfileIO::Entries entries;
        return SzpontUI::ProfileIO::read_ini(fd, entries) && decode(entries, out);
    }

    bool write(FILE *file) const {
        return valid() && fprintf(file, "[Monitor]\nVersion=1\nView=%s\nSort=%s\nIntervalMs=%d\n",
                                  views[view], sorts[sort], interval_ms) > 0;
    }
};

} // namespace SzpontMon
