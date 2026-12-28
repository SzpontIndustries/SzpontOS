#pragma once

#include <SzpontSession/zone_catalog.h>
#include <algorithm>
#include <memory>
#include <string>
#include <string_view>
#include <time.h>
#include <vector>

namespace SzpontUI {

// Immutable after publication. Only the scanner touches the zone catalog;
// painting a visible row needs a binary search and a UTC calendar conversion.
class PickerTimeZone {
    struct Transition { time_t at; int offset; };
    std::vector<Transition> transitions;
    int initial{}, standard{}, summer{};
    bool recurring{}, seasonal{};

    struct Rule {
        int month{}, week{}, day{}, seconds{7200};
        bool julian{};

        time_t at(int year, int previous) const {
            tm date{};
            date.tm_year = year;
            date.tm_mon = month ? month - 1 : 0;
            date.tm_mday = 1;
            time_t first = timegm(&date);
            int index = day - julian;
            if (month) {
                index = (day - date.tm_wday + 7) % 7 + 7 * (week - 1);
                if (week == 5) {
                    ++date.tm_mon;
                    if (first + index * 86400 >= timegm(&date)) index -= 7;
                }
            } else if (julian && day >= 60) {
                int y = year + 1900;
                if (!(y % 4) && (y % 100 || !(y % 400))) ++index;
            }
            return first + index * 86400 + seconds - previous;
        }
    } start, end;

    // TZif v2+ uses a POSIX rule after the final explicit transition (or
    // throughout a slim file). POSIX offsets are west-positive.
    struct Footer {
        std::string_view text;
        bool consume(char c) {
            if (text.empty() || text.front() != c) return false;
            text.remove_prefix(1);
            return true;
        }
        bool number(int &value, int max) {
            size_t before = text.size();
            value = 0;
            while (!text.empty() && text.front() >= '0' && text.front() <= '9') {
                value = value * 10 + text.front() - '0';
                if (value > max) return false;
                text.remove_prefix(1);
            }
            return before != text.size();
        }
        bool clock(int &value, int limit) {
            bool negative = consume('-');
            if (!negative) consume('+');
            int h, m = 0, s = 0;
            if (!number(h, limit) || (consume(':') && (!number(m, 59) || (consume(':') && !number(s, 59)))))
                return false;
            value = (negative ? -1 : 1) * (h * 3600 + m * 60 + s);
            return true;
        }
        bool name() {
            bool quoted = consume('<');
            auto n = text.find_first_not_of(quoted ? "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+-" :
                                                     "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz");
            if (n == text.npos) n = text.size();
            text.remove_prefix(n);
            return n >= 3 && (!quoted || consume('>'));
        }
        bool rule(Rule &r) {
            if (!consume(',')) return false;
            if (consume('M')) {
                if (!number(r.month, 12) || !r.month || !consume('.') || !number(r.week, 5) || !r.week ||
                    !consume('.') || !number(r.day, 6)) return false;
            } else {
                r.julian = consume('J');
                if (!number(r.day, 365) || (r.julian && !r.day)) return false;
            }
            return !consume('/') || clock(r.seconds, 167);
        }
    };

    bool footer(std::string_view text) {
        if (text.size() < 2 || text.front() != '\n' || text.back() != '\n') return false;
        if (text.size() == 2) return true;
        Footer f{text.substr(1, text.size() - 2)};
        if (!f.name() || !f.clock(standard, 24)) return false;
        standard = -standard;
        recurring = true;
        if (f.text.empty()) return true;
        if (!f.name()) return false;
        seasonal = true;
        summer = standard + 3600;
        if (!f.text.empty() && f.text.front() != ',') {
            if (!f.clock(summer, 24)) return false;
            summer = -summer;
        }
        return f.rule(start) && f.rule(end) && f.text.empty();
    }

    static uint32_t word(const unsigned char *p) {
        return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3];
    }

    bool parse(const unsigned char *p, size_t n) {
        for (unsigned width : {4u, 8u}) {
            if (n < 44 || memcmp(p, "TZif", 4) || (p[4] ? p[4] < '2' || p[4] > '4' : width != 4)) return false;
            unsigned count = word(p + 32), types = word(p + 36), chars = word(p + 40);
            size_t length = 44ULL + word(p + 20) + word(p + 24) + (width + 4ULL) * word(p + 28) +
                            (width + 1ULL) * count + 6ULL * types + chars;
            if (length > n || !types || types > 256 || !chars) return false;
            if (width == 4 && p[4]) {
                p += length;
                n -= length;
                continue;
            }
            auto times = p + 44, indices = times + count * width, table = indices + count;
            if (table[6 * types + chars - 1]) return false;
            for (unsigned i = 0; i < types; ++i) {
                auto type = table + 6 * i;
                int offset = int32_t(word(type));
                if (offset < -89999 || offset > 93599 || type[4] > 1 || type[5] >= chars) return false;
            }
            initial = int32_t(word(table));
            transitions.reserve(count);
            for (unsigned i = 0; i < count; ++i, times += width) {
                time_t at = width == 4 ? int32_t(word(times)) : time_t(uint64_t(word(times)) << 32 | word(times + 4));
                if (indices[i] >= types || (i && at <= transitions.back().at)) return false;
                transitions.push_back({at, int32_t(word(table + 6 * indices[i]))});
            }
            return width == 4 ? length == n : footer({reinterpret_cast<const char *>(p + length), n - length});
        }
        return false;
    }

    int offset(time_t stamp) const {
        if (!recurring || (!transitions.empty() && stamp <= transitions.back().at)) {
            auto it = std::upper_bound(transitions.begin(), transitions.end(), stamp,
                [](time_t t, const Transition &event) { return t < event.at; });
            return it == transitions.begin() ? initial : (it - 1)->offset;
        }
        if (!seasonal) return standard;
        tm utc{};
        gmtime_r(&stamp, &utc);
        time_t last = INT64_MIN;
        int result = standard;
        // Southern summers and extended transition hours can span New Year.
        for (int y = utc.tm_year - 1; y <= utc.tm_year + 1; ++y) {
            auto a = start.at(y, standard), b = end.at(y, summer);
            if (a <= stamp && a > last) { last = a; result = summer; }
            if (b <= stamp && b > last) { last = b; result = standard; }
        }
        return result;
    }

public:
    static std::shared_ptr<const PickerTimeZone> load(const std::string &name) {
        char data[ZONE_FILE_MAX];
        int n;
        if (name == ":/etc/localtime") {
            n = zone_read_fd(open("/etc/localtime", O_RDONLY | O_NOFOLLOW | O_CLOEXEC), data, sizeof(data));
            if (n < 44) return {};
            size_t count;
            auto rows = zone_catalog_load("", &count);
            auto crc = zone_crc(data, n);
            size_t i = 0;
            while (i < count && rows[i].crc != crc) ++i;
            free(rows);
            if (i == count) return {};
        } else n = zone_catalog_file("", name.c_str(), data);
        auto zone = std::make_shared<PickerTimeZone>();
        if (n < 44 || !zone->parse(reinterpret_cast<const unsigned char *>(data), n)) return {};
        return zone;
    }

    std::string format(time_t stamp) const {
        if (stamp < -62167219200LL || stamp > 253402300799LL) return {};
        time_t wall = stamp + offset(stamp);
        tm local{};
        char date[48];
        if (!gmtime_r(&wall, &local) || !strftime(date, sizeof(date), "%Y-%m-%d %H:%M:%S", &local)) return {};
        return date;
    }
};

} // namespace SzpontUI
