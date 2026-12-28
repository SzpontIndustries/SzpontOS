/* Locale-independent worksheet numbers and session presentation. */
#pragma once

#include "szpontcalc_locale.hpp"
#include <algorithm>
#include <cassert>
#include <cfloat>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace CalcDocument {
namespace {
// The target libstdc++ does not export floating-point charconv. Use its
// bundled binary64 converters directly; libc %g and strtod lose digits.
#include "../../third_party/libstdc++/src/c++17/fast_float/fast_float.h"
namespace ryu {
using uint128_t = unsigned __int128;
#include "../../third_party/libstdc++/src/c++17/ryu/common.h"
#include "../../third_party/libstdc++/src/c++17/ryu/digit_table.h"
#include "../../third_party/libstdc++/src/c++17/ryu/d2s_intrinsics.h"
#include "../../third_party/libstdc++/src/c++17/ryu/d2s_full_table.h"
#include "../../third_party/libstdc++/src/c++17/ryu/d2s.c"
} // namespace ryu
} // namespace

inline bool polish_numbers(const SzpontUI::ThemeManager::Region &region = SzpontUI::ThemeManager::instance().region()) {
    for (auto key : {"LC_ALL", "LC_NUMERIC"}) {
        const char *value = std::getenv(key);
        if (value && *value) return is_polish(value);
    }
    return is_polish(region->language);
}

// Only arithmetic is regional. Annotations (including punctuation and
// numbers in them) are part of the exact expression identity.
inline bool canonicalize(std::string &text, bool legacy = false) {
    for (size_t i = 0; i < text.size() && text[i] != '#'; ++i) {
        if (text[i] != ',' && text[i] != '.') continue;
        // Older native expressions allowed a trailing decimal point.
        if (!legacy && (text[i + 1] < '0' || text[i + 1] > '9')) return false;
        text[i] = '.';
    }
    return true;
}

inline std::string display(std::string text, char separator = polish_numbers() ? ',' : '.') {
    if (separator == ',')
        std::replace(text.begin(), std::find(text.begin(), text.end(), '#'), '.', ',');
    return text;
}

// Only comparison rows contain a serialized result after the annotation.
inline std::string display_pair(const std::string &row) {
    auto split = row.rfind(" = ");
    if (split == row.npos) return display(row);
    return display(row.substr(0, split)) + " = " + display(row.substr(split + 3));
}

// A file dialect is explicit. Do not accept grouping or a second notation
// just because interactive entry accepts both decimal marks.
inline bool canonicalize_field(std::string &text, char separator) {
    auto other = text.find(separator == ',' ? '.' : ',');
    if (other < text.find('#')) return false;
    return canonicalize(text, true);
}

inline std::string format_result(double value) {
    if (value == 0) return "0";
    auto decimal = ryu::floating_to_fd64(value);
    auto digits = std::to_string(decimal.mantissa);
    int point = static_cast<int>(digits.size()) + decimal.exponent;
    if (point > 15 || point <= -6) {
        if (digits.size() > 1) digits.insert(1, ".");
        digits += "e" + std::to_string(point - 1);
    } else if (point <= 0) digits = "0." + std::string(-point, '0') + digits;
    else if (decimal.exponent >= 0) digits.append(decimal.exponent, '0');
    else digits.insert(point, ".");
    return decimal.sign ? "-" + digits : digits;
}

// Scan one token, never a grouped number. Require exponent digits and
// bound the exponent even when the mantissa is zero.
inline bool decimal(const char *start, const char *&end, double &value) {
    auto p = start;
    if (*p == '+' || *p == '-') ++p;
    auto digit = [&] { return *p >= '0' && *p <= '9'; };
    bool digits = digit();
    while (digit()) ++p;
    if (*p == '.') {
        ++p;
        digits = digits || digit();
        while (digit()) ++p;
    }
    if (!digits) return false;
    if (*p == 'e' || *p == 'E') {
        ++p;
        if (*p == '-' || *p == '+') ++p;
        if (!digit()) return false;
        int exponent = 0;
        while (digit()) {
            exponent = exponent * 10 + (*p++ - '0');
            if (exponent > 324) return false;
        }
    }
    if (*p == '.' || *p == ',') return false;
    auto parsed = fast_float::from_chars(start + (*start == '+'), p, value);
    if (parsed.ec != std::errc{} || parsed.ptr != p || !std::isfinite(value)) return false;
    end = p;
    return true;
}
} // namespace CalcDocument
