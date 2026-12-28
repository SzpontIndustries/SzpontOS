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
        {"Names: ", "Liczba nazw: "}, {"Split this name", "Rozdziel tę nazwę"},
        {"Split changes only this name. Other names keep the old contents and need fresh approval.",
         "Tylko ta nazwa otrzyma nową treść. Pozostałe zachowają starą i wymagają ponownej zgody."},
        {"Queue paused · Review the remaining names before saving.", "Kolejka wstrzymana · Sprawdź pozostałe nazwy przed zapisem."},
        {"Split only this name, save a copy or skip.", "Rozdziel tylko tę nazwę, zapisz kopię lub pomiń."},
        {"Split this name · other names keep disk contents", "Rozdziel tę nazwę · pozostałe zachowają treść z dysku"},
        {"Last name left. Choose Original to save, copy or skip.", "Ostatnia nazwa. Wybierz Oryginał, zapisz kopię lub pomiń."},
        {"Link count changed. Confirm Split again or save a copy.", "Liczba nazw się zmieniła. Ponownie potwierdź rozdzielenie lub zapisz kopię."},
        {"File, links or folder changed. Review again or save a copy.", "Plik, dowiązania lub katalog uległy zmianie. Sprawdź ponownie lub zapisz kopię."},
        {"Original / Name…", "Oryginał / Nazwa…"}, {"Resume / review", "Wznów / przejrzyj"},
        {"Save as copy…", "Zapisz kopię…"}, {"Recheck & save", "Sprawdź i zapisz"},
        {"Apply choices", "Zastosuj wybór"}, {"Keep in tab", "Zachowaj w karcie"},
        {"Skip (keep draft)", "Pomiń (zachowaj szkic)"}, {"Skip", "Pomiń"}, {"Recreate", "Odtwórz"},
        {"Workspaces…", "Przestrzenie…"}, {"Account workspaces", "Przestrzenie pracy konta"},
        {"Name for save or rename", "Nazwa do zapisu lub zmiany nazwy"},
        {"Save new", "Zapisz nową"}, {"Rename", "Zmień nazwę"}, {"Update", "Aktualizuj"},
        {"Delete", "Usuń"}, {"Review…", "Przejrzyj…"}, {"Toggle", "Zmień wybór"},
        {"Draft / disk", "Szkic / dysk"}, {"Locate…", "Wskaż plik…"}, {"Append", "Dołącz"},
        {"Replace session", "Zastąp sesję"}, {"Confirm", "Potwierdź"}, {"Cancel", "Anuluj"},
        {"Enter: toggle · ! conflict · ★ active", "Enter: wybór · ! konflikt · ★ aktywna"},
        {"Detached draft", "Osobna kopia szkicu"}, {"Draft", "Szkic"}, {"Disk only", "Tylko dysk"},
        {" · Append keeps open tab", " · Dołącz zachowa otwartą kartę"},
        {"Untitled", "Bez nazwy"}, {"Original", "Oryginał"}, {"Edited", "Zmieniony"},
        {"Different parent folder", "Inny katalog nadrzędny"}, {"Moved original", "Przeniesiony oryginał"},
        {"Replaced / different contents", "Podmieniony lub inna zawartość"},
        {"Version or permissions changed", "Zmieniono wersję lub uprawnienia"},
        {"Missing, inaccessible or changing", "Brak, niedostępny lub w trakcie zmiany"},
        {"Locate moved document", "Wskaż przeniesiony dokument"},
        {"Enter a unique name (1–96 bytes).", "Wpisz unikatową nazwę (1–96 bajtów)."},
        {"Workspace list changed. Refresh first.", "Lista przestrzeni zmieniła się. Odśwież ją."},
        {"Workspace limit: 128 names, 12 MiB total.", "Limit przestrzeni: 128 nazw, łącznie 12 MiB."},
        {"Cannot read or publish workspaces. Refresh to retry.", "Błąd odczytu lub zapisu przestrzeni. Odśwież, aby ponowić."},
        {"Source changed. Review again.", "Źródło uległo zmianie. Ponów przegląd."},
        {"Finish pending operations and Save All (Ctrl+Alt+S) before replacing.", "Dokończ operacje i zapisz wszystko (Ctrl+Alt+S) przed zastąpieniem."},
        {"Select documents first.", "Wybierz dokumenty."}, {"Checking workspace…", "Sprawdzanie przestrzeni…"},
        {"Close current tabs and restore selection?", "Zamknąć bieżące karty i przywrócić wybrane?"},
        {"Delete workspace and its private drafts?", "Usunąć przestrzeń i jej własne szkice?"},
        {"Replace saved tabs and drafts with current tabs?", "Zastąpić zapisane karty i szkice bieżącymi kartami?"},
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
