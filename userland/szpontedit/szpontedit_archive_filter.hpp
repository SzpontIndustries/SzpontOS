#pragma once

#include "../lib/libszpontui/src/Widgets/PickerTimeZone.hpp"
#include <SzpontUI/Theme/Theme.hpp>

namespace SzpontEdit {

// GUI-thread projection. Never change process-wide TZ underneath file workers.
struct ArchiveClock {
    uint64_t revision{};
    std::shared_ptr<const SzpontUI::PickerTimeZone> zone;
    std::string label;

    static const ArchiveClock &current() {
        static ArchiveClock clock;
        auto region = SzpontUI::ThemeManager::instance().region();
        if (clock.revision != region->revision) {
            clock.zone = SzpontUI::PickerTimeZone::load(region->timezone);
            clock.label = clock.zone ? region->timezone : "UTC";
            clock.revision = region->revision;
        }
        return clock;
    }

    std::string format(time_t stamp) const {
        if (zone) return zone->format(stamp);
        if (stamp < -62167219200LL || stamp > 253402300799LL) return {};
        tm utc{};
        char date[48];
        if (!gmtime_r(&stamp, &utc) || !strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &utc)) return {};
        return date;
    }

    std::string caption(time_t stamp) const {
        auto date = format(stamp);
        return date.empty() ? std::to_string(stamp) : date + " · " + label;
    }
};

struct ArchiveFilter {
    std::string_view first, last, name;

    static bool day(std::string_view s) {
        if (s.size() != 10 || s[4] != '-' || s[7] != '-') return false;
        for (size_t i = 0; i < s.size(); ++i)
            if (i != 4 && i != 7 && (s[i] < '0' || s[i] > '9')) return false;
        auto pair = [&](int i) { return 10 * (s[i] - '0') + (s[i + 1] - '0'); };
        int y = pair(0) * 100 + pair(2), m = pair(5), d = pair(8);
        constexpr int days[] = {0,31,28,31,30,31,30,31,31,30,31,30,31};
        bool leap = y % 4 == 0 && (y % 100 != 0 || y % 400 == 0);
        return y && m && m <= 12 && d && d <= days[m] + (m == 2 && leap);
    }

    bool parse(std::string_view range) {
        auto split = range.find("..");
        first = range.substr(0, split);
        last = split == range.npos ? first : range.substr(split + 2);
        return range.empty() || (day(first) && day(last) && first <= last);
    }

    bool matches(std::string_view path, std::string_view date) const {
        // Compare civil dates, not 24-hour windows across DST transitions.
        auto local = date.substr(0, 10);
        if (!first.empty() && (local < first || local > last)) return false;
        auto base = path.substr(path.rfind('/') + 1);
        auto fold = [](char c) { return c >= 'A' && c <= 'Z' ? c + ('a' - 'A') : int(c); };
        return name.empty() || std::search(base.begin(), base.end(), name.begin(), name.end(),
            [&](char a, char b) { return fold(a) == fold(b); }) != base.end();
    }
};

} // namespace SzpontEdit
