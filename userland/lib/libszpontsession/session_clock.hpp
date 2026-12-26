#pragma once

#include <cstring>
#include <ctime>
#include <langinfo.h>
#include <string>

// Both labels must describe the same instant, including at midnight and DST edges.
struct SessionClock {
    std::string time, date, short_date;

    explicit SessionClock(time_t now) {
        struct tm local{};
        if (!localtime_r(&now, &local)) return;
        auto format = [&](const char *pattern) -> std::string {
            char text[96];
            if (!strftime(text, sizeof(text), pattern, &local)) return {};
            return text;
        };
        // Keep the locale's hour cycle and AM/PM marker, omitting seconds.
        std::string pattern = nl_langinfo(T_FMT);
        auto seconds = pattern.find(":%S");
        if (seconds != std::string::npos) pattern.erase(seconds, 3);
        time = format(pattern.c_str());
        const char *order = nl_langinfo(D_FMT);
        const char *day = strstr(order, "%d"), *month = strstr(order, "%m");
        bool day_first = day && month && day < month;
        date = format(day_first ? "%A, %d %B" : "%A, %B %d");
        short_date = format(day_first ? "%a, %d %b" : "%a, %b %d");
    }
};
