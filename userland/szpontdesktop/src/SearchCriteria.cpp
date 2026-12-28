#include <SzpontUI/SzpontUI.hpp>
#include "SavedDocumentSearches.hpp"
#include <SzpontUI/Core/String.hpp>
#include <hb.h>
#include <wctype.h>
#include <ctime>

namespace SzpontDesktop {
using namespace SzpontUI;

std::u32string search_key(std::string_view text) {
    std::u32string key;
    auto *unicode = hb_unicode_funcs_get_default();
    for (size_t i = 0; i < text.size();) {
        hb_codepoint_t cp = towlower(StringUtils::decode_utf8(text, i));
        if (iswspace(cp)) {
            if (!key.empty() && key.back() != U' ') key += U' ';
            continue;
        }
        // Compose after folding, e.g. Z + combining dot above and Ż both become ż.
        hb_codepoint_t composed;
        if (cp >= 128 && !key.empty() && hb_unicode_compose(unicode, key.back(), cp, &composed))
            key.back() = composed;
        else key += cp;
    }
    if (!key.empty() && key.back() == U' ') key.pop_back();
    return key;
}

static bool parse_size(std::string_view text, std::optional<off_t> &bytes) {
    if (text.empty()) return true;
    if (text.size() > 32 || text.front() < '0' || text.front() > '9') return false;
    off_t value;
    auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{}) return false;
    std::string unit(end, text.data() + text.size());
    unit.erase(0, unit.find_first_not_of(' '));
    for (auto &c : unit) if (c >= 'a' && c <= 'z') c -= 'a' - 'A';
    off_t scale = 1;
    if (!unit.empty() && unit != "B") {
        auto power = std::string_view("KMGT").find(unit.front());
        if (power == text.npos || (unit.substr(1) != "B" && unit.substr(1) != "IB")) return false;
        for (size_t i = 0; i <= power; ++i) scale *= unit.size() == 3 ? 1024 : 1000;
    }
    if (value > INT64_MAX / scale) return false;
    bytes = value * scale;
    return true;
}

// Resolve each calendar boundary independently in the session's TZ. The
// midnight after the last day may be 23 or 25 hours after its start.
static time_t day_start(struct tm day, int offset = 0) {
    day.tm_hour = day.tm_min = day.tm_sec = 0;
    day.tm_mday += offset;
    day.tm_isdst = -1;
    return mktime(&day);
}

static bool parse_date(std::string_view text, bool inclusive_end, std::optional<time_t> &bound) {
    if (text.empty()) return true;
    if (text.size() != 10 || text[4] != '-' || text[7] != '-') return false;
    for (size_t i = 0; i < text.size(); ++i)
        if (i != 4 && i != 7 && (text[i] < '0' || text[i] > '9')) return false;
    auto pair = [&](int i) { return 10 * (text[i] - '0') + (text[i + 1] - '0'); };
    struct tm day{}, checked{};
    day.tm_year = 100 * pair(0) + pair(2) - 1900;
    day.tm_mon = pair(5) - 1;
    day.tm_mday = pair(8);
    auto start = day_start(day);
    if (day.tm_year == -1900 || !localtime_r(&start, &checked) || checked.tm_year != day.tm_year ||
        checked.tm_mon != day.tm_mon || checked.tm_mday != day.tm_mday) return false;
    bound = inclusive_end ? day_start(day, 1) : start;
    return true;
}

static const char *session_zone() {
    const char *zone = getenv("TZ");
    return zone ? zone : ":/etc/localtime";
}

bool SavedDocumentSearches::Calendar::current() const {
    if (zone != session_zone()) return false;
    if (!next_midnight) return true;
    // Compare wall time on both sides: the clock can jump backwards too.
    auto now = time(nullptr);
    return now != -1 && now >= *midnight && now < *next_midnight;
}

static const char *parse_dates(std::string_view from, std::string_view to, DocumentFilters &filters,
                               SavedDocumentSearches::Translate translate, SavedDocumentSearches::Calendar *calendar) {
    bool today = from == "today" || from == "dziś" || from == "dzis";
    if (today || (!from.empty() && from.back() == 'd')) {
        if (!to.empty()) return translate("Leave To empty for relative dates", "Dla dat względnych pozostaw pole Do puste");
        unsigned days = 1;
        if (!today) {
            auto last = from.data() + from.size() - 1;
            auto [end, error] = std::from_chars(from.data(), last, days);
            if (error != std::errc{} || end != last || !days || days > 36500)
                return translate("Use 1d to 36500d", "Użyj zakresu od 1d do 36500d");
        }
        auto now = time(nullptr);
        struct tm local{};
        if (now == -1 || !localtime_r(&now, &local)) return translate("Clock unavailable", "Zegar niedostępny");
        filters.modified_from = day_start(local, 1 - int(days));
        filters.modified_before = day_start(local, 1);
        if (calendar) {
            calendar->midnight = day_start(local);
            calendar->next_midnight = filters.modified_before;
        }
    } else if (!parse_date(from, false, filters.modified_from) || !parse_date(to, true, filters.modified_before)) {
        return translate("Use YYYY-MM-DD, today or 7d", "Użyj RRRR-MM-DD, dziś lub 7d");
    }
    if (filters.modified_from && filters.modified_before && *filters.modified_from >= *filters.modified_before)
        return translate("Start date is after end date", "Data początkowa jest późniejsza niż końcowa");
    return nullptr;
}

const char *SavedDocumentSearches::Entry::parse_ranges(DocumentFilters &filters, Translate translate, Calendar *calendar) const {
    if (calendar) *calendar = {session_zone(), {}, {}};
    filters.min_size.reset();
    filters.max_size.reset();
    filters.modified_from.reset();
    filters.modified_before.reset();
    if (!parse_size(minimum, filters.min_size) || !parse_size(maximum, filters.max_size))
        return translate("Enter whole sizes, e.g. 512 B, 2 MB or 1 GiB", "Podaj całkowity rozmiar, np. 512 B, 2 MB lub 1 GiB");
    if (filters.min_size && filters.max_size && *filters.min_size > *filters.max_size)
        return translate("Minimum exceeds maximum size", "Rozmiar minimalny przekracza maksymalny");
    return parse_dates(from, to, filters, translate, calendar);
}

} // namespace SzpontDesktop
