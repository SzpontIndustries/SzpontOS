#pragma once

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>

namespace Szponter {

// Match FilePicker's message locale, independently of X11's LC_CTYPE.
// The login environment is shared by all windows and operation workers.
inline bool polish() {
    static const bool selected = [] {
        for (auto key : {"LC_ALL", "LC_MESSAGES", "LANG"}) {
            const char *value = std::getenv(key);
            if (value && *value) return std::string_view(value) == "pl_PL.UTF-8";
        }
        return false;
    }();
    return selected;
}

// Select literals before interpolating paths, application names or user text.
template<size_t N, size_t M>
inline const char *tr(const char (&en)[N], const char (&pl)[M]) {
    return polish() ? pl : en;
}

// Only scan the template. A filename containing e.g. "%2" is always opaque.
inline std::string message_text(std::string_view pattern, std::string_view first,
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

inline const char *error_text(int code) {
    if (!polish()) return strerror(code);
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

} // namespace Szponter
