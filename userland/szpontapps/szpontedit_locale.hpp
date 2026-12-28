#pragma once

#include <cstdlib>
#include <string_view>

namespace SzpontEdit {

// LANG is inherited from the account profile by DesktopSession. Read it on
// every lookup so an in-session profile change takes effect immediately.
inline bool polish() {
    const char *lang = std::getenv("LANG");
    return lang && (lang[0] == 'p' || lang[0] == 'P') &&
           (lang[1] == 'l' || lang[1] == 'L') && (lang[2] == '_' || lang[2] == '.' || lang[2] == '-');
}

struct LocaleEntry { std::string_view en, pl; };
inline std::string_view tr(std::string_view text) {
    if (!polish()) return text;
    // One shared catalog is used by both the editor widgets and document I/O.
    static constexpr LocaleEntry catalog[] = {
        {"Project folder…", "Katalog projektu…"}, {"Refresh", "Odśwież"},
        {"Use working folder", "Katalog roboczy"}, {"Project folder: ", "Katalog projektu: "},
        {"Choose collection base folder", "Wybierz katalog bazowy kolekcji"},
        {"Relative paths use the working folder", "Ścieżki względne liczone od katalogu roboczego"},
        {"Choose an accessible, unchanged project folder without symlinks.", "Wybierz dostępny, niezmieniony katalog projektu bez dowiązań symbolicznych."},
        {"Project folder changed. Choose it again.", "Katalog projektu zmienił się. Wybierz go ponownie."},
        {"Project changed. Refresh or choose another folder.", "Projekt się zmienił. Odśwież lub wybierz inny katalog."},
        {"Project changed since preview", "Projekt zmienił się od czasu podglądu"},
        {"Expected a relative path inside the project", "Oczekiwano ścieżki względnej wewnątrz projektu"},
        {"Symlinks are not allowed in project paths", "Ścieżka projektu nie może zawierać dowiązań symbolicznych"},
        {"Cannot verify file or folder", "Nie można zweryfikować pliku lub katalogu"},
        {"Document changed or replaced. Review matches again.", "Dokument zmieniono lub podmieniono. Sprawdź dopasowania ponownie."},
        {"Text Editor", "Edytor tekstu"}, {"Keep local", "Zachowaj lokalne"},
        {"Save copy", "Zapisz kopię"}, {"Open copy", "Otwórz kopię"},
        {"Reload", "Wczytaj ponownie"}, {"Overwrite", "Nadpisz"},
        {"Merge", "Scal"}, {"Apply this", "Zastosuj"}, {"Apply marked", "Zastosuj oznaczone"},
        {"Previous", "Poprzedni"}, {"Next", "Następny"}, {"Mark", "Oznacz"},
        {"Unmark", "Odznacz"}, {"Local", "Lokalne"}, {"Disk", "Dysk"},
        {"Open", "Otwórz"}, {"Compare", "Porównaj"}, {"Preview", "Podgląd"},
        {"Closed tabs", "Zamknięte karty"}, {"Recent documents", "Ostatnie dokumenty"},
        {"Remove (Del)", "Usuń (Del)"}, {"Clear all", "Wyczyść wszystko"},
        {"Restore session", "Przywróć sesję"}, {"Clear saved session", "Wyczyść zapisaną sesję"},
        {"Enable history", "Włącz historię"}, {"History unavailable", "Historia niedostępna"},
        {"Cancel (Esc)", "Anuluj (Esc)"}, {"Apply", "Zastosuj"},
        {"Scope: selection", "Zakres: zaznaczenie"}, {"Scope: document", "Zakres: dokument"},
        {"Trim spaces/tabs", "Usuń spacje i tabulatory"}, {"Trim blank lines", "Usuń puste wiersze"},
        {"Add final EOL", "Dodaj znak końca pliku"}, {"Saving draft…", "Zapisywanie szkicu…"},
        {"Draft saved", "Szkic zapisany"}, {"Disk changed again. Esc, then F7 to refresh.", "Dysk znów się zmienił. Esc, potem F7, aby odświeżyć."},
        {"File contents changed on disk. Use Save as to keep your edits.", "Zawartość pliku na dysku uległa zmianie. Użyj Zapisz jako, aby zachować zmiany."},
        {"The file was replaced on disk. Use Save as to keep your edits.", "Plik na dysku został zastąpiony. Użyj Zapisz jako, aby zachować zmiany."},
        {"File deleted. Choose Recreate or save a copy.", "Plik został usunięty. Wybierz Odtwórz lub zapisz kopię."},
        {"The file is unavailable for saving. Use Save as to keep your edits.", "Plik jest niedostępny do zapisu. Użyj Zapisz jako, aby zachować zmiany."},
        {"Read-only preview. Export a selection to a new file.", "Podgląd tylko do odczytu. Wyeksportuj zaznaczenie do nowego pliku."},
        {"Earlier revision synced. Save again to write newer edits.", "Wcześniejsza wersja została zsynchronizowana. Zapisz ponownie, aby zapisać nowsze zmiany."},
        {"Save outcome unknown. Save again to inspect, or save a copy.", "Nieznany wynik zapisu. Zapisz ponownie, aby sprawdzić, lub zapisz kopię."},
        {"Prepared version intact. Retry Save or use Save as for a copy.", "Przygotowana wersja jest nienaruszona. Ponów zapis lub użyj Zapisz jako, aby utworzyć kopię."},
    };
    for (const auto &entry : catalog) if (entry.en == text) return entry.pl;
    return text;
}

} // namespace SzpontEdit
