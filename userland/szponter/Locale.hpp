#pragma once

#include <cerrno>
#include <SzpontUI/Theme/Theme.hpp>
#include <cstring>
#include <string>
#include <string_view>

namespace Szponter {

inline bool polish() {
    return SzpontUI::ThemeManager::instance().region()->messages == "pl_PL.UTF-8";
}

// Keep both renderings across worker handoffs. Plain strings are opaque data:
// even a filename identical to a translated label is copied verbatim.
struct Message {
    std::string en, pl;
    Message() = default;
    Message(const char *data) : en(data), pl(data) {}
    Message(std::string data) : en(data), pl(std::move(data)) {}
    Message(std::string english, std::string polish_text)
        : en(std::move(english)), pl(std::move(polish_text)) {}
    const std::string &text() const { return polish() ? pl : en; }
    operator const std::string &() const { return text(); }
    operator std::string_view() const { return text(); }
    bool operator==(const Message &other) const { return en == other.en && pl == other.pl; }
    void set_mark(bool marked) {
        if (en.size() < 3 || pl.size() < 3 || en.front() != '[' || pl.front() != '[') return;
        en[1] = pl[1] = marked ? 'x' : ' ';
    }
    bool empty() const { return en.empty() && pl.empty(); }
    void clear() { en.clear(); pl.clear(); }
    Message &operator+=(const Message &part) {
        en += part.en;
        pl += part.pl;
        return *this;
    }
    friend Message operator+(Message left, const Message &right) {
        left += right;
        return left;
    }
};

template<size_t N, size_t M>
inline Message tr(const char (&en)[N], const char (&pl)[M]) {
    return {en, pl};
}

// Only scan the template. A filename containing e.g. "%2" is always opaque.
inline std::string interpolate(std::string_view pattern, std::string_view first,
                                std::string_view second = {}) {
    std::string result;
    result.reserve(pattern.size() + first.size() + second.size());
    for (size_t i = 0; i < pattern.size(); ++i) {
        if (pattern[i] == '%' && i + 1 < pattern.size() &&
            (pattern[i + 1] == '1' || pattern[i + 1] == '2')) {
            result += pattern[++i] == '1' ? first : second;
        } else result += pattern[i];
    }
    return result;
}

inline Message message_text(const Message &pattern, std::string_view first, std::string_view second = {}) {
    return {interpolate(pattern.en, first, second), interpolate(pattern.pl, first, second)};
}

inline const char *polish_error(int code) {
    switch (code) {
        case ENOENT: return "Nie ma takiego pliku ani katalogu";
        case EACCES: return "Brak uprawnień";
        case EPERM: return "Operacja niedozwolona";
        case EEXIST: return "Plik już istnieje";
        case ENOSPC: return "Brak miejsca na urządzeniu";
        case ENOMEM: return "Brak pamięci";
        case ENOTDIR: return "To nie jest katalog";
        case EISDIR: return "To jest katalog";
        case ENOTEMPTY: return "Katalog nie jest pusty";
        case ENAMETOOLONG: return "Nazwa jest za długa";
        case EINVAL: return "Błędny argument";
        case EBUSY: return "Zasób zajęty";
        case EAGAIN: return "Spróbuj ponownie";
        case EROFS: return "System plików tylko do odczytu";
        case ELOOP: return "Zbyt wiele dowiązań symbolicznych";
        case EIO: return "Błąd wejścia/wyjścia";
        case EXDEV: return "Różne systemy plików";
        case ECANCELED: return "Anulowano";
        case E2BIG: return "Za dużo danych";
        case EFBIG: return "Plik za duży";
        case ENOTSUP: return "Operacja nieobsługiwana";
        case EINTR: return "Operacja przerwana";
        case EMFILE: case ENFILE: return "Zbyt wiele otwartych plików";
        default: return strerror(code);
    }
}

inline Message error_text(int code) { return {strerror(code), polish_error(code)}; }

} // namespace Szponter
