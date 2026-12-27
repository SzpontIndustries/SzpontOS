/* SzpontOS C Standard Library - Locale and Langinfo
 * (C) Copyright by Szpont Industries. All rights reserved.
 */
#include <locale.h>
#include <langinfo.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>

enum language { C_LOCALE, C_UTF8, EN_US, PL_PL, LANGUAGE_COUNT };
static char names[LANGUAGE_COUNT][16] = {"C", "C.UTF-8", "en_US.UTF-8", "pl_PL.UTF-8"};
static const char keys[LC_ALL][16] = {
    "LC_CTYPE", "LC_NUMERIC", "LC_TIME", "LC_COLLATE", "LC_MONETARY", "LC_MESSAGES"
};
static enum language active[LC_ALL];

size_t __szpont_mb_cur_max(void) {
    return active[LC_CTYPE] == C_LOCALE ? 1 : 4;
}

static enum language lookup(const char *name, size_t len) {
    if (len == 5 && !memcmp(name, "POSIX", 5)) return C_LOCALE;
    for (int i = 0; i < LANGUAGE_COUNT; ++i)
        if (strlen(names[i]) == len && !memcmp(name, names[i], len)) return i;
    return LANGUAGE_COUNT;
}

static const char *environment(int category) {
    const char *value = getenv("LC_ALL");
    if (!value || !*value) value = getenv(keys[category]);
    if (!value || !*value) value = getenv("LANG");
    return value && *value ? value : "C";
}

static char *describe_all(void) {
    static char mixed[LC_ALL * (sizeof(keys[0]) + sizeof(names[0]))];
    int i = 1;
    while (i < LC_ALL && active[i] == active[0]) ++i;
    if (i == LC_ALL) return names[active[0]];
    mixed[0] = 0;
    for (i = 0; i < LC_ALL; ++i) {
        if (i) strcat(mixed, ";");
        strcat(mixed, keys[i]);
        strcat(mixed, "=");
        strcat(mixed, names[active[i]]);
    }
    return mixed;
}

char *setlocale(int category, const char *locale) {
    if (category < 0 || category > LC_ALL) return NULL;
    if (locale) {
        /* Validate the complete selection before publishing any changes. */
        enum language next[LC_ALL];
        memcpy(next, active, sizeof(next));
        int mixed = category == LC_ALL && strchr(locale, '=') != NULL;
        for (int i = 0; i < LC_ALL; ++i) {
            if (category != LC_ALL && category != i) continue;
            if (mixed) {
                size_t n = strlen(keys[i]);
                if (strncmp(locale, keys[i], n) || locale[n] != '=') return NULL;
                locale += n + 1;
                const char *end = strchr(locale, ';');
                if (!!end != (i + 1 < LC_ALL)) return NULL;
                next[i] = lookup(locale, end ? (size_t)(end - locale) : strlen(locale));
                if (end) locale = end + 1;
            } else {
                const char *value = *locale ? locale : environment(i);
                next[i] = lookup(value, strlen(value));
            }
            if (next[i] == LANGUAGE_COUNT) return NULL;
        }
        memcpy(active, next, sizeof(active));
    }
    return category == LC_ALL ? describe_all() : names[active[category]];
}

typedef struct {
    const unsigned char *bytes;
    const wchar_t *wide;
} CollationInput;

/* LC_CTYPE can be C even when LC_COLLATE selects UTF-8. Consume only the
 * offending byte on error and sort it beyond the Unicode scalar range. */
static unsigned next_scalar(CollationInput *in) {
    if (in->wide) return *in->wide++;
    unsigned lead = *in->bytes++;
    if (lead < 0x80) return lead;
    unsigned invalid = 0x110000 + lead;
    if (lead < 0xc2 || lead > 0xf4) return invalid;
    unsigned count = lead < 0xe0 ? 1 : lead < 0xf0 ? 2 : 3;
    unsigned c = lead & (0x3f >> count);
    for (unsigned i = 0; i < count; ++i) {
        unsigned b = in->bytes[i];
        if ((b & 0xc0) != 0x80) return invalid;
        c = (c << 6) | (b & 0x3f);
    }
    if ((count == 2 && c < 0x800) || (count == 3 && c < 0x10000) ||
        (c >= 0xd800 && c <= 0xdfff) || c > 0x10ffff) return invalid;
    in->bytes += count;
    return c;
}

static const struct {
    unsigned lower, upper, base, mark, rank;
} polish[] = {
    {L'ą', L'Ą', 'a', 0x0328, 1}, {L'ć', L'Ć', 'c', 0x0301, 1},
    {L'ę', L'Ę', 'e', 0x0328, 1}, {L'ł', L'Ł', 'l', 0x0335, 1},
    {L'ń', L'Ń', 'n', 0x0301, 1}, {L'ó', L'Ó', 'o', 0x0301, 1},
    {L'ś', L'Ś', 's', 0x0301, 1}, {L'ź', L'Ź', 'z', 0x0301, 1},
    {L'ż', L'Ż', 'z', 0x0307, 2}
};

typedef struct {
    unsigned long primary;
    int upper;
} Weight;

static Weight next_weight(CollationInput *in) {
    unsigned c = next_scalar(in);
    int upper = c >= 'A' && c <= 'Z';
    if (upper) c += 'a' - 'A';
    if (c >= 'a' && c <= 'z') {
        CollationInput look = *in;
        unsigned mark = next_scalar(&look);
        if (mark == 0x0341) mark = 0x0301; /* canonical acute */
        if (mark == 0x0337 || mark == 0x0338) mark = 0x0335; /* slashed L */
        if (mark >= 0x0300 && mark <= 0x036f) {
            for (size_t i = 0; i < sizeof(polish) / sizeof(*polish); ++i) {
                if (c != polish[i].base || mark != polish[i].mark) continue;
                *in = look;
                return (Weight){4UL * c + polish[i].rank, upper};
            }
        }
    } else if (c >= 0x80 && c <= 0x017f) {
        for (size_t i = 0; i < sizeof(polish) / sizeof(*polish); ++i) {
            if (c == polish[i].lower || c == polish[i].upper)
                return (Weight){4UL * polish[i].base + polish[i].rank, c == polish[i].upper};
        }
    }
    return (Weight){4UL * c, upper};
}

static int compare_polish(CollationInput a, CollationInput b) {
    int secondary = 0;
    for (;;) {
        Weight x = next_weight(&a), y = next_weight(&b);
        if (x.primary != y.primary) return x.primary < y.primary ? -1 : 1;
        if (!x.primary) return secondary;
        if (!secondary) secondary = x.upper - y.upper;
    }
}

int strcoll(const char *a, const char *b) {
    if (active[LC_COLLATE] != PL_PL) return strcmp(a, b);
    return compare_polish((CollationInput){.bytes = (const unsigned char *)a},
                          (CollationInput){.bytes = (const unsigned char *)b});
}

int wcscoll(const wchar_t *a, const wchar_t *b) {
    if (active[LC_COLLATE] != PL_PL) return wcscmp(a, b);
    return compare_polish((CollationInput){.wide = a}, (CollationInput){.wide = b});
}

typedef struct {
    unsigned char *bytes;
    wchar_t *wide;
    size_t capacity, length;
} CollationKey;

static void emit(CollationKey *key, unsigned value) {
    if (key->length < key->capacity) {
        if (key->wide) key->wide[key->length] = value;
        else if (key->bytes) key->bytes[key->length] = value;
    }
    ++key->length;
}

static size_t transform(CollationKey key, CollationInput src) {
    if (active[LC_COLLATE] != PL_PL) {
        if (src.wide) while (*src.wide) emit(&key, *src.wide++);
        else while (*src.bytes) emit(&key, *src.bytes++);
    } else {
        /* Big-endian digits preserve numerical order. Reserve 0 for NUL
         * and 1 for the level separator so a prefix precedes its extensions.
         * Byte input needs 23 bits including invalid bytes; wide needs 34. */
        unsigned bits = src.wide ? 17 : 6;
        unsigned mask = (1u << bits) - 1;
        CollationInput cursor = src;
        for (;;) {
            Weight w = next_weight(&cursor);
            if (!w.primary) break;
            for (unsigned shift = src.wide ? 34 : 24; shift; shift -= bits)
                emit(&key, 2 + ((w.primary >> (shift - bits)) & mask));
        }
        if (key.length) {
            emit(&key, 1);
            for (;;) {
                Weight w = next_weight(&src);
                if (!w.primary) break;
                emit(&key, 2 + w.upper);
            }
        }
    }
    emit(&key, 0);
    return key.length - 1;
}

size_t strxfrm(char *dest, const char *src, size_t n) {
    return transform((CollationKey){.bytes = (unsigned char *)dest, .capacity = n},
                     (CollationInput){.bytes = (const unsigned char *)src});
}

size_t wcsxfrm(wchar_t *dest, const wchar_t *src, size_t n) {
    return transform((CollationKey){.wide = dest, .capacity = n}, (CollationInput){.wide = src});
}

static char *separator(enum language lang) {
    return lang == PL_PL ? "\xc2\xa0" : lang == EN_US ? "," : "";
}

struct lconv *localeconv(void) {
    static struct lconv result;
    enum language num = active[LC_NUMERIC], mon = active[LC_MONETARY];
    int money = mon == EN_US || mon == PL_PL;
    result = (struct lconv){
        .decimal_point = num == PL_PL ? "," : ".", .thousands_sep = separator(num),
        .grouping = num == EN_US || num == PL_PL ? "\3" : "",
        .int_curr_symbol = mon == PL_PL ? "PLN " : mon == EN_US ? "USD " : "",
        .currency_symbol = mon == PL_PL ? "zł" : mon == EN_US ? "$" : "",
        .mon_decimal_point = mon == PL_PL ? "," : mon == EN_US ? "." : "",
        .mon_thousands_sep = separator(mon), .mon_grouping = money ? "\3" : "",
        .positive_sign = "", .negative_sign = money ? "-" : "",
        .int_frac_digits = money ? 2 : CHAR_MAX, .frac_digits = money ? 2 : CHAR_MAX,
        .p_cs_precedes = money ? mon == EN_US : CHAR_MAX, .n_cs_precedes = money ? mon == EN_US : CHAR_MAX,
        .p_sep_by_space = money ? mon == PL_PL : CHAR_MAX, .n_sep_by_space = money ? mon == PL_PL : CHAR_MAX,
        .p_sign_posn = money ? 1 : CHAR_MAX, .n_sign_posn = money ? 1 : CHAR_MAX
    };
    return &result;
}

char *nl_langinfo(nl_item item) {
    static char *const days[2][7] = {
        {"Sunday", "Monday", "Tuesday", "Wednesday", "Thursday", "Friday", "Saturday"},
        {"niedziela", "poniedziałek", "wtorek", "środa", "czwartek", "piątek", "sobota"}
    };
    static char *const short_days[2][7] = {
        {"Sun", "Mon", "Tue", "Wed", "Thu", "Fri", "Sat"}, {"nie", "pon", "wto", "śro", "czw", "pią", "sob"}
    };
    static char *const months[3][12] = {
        {"January", "February", "March", "April", "May", "June", "July", "August", "September", "October", "November", "December"},
        {"stycznia", "lutego", "marca", "kwietnia", "maja", "czerwca", "lipca", "sierpnia", "września", "października", "listopada", "grudnia"},
        {"styczeń", "luty", "marzec", "kwiecień", "maj", "czerwiec", "lipiec", "sierpień", "wrzesień", "październik", "listopad", "grudzień"}
    };
    static char *const short_months[2][12] = {
        {"Jan", "Feb", "Mar", "Apr", "May", "Jun", "Jul", "Aug", "Sep", "Oct", "Nov", "Dec"},
        {"sty", "lut", "mar", "kwi", "maj", "cze", "lip", "sie", "wrz", "paź", "lis", "gru"}
    };
    int pl = active[LC_TIME] == PL_PL, us = active[LC_TIME] == EN_US;
    if (item >= DAY_1 && item <= DAY_7) return days[pl][item - DAY_1];
    if (item >= ABDAY_1 && item <= ABDAY_7) return short_days[pl][item - ABDAY_1];
    if (item >= MON_1 && item <= MON_12) return months[pl][item - MON_1];
    if (item >= ALTMON_1 && item <= ALTMON_12) return months[2 * pl][item - ALTMON_1];
    if (item >= ABMON_1 && item <= ABMON_12) return short_months[pl][item - ABMON_1];
    switch (item) {
    case CODESET: return active[LC_CTYPE] == C_LOCALE ? "ANSI_X3.4-1968" : "UTF-8";
    case D_T_FMT: return pl ? "%A, %e %B %Y, %T" : us ? "%a %b %e %Y %r" : "%a %b %e %H:%M:%S %Y";
    case D_FMT: return pl ? "%d.%m.%Y" : us ? "%m/%d/%Y" : "%m/%d/%y";
    case T_FMT: return us ? "%I:%M:%S %p" : "%H:%M:%S";
    case T_FMT_AMPM: return "%I:%M:%S %p";
    case AM_STR: return "AM";
    case PM_STR: return "PM";
    case RADIXCHAR: return active[LC_NUMERIC] == PL_PL ? "," : ".";
    case THOUSEP: return separator(active[LC_NUMERIC]);
    case YESEXPR: return active[LC_MESSAGES] == PL_PL ? "^[tTyY]" : "^[yY]";
    case NOEXPR: return "^[nN]";
    case CRNCYSTR: return active[LC_MONETARY] == PL_PL ? "+zł" : active[LC_MONETARY] == EN_US ? "-$" : "";
    default: return "";
    }
}
