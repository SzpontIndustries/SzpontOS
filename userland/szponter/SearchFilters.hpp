#pragma once

#include <charconv>
#include <cstdint>
#include <string>
#include <string_view>

namespace Szponter {

struct SearchFilters {
    // Empty endpoints are unbounded. Dates are inclusive civil dates, never epochs.
    std::string minimum, maximum, modified;
    struct Bounds {
        uint64_t low{}, high{INT64_MAX};
        int first{}, last{};
    };

    bool operator==(const SearchFilters &b) const {
        return minimum == b.minimum && maximum == b.maximum && modified == b.modified;
    }
    bool active() const { return !minimum.empty() || !maximum.empty() || !modified.empty(); }

    static bool number(std::string_view text, uint64_t &value) {
        if (text.empty() || text.size() > 19) return false;
        auto end = text.data() + text.size();
        auto result = std::from_chars(text.data(), end, value);
        return result.ec == std::errc{} && result.ptr == end && value <= INT64_MAX;
    }

    // Gregorian ordinal; zero denotes a malformed date.
    static int day(std::string_view iso) {
        if (iso.size() != 10 || iso[4] != '-' || iso[7] != '-') return 0;
        uint64_t y, m, d;
        if (!number(iso.substr(0, 4), y) || !number(iso.substr(5, 2), m) || !number(iso.substr(8), d) ||
            !y || !m || m > 12 || !d) return 0;
        constexpr unsigned start[] = {0,31,59,90,120,151,181,212,243,273,304,334,365};
        bool leap = !(y % 4) && (y % 100 || !(y % 400));
        if (d > start[m] - start[m-1] + (leap && m == 2)) return 0;
        --y;
        return int(y * 365 + y / 4 - y / 100 + y / 400 + start[m-1] + (leap && m > 2) + d);
    }

    bool resolve(int today, Bounds &b) const {
        b = {};
        if ((!minimum.empty() && !number(minimum, b.low)) || (!maximum.empty() && !number(maximum, b.high)) ||
            b.low > b.high) return false;
        if (modified.empty()) return true;
        if (modified == "today") b.first = b.last = today;
        else if (modified == "yesterday") b.first = b.last = today - 1;
        else if (modified.size() == 22 && modified.compare(10, 2, "..") == 0) {
            auto range = std::string_view(modified);
            b.first = day(range.substr(0, 10));
            b.last = day(range.substr(12));
            return b.first && b.first <= b.last;
        } else {
            uint64_t days;
            if (!number(modified, days) || !days || days > 3652059) return false;
            b.first = today - int(days) + 1;
            b.last = today;
        }
        return true;
    }
    bool valid() const { Bounds b; return resolve(0, b); }
};

} // namespace Szponter
