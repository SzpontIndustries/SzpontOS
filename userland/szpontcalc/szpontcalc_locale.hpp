/* SzpontCalc session language and presentation strings. */
#pragma once

#include <SzpontUI/Theme/Theme.hpp>
#include <cstdlib>
#include <string>
#include <string_view>

namespace CalcDocument {
// ThemeManager publishes immutable snapshots, including LC_ALL/LC_MESSAGES
// overrides. Workers can read them without borrowing strings from the UI.
inline bool is_polish(std::string_view locale) {
    return locale == "pl" || locale.substr(0, 3) == "pl_";
}

inline bool polish(const SzpontUI::ThemeManager::Region &region = SzpontUI::ThemeManager::instance().region()) {
    return is_polish(region->messages);
}

namespace Msg {
struct Message {
    const char *english = "";
    const char *polish_text = "";
    bool empty() const { return !*english; }
    const char *operator()(const SzpontUI::ThemeManager::Region &region = SzpontUI::ThemeManager::instance().region()) const {
        return polish(region) ? polish_text : english;
    }
};

inline constexpr Message preserve_expression{"Cannot preserve expression in worksheet.", "Nie można zachować wyrażenia w arkuszu."};
inline constexpr Message check_decimal{"Check decimal mark.", "Sprawdź separator dziesiętny."};
inline constexpr Message problems{"Problems…", "Problemy…"};
inline constexpr Message recheck{"Recheck", "Sprawdź ponownie"};
inline constexpr Message accept_preview{"Use preview", "Przyjmij podgląd"};
inline constexpr Message replaced_source{"File replaced", "Plik podmieniony"};
inline constexpr Message edit_failed{"Cannot open this version in SzpontEdit. Recheck the source.",
                                     "Nie można otworzyć tej wersji w SzpontEdit. Sprawdź źródło ponownie."};
inline constexpr Message decimal_mark{"Decimal mark", "Separator dziesiętny"};
inline constexpr Message changed_import{"The source changed. Reload it to review the current version?", "Źródło zmieniło się. Wczytać ponownie, aby sprawdzić aktualną wersję?"};
inline constexpr Message import_new{"Import to new sheet", "Importuj do nowego arkusza"};
inline constexpr Message relative_paths{"Read files and subfolders only within each manifest's folder or choose a shared base?",
                                        "Czytać pliki i podfoldery tylko w folderze każdego manifestu czy wybrać wspólną bazę?"};
inline constexpr Message outside_base{"Path outside the approved base", "Ścieżka poza zatwierdzoną bazą"};
inline constexpr Message import_link{"Symlink or cycle blocked", "Zablokowano dowiązanie lub cykl"};
inline constexpr Message scan_project{"Scanning worksheets… Esc to cancel", "Wyszukiwanie arkuszy… Esc anuluje"};
inline constexpr Message retry_project{"Rescan project", "Ponów skanowanie"};
inline constexpr Message overlap{"Duplicate or overlapping tree skipped", "Pominięto duplikat lub wspólną gałąź"};
inline constexpr Message import_depth{"Folder depth exceeds 16", "Głębokość folderów przekracza 16"};
inline constexpr Message manifest_folder{"Manifest folder", "Folder manifestu"};
inline constexpr Message choose_base{"Choose base…", "Wybierz bazę…"};
inline constexpr Message repair_source{"Repair source", "Napraw źródło"};
inline constexpr Message choose_file{"Choose file…", "Wybierz plik…"};
inline constexpr Message one_sheet{"Choose one worksheet.", "Wybierz jeden arkusz."};

struct Count {
    Message one, many;
    const char *few;

    std::string operator()(size_t n) const {
        const bool small_plural = n % 10 >= 2 && n % 10 <= 4 && (n % 100 < 12 || n % 100 > 14);
        const char *suffix = n == 1 ? one() : polish() && small_plural ? few : many();
        return std::to_string(n) + suffix;
    }
};

inline constexpr Count row_count{{" row", " wiersz"}, {" rows", " wierszy"}, " wiersze"};
inline constexpr Count conflicts{{" conflict", " konflikt"}, {" conflicts", " konfliktów"}, " konflikty"};
inline constexpr Count calculations{{" calculation", " obliczenie"}, {" calculations", " obliczeń"}, " obliczenia"};
inline constexpr Count hard_links{{" hard link", " dowiązanie twarde"},
                                  {" hard links", " dowiązań twardych"}, " dowiązania twarde"};
inline constexpr Count sources_selected{{" source selected", " źródło wybrane"},
                                        {" sources selected", " wybranych źródeł"}, " wybrane źródła"};
inline constexpr Count invalid{{" invalid", " błędny"}, {" invalid", " błędnych"}, " błędne"};
inline constexpr Count valid{{" valid", " poprawny"}, {" valid", " poprawnych"}, " poprawne"};
inline constexpr Message record{"Record ", "Rekord "};
inline constexpr Message saved_sheet{"Last save…", "Zapis…"};
inline constexpr Message exports_prompt{"Exports…", "Eksporty…"};
inline constexpr Message last_exports{"Last confirmed exports", "Ostatnie potwierdzone eksporty"};
inline constexpr Message reveal_file{"Show in Szponter", "Pokaż w Szponterze"};
inline constexpr Message edit_file{"Open in SzpontEdit", "Otwórz w SzpontEdit"};
inline constexpr Message export_details{"Details…", "Szczegóły…"};
inline constexpr Message no_saved_sheet{"Save a worksheet first.", "Najpierw zapisz arkusz."};
inline constexpr Message no_exports{"Export a CSV, TSV or TXT file first.", "Najpierw wyeksportuj plik CSV, TSV lub TXT."};
inline constexpr Message saved_only{"Last saved worksheet. Unsaved edits are excluded.",
    "Ostatnio zapisany arkusz. Nie zawiera niezapisanych zmian."};
inline constexpr Message export_only{"The saved file excludes later worksheet edits.",
    "Zapisany plik nie zawiera późniejszych zmian arkusza."};
inline constexpr Message handoff_changed{"File or folder changed or unavailable. Only identical content can be used.",
    "Plik lub katalog zmienił się lub jest niedostępny. Wymagana jest identyczna treść."};
inline constexpr Message verify_again{"Verify again", "Sprawdź ponownie"};
inline constexpr Message locate_publication{"Locate the published file", "Wskaż opublikowany plik"};
inline constexpr Message handoff_failed{"Launch failed. Retry with the same saved file?",
    "Nie udało się uruchomić aplikacji. Ponowić z tym samym plikiem?"};
inline constexpr Message retry_launch{"Retry", "Ponów"};

inline constexpr Message enter_a_valid_expression{"Enter a valid expression.", "Wpisz poprawne wyrażenie."};
inline constexpr Message cannot_divide_by_zero{"Cannot divide by zero.", "Nie można dzielić przez zero."};
inline constexpr Message the_expression_is_nested_too{
    "The expression is nested too deeply.",
    "Zbyt wiele poziomów zagnieżdżenia wyrażenia."};
inline constexpr Message a_closing_parenthesis_is_missing{
    "A closing parenthesis is missing.",
    "Brakuje nawiasu zamykającego."};
inline constexpr Message invalid_or_out_of_range{
    "Invalid or out-of-range number.",
    "Niepoprawna liczba lub wartość poza zakresem."};
inline constexpr Message expected_expression_result{
    "Expected expression = result.",
    "Oczekiwano zapisu: wyrażenie = wynik."};
inline constexpr Message expected_digits_after_decimal_separator{
    "Expected digits after decimal separator.",
    "Po separatorze dziesiętnym muszą wystąpić cyfry."};
inline constexpr Message invalid_saved_result{"Invalid saved result.", "Niepoprawny zapisany wynik."};
inline constexpr Message clipboard_exceeds_the_1_mib{
    "Clipboard exceeds the 1 MiB worksheet limit.",
    "Zawartość schowka przekracza limit arkusza (1 MiB)."};
inline constexpr Message expected_utf_8_clipboard_text{
    "Expected UTF-8 clipboard text without NUL.",
    "Schowek powinien zawierać tekst UTF-8 bez znaku NUL."};
inline constexpr Message too_many_clipboard_rows_4096{
    "Too many clipboard rows (4096 maximum).",
    "Za dużo wierszy w schowku (maksymalnie 4096)."};
inline constexpr Message mismatch_calculated{"Mismatch · calculated ", "Rozbieżność · obliczono "};
inline constexpr Message pasted{" · pasted ", " · wklejono "};
inline constexpr Message no_calculations_on_the_clipboard{
    "No calculations on the clipboard.",
    "Brak obliczeń w schowku."};
inline constexpr Message line{"Line ", "Wiersz "};
inline constexpr Message invalid_worksheet_text{"Invalid worksheet text.", "Niepoprawny tekst arkusza."};
inline constexpr Message expected_szpontcalc_1_on_line{
    "Expected SzpontCalc 1 on line 1.",
    "W pierwszym wierszu oczekiwano nagłówka SzpontCalc 1."};
inline constexpr Message worksheet_limit_exceeded{"Worksheet limit exceeded.", "Przekroczono limit arkusza."};

inline constexpr Message calculator{"Calculator", "Kalkulator"};
inline constexpr Message enter_an_expression_e_g{"Enter an expression, e.g. ", "Wpisz wyrażenie, np. "};
inline constexpr Message finish_or_cancel_the_current{
    "Finish or cancel the current input first.",
    "Najpierw zakończ lub anuluj wpisywanie."};
inline constexpr Message new_label{"New", "Nowy"};
inline constexpr Message open_prompt{"Open…", "Otwórz…"};
inline constexpr Message save{"Save", "Zapisz"};
inline constexpr Message save_as_prompt{"Save As…", "Zapisz jako…"};
inline constexpr Message drafts{"Drafts", "Szkice"};
inline constexpr Message import_label_prompt{"Import…", "Importuj…"};
inline constexpr Message export_label_prompt{"Export…", "Eksportuj…"};
inline constexpr Message sheets_prompt{"Sheets…", "Arkusze…"};
inline constexpr Message recent{"Recent", "Ostatnie"};
inline constexpr Message versions{"Versions", "Wersje"};
inline constexpr Message import_label{"Import", "Import"};
inline constexpr Message add_text_calculations_or_open{
    "Add text calculations or open an independent working copy?",
    "Dodać obliczenia z tekstu czy otworzyć niezależną kopię roboczą?"};
inline constexpr Message working_copy_prompt{"Working copy…", "Kopia robocza…"};
inline constexpr Message text_prompt{"Text…", "Tekst…"};
inline constexpr Message export_label{"Export", "Eksport"};
inline constexpr Message export_rows_as_a_worksheet{
    "Export rows as a worksheet, TXT or TSV.\nWorking copies also include input and history.",
    "Eksportuj wiersze jako arkusz, TXT lub TSV.\nKopia robocza zawiera też wpis i historię."};
inline constexpr Message select_rows_prompt{"Select rows…", "Wybierz wiersze…"};
inline constexpr Message edit{"Edit", "Edytuj"};
inline constexpr Message insert{"Insert", "Wstaw"};
inline constexpr Message delete_label{"Delete", "Usuń"};
inline constexpr Message up{"Up", "W górę"};
inline constexpr Message down{"Down", "W dół"};
inline constexpr Message undo{"Undo", "Cofnij"};
inline constexpr Message redo{"Redo", "Ponów"};
inline constexpr Message templates_prompt{"Templates…", "Szablony…"};
inline constexpr Message unresolved_worksheet{"Unresolved worksheet", "Niezapisany arkusz"};
inline constexpr Message keep_calculations_and_unfinished_input{
    "Keep calculations and unfinished input for recovery at next start?",
    "Zachować obliczenia i niedokończony wpis do odzyskania przy następnym uruchomieniu?"};
inline constexpr Message keep_draft{"Keep draft", "Zachowaj szkic"};
inline constexpr Message cannot_keep_draft{"Cannot keep draft", "Nie można zachować szkicu"};
inline constexpr Message save_a_copy_or_retry{
    "Save a copy or retry before closing.",
    "Przed zamknięciem zapisz kopię lub spróbuj ponownie."};
inline constexpr Message cannot_start_worksheet_i_o{
    "Cannot start worksheet I/O. Save and recovery unavailable.",
    "Nie można uruchomić obsługi plików. Zapis i odzyskiwanie są niedostępne."};
inline constexpr Message drop_at_most_256_files{"Drop at most 256 files.", "Upuść najwyżej 256 plików."};
inline constexpr Message cannot_start_another_calculator_open{
    "Cannot start another calculator. Open the exported file manually.",
    "Nie można uruchomić kolejnego kalkulatora. Otwórz wyeksportowany plik ręcznie."};
inline constexpr Message save_worksheet_prompt{"Save worksheet…", "Zapisz arkusz…"};
inline constexpr Message insert_before_row{"Insert before row ", "Wstaw przed wierszem "};
inline constexpr Message edit_row{"Edit row ", "Edytuj wiersz "};
inline constexpr Message enter_to_apply_esc_to{"Enter to apply, Esc to cancel", "Enter: zastosuj, Esc: anuluj"};
inline constexpr Message history{"History · ", "Historia · "};

inline constexpr Message disk_version_changed_or_unavailable{
    "Disk version changed or unavailable",
    "Wersja na dysku zmieniła się lub jest niedostępna"};
inline constexpr Message local_rows_and_merge_choices{
    "Local rows and merge choices kept.",
    "Zachowano lokalne wiersze i decyzje scalania."};
inline constexpr Message review_out_of_date{"Review out of date", "Podgląd jest nieaktualny"};
inline constexpr Message refresh{"Refresh", "Odśwież"};
inline constexpr Message save_copy_prompt{"Save copy…", "Zapisz kopię…"};
inline constexpr Message cancel{"Cancel", "Anuluj"};
inline constexpr Message worksheet_i_o_unavailable{
    "Worksheet I/O unavailable.",
    "Obsługa plików arkusza jest niedostępna."};
inline constexpr Message untitled{"Untitled", "Bez nazwy"};
inline constexpr Message missing{" [missing]", " [brak pliku]"};
inline constexpr Message replaced{" [replaced]", " [zastąpiono]"};
inline constexpr Message changed_or_unavailable{" [changed or unavailable]", " [zmieniono lub niedostępny]"};
inline constexpr Message draft_failed{" [draft failed]", " [błąd zapisu szkicu]"};
inline constexpr Message history_unavailable{" [history unavailable]", " [historia niedostępna]"};
inline constexpr Message retry_save{" [retry Save]", " [ponów zapis]"};
inline constexpr Message calculator_detail{" — Calculator", " — Kalkulator"};
inline constexpr Message could_not_remove_previous_draft{
    "Could not remove previous draft. Retry.",
    "Nie można usunąć poprzedniego szkicu. Spróbuj ponownie."};
inline constexpr Message worksheet_or_folder_changed{
    "Worksheet or folder changed",
    "Arkusz lub folder zmienił się"};
inline constexpr Message inspect_the_current_file_before{
    "Inspect the current file before opening it?\n",
    "Sprawdzić bieżący plik przed otwarciem?\n"};
inline constexpr Message inspect{"Inspect", "Sprawdź"};
inline constexpr Message collection_changed_select_it_again{
    "Collection changed. Select it again.",
    "Kolekcja zmieniła się. Wybierz ją ponownie."};
inline constexpr Message working_copy_changed_open_again{
    "Working copy changed. Open again.",
    "Kopia robocza zmieniła się. Otwórz ją ponownie."};
inline constexpr Message cannot_store_imported_draft_worksheet{
    "Cannot store imported draft. Worksheet kept.",
    "Nie można zapisać importowanego szkicu. Zachowano arkusz."};
inline constexpr Message cannot_locate_working_folder{
    "Cannot locate working folder.",
    "Nie można odnaleźć folderu roboczego."};
inline constexpr Message invalid_incomplete_or_unsupported_working{
    "Invalid, incomplete or unsupported working copy.",
    "Niepoprawna, niepełna lub nieobsługiwana kopia robocza."};
inline constexpr Message local_edits_kept_open_again{
    "Local edits kept. Open again.",
    "Zachowano lokalne zmiany. Otwórz ponownie."};
inline constexpr Message import_this_version_as_an{
    "Import this version as an untitled worksheet?\n",
    "Zaimportować tę wersję jako arkusz bez nazwy?\n"};
inline constexpr Message current_working_copy{"Current working copy", "Bieżąca kopia robocza"};
inline constexpr Message worksheet_exceeds_size_limit{
    "Worksheet exceeds size limit.",
    "Arkusz przekracza limit rozmiaru."};
inline constexpr Message first_difference_on_line{"First difference on line ", "Pierwsza różnica w wierszu "};
inline constexpr Message open_with_recalculated_results_marked{
    ".\nOpen with recalculated results marked !?",
    ".\nOtworzyć i oznaczyć przeliczone wyniki symbolem „!”?"};
inline constexpr Message open_this_version{"Open this version (", "Otworzyć tę wersję ("};
inline constexpr Message saved_results_differ{"Saved results differ", "Zapisane wyniki różnią się"};
inline constexpr Message current_worksheet{"Current worksheet", "Bieżący arkusz"};
inline constexpr Message different_file_replace_history_entry{
    "Different file · replace history entry?",
    "Inny plik · zastąpić wpis historii?"};
inline constexpr Message worksheet_contents_changed{
    "Worksheet contents changed",
    "Zawartość arkusza zmieniła się"};
inline constexpr Message confirm_new_location{"Confirm new location", "Potwierdź nową lokalizację"};
inline constexpr Message recalculate{"Recalculate", "Przelicz"};
inline constexpr Message open{"Open", "Otwórz"};
inline constexpr Message back{"Back", "Wstecz"};

inline constexpr Message save_the_worksheet_first{"Save the worksheet first.", "Najpierw zapisz arkusz."};
inline constexpr Message saved_versions{"Saved versions", "Zapisane wersje"};
inline constexpr Message no_earlier_saves_for_this{
    "No earlier saves for this worksheet.",
    "Brak wcześniejszych zapisów tego arkusza."};
inline constexpr Message before_save{"Before save · ", "Przed zapisem · "};
inline constexpr Message bytes{" bytes", " B"};
inline constexpr Message saved_versions_newest_first{
    "Saved versions · newest first",
    "Zapisane wersje · od najnowszej"};
inline constexpr Message compare{"Compare", "Porównaj"};
inline constexpr Message of{" of ", " z "};
inline constexpr Message changes_selected_ctrl_click_to{
    " changes selected · Ctrl+click to toggle · Ctrl+A all",
    " zmian wybrano · Ctrl+klik: przełącz · Ctrl+A: wszystkie"};
inline constexpr Message add{"Add", "Dodaj"};
inline constexpr Message replace{"Replace", "Zastąp"};
inline constexpr Message recalculated{" · recalculated", " · przeliczono"};
inline constexpr Message saved{" · Saved ", " · Zapisano "};
inline constexpr Message append_at_end{"Append at end", "Dopisz na końcu"};
inline constexpr Message before_local_row{"Before local row ", "Przed lokalnym wierszem "};
inline constexpr Message local{"Local ", "Lokalnie "};
inline constexpr Message preview{"Preview", "Podgląd"};
inline constexpr Message save_version_prompt{"Save version…", "Zapisz wersję…"};
inline constexpr Message unfinished_input{"Unfinished input", "Niedokończony wpis"};
inline constexpr Message finish_or_cancel_input_before{
    "Finish or cancel input before restoring.",
    "Przed przywróceniem zakończ lub anuluj wpisywanie."};
inline constexpr Message worksheet_changed_compare_again{
    "Worksheet changed. Compare again.",
    "Arkusz zmienił się. Porównaj ponownie."};
inline constexpr Message worksheet_limit{"Worksheet limit", "Limit arkusza"};
inline constexpr Message select_fewer_rows_or_include{
    "Select fewer rows or include deletions (4096 rows, 1 MiB maximum).",
    "Wybierz mniej wierszy lub uwzględnij usunięcia (maks. 4096 wierszy, 1 MiB)."};
inline constexpr Message recalculated_detail{"Recalculated", "Przeliczono"};
inline constexpr Message local_preview_one_undo{"Local preview · one Undo", "Podgląd lokalny · jedno cofnięcie"};
inline constexpr Message no_change{"No change", "Bez zmian"};
inline constexpr Message empty_worksheet{"Empty worksheet", "Pusty arkusz"};
inline constexpr Message all_local_rows_will_be{
    "All local rows will be removed.",
    "Wszystkie lokalne wiersze zostaną usunięte."};
inline constexpr Message restore_locally{"Restore locally", "Przywróć lokalnie"};
inline constexpr Message selection{"Selection", "Zaznaczenie"};
inline constexpr Message invalid_version{"Invalid version", "Niepoprawna wersja"};

inline constexpr Message no_project_folder{"No project folder", "Brak folderu projektu"};
inline constexpr Message select_a_worksheet_inside_a{
    "Select a worksheet inside a project folder.",
    "Wybierz arkusz w folderze projektu."};
inline constexpr Message keep_relative_path{"Keep relative path: ", "Zachowaj ścieżkę względną: "};
inline constexpr Message select_the_former_project_folder{
    "Select the former project folder",
    "Wybierz poprzedni folder projektu"};
inline constexpr Message new_folder_prompt{"New folder…", "Nowy folder…"};
inline constexpr Message select_the_moved_project_folder{
    "Select the moved project folder",
    "Wybierz przeniesiony folder projektu"};
inline constexpr Message resume_the_pending_repair_in{
    "Resume the pending repair in Recent first.",
    "Najpierw wznów naprawę w sekcji Ostatnie."};
inline constexpr Message project_repair{"Project repair", "Naprawa projektu"};
inline constexpr Message no_matching_entries_or_the{
    "No matching entries or the chosen folder changed. Choose again.",
    "Brak pasujących wpisów lub wybrany folder zmienił się. Wybierz ponownie."};
inline constexpr Message draft{"Draft", "Szkic"};
inline constexpr Message pinned{"Pinned", "Przypięte"};
inline constexpr Message same_file{" · Same file", " · Ten sam plik"};
inline constexpr Message changed_keep_old_base{
    " · Changed, keep old base",
    " · Zmieniono, zachowaj starą podstawę"};
inline constexpr Message unavailable{" · Unavailable", " · Niedostępny"};
inline constexpr Message ambiguous_link{" · Ambiguous link", " · Niejednoznaczne dowiązanie"};
inline constexpr Message different_file{" · Different file", " · Inny plik"};
inline constexpr Message already_in_recent{" · Already in Recent", " · Już w sekcji Ostatnie"};
inline constexpr Message damaged_undo_history{" · Damaged undo history", " · Uszkodzona historia cofania"};
inline constexpr Message repair_bindings{"Repair bindings · ", "Napraw powiązania · "};
inline constexpr Message selected{" selected", " zaznaczono"};
inline constexpr Message not_scanned{" not scanned", " pominięto przy skanowaniu"};
inline constexpr Message apply{"Apply", "Zastosuj"};
inline constexpr Message toggle{"Toggle", "Przełącz"};
inline constexpr Message folders_prompt{"Folders…", "Foldery…"};
inline constexpr Message bindings_repaired{" bindings repaired · ", " powiązań naprawiono · "};
inline constexpr Message stale_or_conflicting_entries_skipped{
    " stale or conflicting entries skipped.",
    " nieaktualnych lub sprzecznych wpisów pominięto."};
inline constexpr Message use_recent_resume_project_repair{
    "\nUse Recent → Resume project repair.",
    "\nUżyj Ostatnie → Wznów naprawę projektu."};
inline constexpr Message cannot_repair_this_binding{"Cannot repair this binding", "Nie można naprawić powiązania"};
inline constexpr Message choose_a_unique_readable_original{
    "Choose a unique, readable original file. No existing binding will be replaced.",
    "Wybierz jednoznaczny, czytelny plik oryginalny. Istniejące powiązania zostaną zachowane."};

inline constexpr Message resume{"Resume", "Wznów"};
inline constexpr Message disable_prompt{"Disable…", "Wyłącz…"};
inline constexpr Message enable{"Enable", "Włącz"};
inline constexpr Message worksheet_history{"Worksheet history", "Historia arkuszy"};
inline constexpr Message pinned_detail{"Pinned · ", "Przypięte · "};
inline constexpr Message unavailable_use_locate{"Unavailable · use Locate", "Niedostępny · użyj opcji Znajdź"};
inline constexpr Message file_or_folder_replaced{"File or folder replaced", "Plik lub folder zastąpiono"};
inline constexpr Message ready{"Ready", "Gotowy"};
inline constexpr Message contents_changed{"Contents changed", "Zawartość zmieniona"};
inline constexpr Message disable_worksheet_history_prompt{
    "Disable worksheet history…",
    "Wyłącz historię arkuszy…"};
inline constexpr Message enable_worksheet_history{"Enable worksheet history", "Włącz historię arkuszy"};
inline constexpr Message clear_all_recent_paths_including{
    "Clear all recent paths, including pins",
    "Wyczyść ostatnie ścieżki, także przypięte"};
inline constexpr Message remember_opened_and_saved_worksheets{
    "Remember opened and saved worksheets",
    "Zapamiętuj otwierane i zapisywane arkusze"};
inline constexpr Message resume_project_repair{"Resume project repair", "Wznów naprawę projektu"};
inline constexpr Message recheck_and_finish_selected_bindings{
    "Recheck and finish selected bindings",
    "Sprawdź ponownie i dokończ wybrane powiązania"};
inline constexpr Message recent_worksheets{"Recent worksheets", "Ostatnie arkusze"};
inline constexpr Message locate_prompt{"Locate…", "Znajdź…"};
inline constexpr Message manage_prompt{"Manage…", "Zarządzaj…"};
inline constexpr Message worksheet_unavailable{"Worksheet unavailable", "Arkusz niedostępny"};
inline constexpr Message use_locate_to_choose_a{
    "Use Locate to choose a worksheet.",
    "Użyj opcji Znajdź, aby wybrać arkusz."};
inline constexpr Message disable_worksheet_history{"Disable worksheet history?", "Wyłączyć historię arkuszy?"};
inline constexpr Message forget_all_paths_and_pins{
    "Forget all paths and pins for this account?\nWorksheets and drafts are kept.",
    "Usunąć wszystkie ścieżki i przypięcia tego konta?\nArkusze i szkice zostaną zachowane."};
inline constexpr Message disable{"Disable", "Wyłącz"};
inline constexpr Message recent_worksheet{"Recent worksheet", "Ostatni arkusz"};
inline constexpr Message unpin{"Unpin", "Odepnij"};
inline constexpr Message pin{"Pin", "Przypnij"};
inline constexpr Message remove{"Remove", "Usuń"};
inline constexpr Message same_file_detail{"Same file", "Ten sam plik"};
inline constexpr Message same_file_contents_changed{
    "Same file · contents changed",
    "Ten sam plik · zmieniona zawartość"};
inline constexpr Message previous_path{"Previous path: ", "Poprzednia ścieżka: "};
inline constexpr Message locate_recent_worksheet{"Locate recent worksheet", "Znajdź ostatni arkusz"};
inline constexpr Message relink_prompt{"Relink…", "Powiąż…"};
inline constexpr Message browse_prompt{"Browse…", "Przeglądaj…"};
inline constexpr Message project_prompt{"Project…", "Projekt…"};

inline constexpr Message restore{"Restore", "Przywróć"};
inline constexpr Message new_draft{"New draft", "Nowy szkic"};
inline constexpr Message interrupted_project_repair{"Interrupted project repair", "Przerwana naprawa projektu"};
inline constexpr Message resume_the_selected_bindings_drafts{
    "Resume the selected bindings? Drafts remain available from Drafts.",
    "Wznowić wybrane powiązania? Szkice pozostaną dostępne w sekcji Szkice."};
inline constexpr Message cannot_access_private_drafts_folder{
    "Cannot access private drafts folder.",
    "Brak dostępu do prywatnego folderu szkiców."};
inline constexpr Message missing_file{" · missing file", " · brak pliku"};
inline constexpr Message replaced_file{" · replaced file", " · plik zastąpiono"};
inline constexpr Message check_disk{" · check disk", " · sprawdź dysk"};
inline constexpr Message damaged_history{" · damaged history", " · uszkodzona historia"};
inline constexpr Message saved_rows{" · saved rows", " · zapisane wiersze"};
inline constexpr Message undo_detail{" · Undo", " · Cofnij"};
inline constexpr Message redo_detail{" · Redo", " · Ponów"};
inline constexpr Message merge_in_progress{" · merge in progress", " · scalanie w toku"};
inline constexpr Message retry_save_detail{" · retry Save", " · ponów zapis"};
inline constexpr Message insert_before{" · insert before ", " · wstaw przed "};
inline constexpr Message edit_row_detail{" · edit row ", " · edytuj wiersz "};
inline constexpr Message deleted{"Deleted ", "Usunięto "};
inline constexpr Message deleted_drafts_unavailable{"Deleted drafts unavailable", "Usunięte szkice niedostępne"};
inline constexpr Message no_available_drafts{"No available drafts.", "Brak dostępnych szkiców."};
inline constexpr Message recover_worksheets{"Recover worksheets", "Odzyskaj arkusze"};
inline constexpr Message drafts_and_deleted_worksheets{
    "Drafts and deleted worksheets",
    "Szkice i usunięte arkusze"};
inline constexpr Message draft_unavailable{"Draft unavailable", "Szkic niedostępny"};
inline constexpr Message draft_changed_or_in_use{
    "Draft changed or in use. Refresh Drafts.",
    "Szkic zmienił się lub jest używany. Odśwież szkice."};
inline constexpr Message restore_to_drafts_or_create{
    "Restore to Drafts or create an independent untitled draft.",
    "Przywróć do szkiców lub utwórz niezależny szkic bez nazwy."};
inline constexpr Message unfinished_expression{"Unfinished expression", "Niedokończone wyrażenie"};
inline constexpr Message display{"Display", "Wyświetlacz"};
inline constexpr Message deleted_draft_calculation_history{
    "Deleted draft · calculation history",
    "Usunięty szkic · historia obliczeń"};
inline constexpr Message delete_label_prompt{"Delete…", "Usuń…"};
inline constexpr Message draft_recovery{"Draft recovery", "Odzyskiwanie szkicu"};
inline constexpr Message invalid_draft_calculation_draft_kept{
    "Invalid draft calculation. Draft kept.",
    "Niepoprawne obliczenie w szkicu. Szkic zachowano."};
inline constexpr Message recovered_worksheet_rows_and_input{
    "Recovered worksheet rows and input; undo history was damaged.",
    "Odzyskano wiersze i wpis. Historia cofania była uszkodzona."};

inline constexpr Message inspect_prompt{"Inspect…", "Sprawdź…"};
inline constexpr Message compare_prompt{"Compare…", "Porównaj…"};
inline constexpr Message recreate_prompt{"Recreate…", "Odtwórz…"};
inline constexpr Message recreate_from_local_rows_original{
    "Recreate from local rows · original name free",
    "Odtwórz z lokalnych wierszy · pierwotna nazwa wolna"};
inline constexpr Message compare_replacement_with_local_calculations{
    "Compare replacement with local calculations",
    "Porównaj nowy plik z lokalnymi obliczeniami"};
inline constexpr Message same_file_inspect_new_location{
    "Same file · inspect new location",
    "Ten sam plik · sprawdź nową lokalizację"};
inline constexpr Message same_file_version_changed{
    "Same file · version changed",
    "Ten sam plik · zmieniona wersja"};
inline constexpr Message unfinished_input_kept{"Unfinished input kept", "Zachowano niedokończony wpis"};
inline constexpr Message worksheet_missing{"Worksheet missing", "Brak arkusza"};
inline constexpr Message worksheet_replaced{"Worksheet replaced", "Arkusz zastąpiono"};
inline constexpr Message locate_moved_worksheet{"Locate moved worksheet", "Znajdź przeniesiony arkusz"};
inline constexpr Message locate_worksheet{"Locate worksheet", "Znajdź arkusz"};
inline constexpr Message choose_one_worksheet{"Choose one worksheet.", "Wybierz jeden arkusz."};
inline constexpr Message invalid_location{"Invalid location", "Niepoprawna lokalizacja"};
inline constexpr Message choose_another_file{"Choose another file.", "Wybierz inny plik."};
inline constexpr Message cannot_use_this_worksheet{"Cannot use this worksheet", "Nie można użyć tego arkusza"};
inline constexpr Message unrelated_worksheet{"Unrelated worksheet", "Niepowiązany arkusz"};
inline constexpr Message cancel_the_current_merge_before{
    "Cancel the current merge before comparing another file.",
    "Anuluj bieżące scalanie przed porównaniem innego pliku."};
inline constexpr Message different_file_and_base_rows{
    "Different file and base rows",
    "Inny plik i inne wiersze bazowe"};
inline constexpr Message possibly_unrelated_compare_with_local{
    "Possibly unrelated. Compare with local work?\n",
    "Arkusz może być niepowiązany. Porównać z lokalną wersją?\n"};
inline constexpr Message matching_rows_different_file{
    "Matching rows · different file",
    "Zgodne wiersze · inny plik"};
inline constexpr Message moved_worksheet_changed{"Moved worksheet changed", "Przeniesiony arkusz zmienił się"};
inline constexpr Message same_worksheet_found{"Same worksheet found", "Znaleziono ten sam arkusz"};
inline constexpr Message keep_local_work_and_review{
    "Keep local work and review disk changes?",
    "Zachować lokalne zmiany i przejrzeć zmiany na dysku?"};
inline constexpr Message use_this_copy_for_future{
    "Use this copy for future saves?",
    "Użyć tej kopii przy kolejnych zapisach?"};
inline constexpr Message use_this_location_for_future{
    "Use this location for future saves?",
    "Użyć tej lokalizacji przy kolejnych zapisach?"};
inline constexpr Message review{"Review", "Przejrzyj"};
inline constexpr Message relink{"Relink", "Powiąż"};
inline constexpr Message location_not_changed{"Location not changed", "Lokalizacja bez zmian"};
inline constexpr Message file_changed_locate_it_again{
    "File changed. Locate it again.",
    "Plik zmienił się. Znajdź go ponownie."};
inline constexpr Message cannot_update_the_recovery_draft{
    "Cannot update the recovery draft. Retry.",
    "Nie można zaktualizować szkicu odzyskiwania. Spróbuj ponownie."};
inline constexpr Message file_changed{"File changed", "Plik zmienił się"};
inline constexpr Message locate_the_worksheet_again{"Locate the worksheet again.", "Znajdź arkusz ponownie."};
inline constexpr Message different_file_reload_or_merge{
    "Different file · reload or merge to use this location",
    "Inny plik · wczytaj ponownie lub scal, aby użyć tej lokalizacji"};

inline constexpr Message cannot_load_external_worksheet{
    "Cannot load external worksheet",
    "Nie można wczytać zewnętrznego arkusza"};
inline constexpr Message absent{"(absent)", "(brak)"};
inline constexpr Message local_detail{"Local", "Lokalnie"};
inline constexpr Message disk{"Disk ", "Dysk "};
inline constexpr Message disk_detail{"Disk", "Dysk"};
inline constexpr Message concurrent_appends{"Concurrent appends", "Równoczesne dopisanie wierszy"};
inline constexpr Message keep_local_rows_followed_by{
    "Keep local rows followed by disk rows",
    "Zachowaj lokalne wiersze, a następnie wiersze z dysku"};
inline constexpr Message all_calculation_rows_match{
    "All calculation rows match.",
    "Wszystkie wiersze obliczeń są zgodne."};
inline constexpr Message file_identity_or_formatting_changed{
    "File identity or formatting changed.",
    "Zmieniono tożsamość pliku lub formatowanie."};
inline constexpr Message on_disk{" on disk", " na dysku"};
inline constexpr Message saving_after_review_will_ask{
    "Saving after review will ask before replacing just this name.",
    "Zapis po przeglądzie wymaga potwierdzenia zastąpienia tylko tej nazwy."};
inline constexpr Message back_finish_or_cancel_row{
    "Back: finish or cancel row edit before merging",
    "Wstecz: przed scalaniem zakończ lub anuluj edycję wiersza"};
inline constexpr Message worksheet_unavailable_local_rows_kept{
    "Worksheet unavailable · local rows kept",
    "Arkusz niedostępny · zachowano lokalne wiersze"};
inline constexpr Message external_change_reload_from_disk{
    "External change · reload from disk?",
    "Zmiana zewnętrzna · wczytać ponownie z dysku?"};
inline constexpr Message external_change_no_base_save{
    "External change · no base, save a copy",
    "Zmiana zewnętrzna · brak podstawy, zapisz kopię"};
inline constexpr Message external_change{"External change · ", "Zmiana zewnętrzna · "};
inline constexpr Message reload_prompt{"Reload…", "Wczytaj…"};
inline constexpr Message resolve_prompt{"Resolve…", "Rozwiąż…"};
inline constexpr Message preview_prompt{"Preview…", "Podgląd…"};
inline constexpr Message base{"Base ", "Podstawa "};
inline constexpr Message deleted_detail{"(deleted)", "(usunięto)"};
inline constexpr Message imported_disk_rows{"Imported disk rows", "Zaimportowane wiersze z dysku"};
inline constexpr Message insert_at_row{"Insert at row ", "Wstaw w wierszu "};
inline constexpr Message conflict_at_row{"Conflict at row ", "Konflikt w wierszu "};
inline constexpr Message use_local{"Use local", "Użyj lokalnych"};
inline constexpr Message use_disk{"Use disk", "Użyj z dysku"};
inline constexpr Message use_imported{"Use imported", "Użyj importowanych"};
inline constexpr Message keep_both{"Keep both", "Zachowaj oba"};
inline constexpr Message all_calculations_removed{"All calculations removed", "Usunięto wszystkie obliczenia"};
inline constexpr Message unfinished_input_kept_detail{"Unfinished input (kept)", "Niedokończony wpis (zachowany)"};
inline constexpr Message invalid_or_oversized_merge{
    "Invalid or oversized merge",
    "Niepoprawny lub zbyt duży wynik scalania"};
inline constexpr Message revise_choices_or_save_a{
    "Revise choices or save a local copy.",
    "Zmień wybór lub zapisz lokalną kopię."};
inline constexpr Message merge_preview{"Merge preview · ", "Podgląd scalania · "};
inline constexpr Message revise_prompt{"Revise…", "Zmień wybór…"};
inline constexpr Message save_local_prompt{"Save local…", "Zapisz lokalne…"};
inline constexpr Message cannot_apply_the_new_worksheet{
    "Cannot apply the new worksheet rows.",
    "Nie można zastosować nowych wierszy arkusza."};
inline constexpr Message worksheet_not_changed{"Worksheet not changed", "Arkusz bez zmian"};

inline constexpr Message select_history_rows_to_copy{
    "Select history rows to copy.",
    "Wybierz wiersze historii do skopiowania."};
inline constexpr Message cannot_copy_calculations_to_the{
    "Cannot copy calculations to the clipboard.",
    "Nie można skopiować obliczeń do schowka."};
inline constexpr Message paste_prompt{"Paste…", "Wklej…"};
inline constexpr Message clipboard_changed_paste_again{
    "Clipboard changed. Paste again.",
    "Schowek zmienił się. Wklej ponownie."};
inline constexpr Message cannot_read_text_from_the{
    "Cannot read text from the clipboard.",
    "Nie można odczytać tekstu ze schowka."};
inline constexpr Message clipboard{"Clipboard", "Schowek"};
inline constexpr Message recalculated_count{" recalculated", " przeliczono"};
inline constexpr Message ctrl_a_all_valid{" · Ctrl+A all valid", " · Ctrl+A: wszystkie poprawne"};
inline constexpr Message append{"Append", "Dopisz"};
inline constexpr Message export_txt_prompt{"Export TXT…", "Eksportuj TXT…"};
inline constexpr Message replace_prompt{"Replace…", "Zastąp…"};
inline constexpr Message export_tsv_prompt{"Export TSV…", "Eksportuj TSV…"};
inline constexpr Message clear_selection{"Clear selection", "Wyczyść wybór"};
inline constexpr Message encoding_prompt{"Encoding…", "Kodowanie…"};

inline constexpr Message import_worksheets_txt_tsv_or{
    "Import worksheets, TXT, TSV or files0",
    "Importuj arkusze, TXT, TSV lub files0"};
inline constexpr Message import_cancelled{"Import cancelled", "Import anulowany"};
inline constexpr Message move_up{"Move up", "W górę"};
inline constexpr Message excluded{"Excluded", "Pominięto"};
inline constexpr Message worksheet{" · Worksheet", " · Arkusz"};
inline constexpr Message import_order{"Import order · ", "Kolejność importu · "};
inline constexpr Message preview_import_prompt{"Preview import…", "Podgląd importu…"};
inline constexpr Message include_exclude{"Include / exclude", "Uwzględnij / pomiń"};
inline constexpr Message accepted{" accepted · ", " przyjęto · "};
inline constexpr Message rejected{" rejected", " odrzucono"};
inline constexpr Message exclude_invalid_sheets{" · Exclude invalid sheets", " · Pomiń błędne arkusze"};
inline constexpr Message worksheet_limit_exceeded_detail{
    "Worksheet limit exceeded · ",
    "Przekroczono limit arkusza · "};
inline constexpr Message keep_duplicates{"Keep duplicates", "Zachowaj duplikaty"};
inline constexpr Message skip_duplicates{"Skip duplicates", "Pomiń duplikaty"};
inline constexpr Message cannot_preview{"Cannot preview", "Podgląd niedostępny"};
inline constexpr Message import_limit{"Import limit", "Limit importu"};

inline constexpr Message single_byte_encodings_require_manual{
    "Single-byte encodings require manual selection",
    "Kodowania jednobajtowe wymagają ręcznego wyboru"};
inline constexpr Message with_or_without_bom{"With or without BOM", "Z BOM lub bez"};
inline constexpr Message with_bom{"With BOM", "Z BOM"};
inline constexpr Message without_bom{"Without BOM", "Bez BOM"};
inline constexpr Message import_choose_source_encoding{
    "Import · choose source encoding",
    "Import · wybierz kodowanie źródła"};
inline constexpr Message export_choose_encoding{"Export · choose encoding", "Eksport · wybierz kodowanie"};
inline constexpr Message select_rows{"Select rows", "Wybierz wiersze"};
inline constexpr Message import_calculations{"Import calculations", "Importuj obliczenia"};
inline constexpr Message calculation_text{"Calculation text", "Tekst obliczeń"};
inline constexpr Message select_fewer_calculations{"Select fewer calculations.", "Wybierz mniej obliczeń."};
inline constexpr Message restore_cancelled{"Restore cancelled", "Przywracanie anulowane"};
inline constexpr Message source_or_worksheet_changed_check{
    "Source or worksheet changed. Check the files and retry.",
    "Źródło lub arkusz zmienił się. Sprawdź pliki i spróbuj ponownie."};
inline constexpr Message cannot_store_the_recovery_draft{
    "Cannot store the recovery draft. Retry.",
    "Nie można zapisać szkicu odzyskiwania. Spróbuj ponownie."};
inline constexpr Message worksheet_changed{"Worksheet changed", "Arkusz zmienił się"};
inline constexpr Message prepare_the_save_or_export{
    "Prepare the save or export again.",
    "Przygotuj zapis lub eksport ponownie."};

inline constexpr Message worksheet_templates{"Worksheet templates", "Szablony arkuszy"};
inline constexpr Message browse_account_templates_or_save{
    "Browse account templates or save completed rows.\nUnfinished input stays in this worksheet.",
    "Przeglądaj szablony konta lub zapisz gotowe wiersze.\nNiedokończony wpis pozostanie w arkuszu."};
inline constexpr Message save_as_template_prompt{"Save as template…", "Zapisz jako szablon…"};
inline constexpr Message calculate_a_row_before_saving{
    "Calculate a row before saving a template.",
    "Przed zapisaniem szablonu oblicz wynik wiersza."};
inline constexpr Message account_templates_folder_disabled_or{
    "Account Templates folder disabled or unavailable.",
    "Folder szablonów konta wyłączony lub niedostępny."};
inline constexpr Message browse_worksheet_templates{"Browse worksheet templates", "Przeglądaj szablony arkuszy"};
inline constexpr Message szpontcalc_worksheets{"SzpontCalc worksheets", "Arkusze SzpontCalc"};
inline constexpr Message choose_one_template{"Choose one template.", "Wybierz jeden szablon."};
inline constexpr Message choose_a_file_in_the{
    "Choose a file in the account Templates folder.",
    "Wybierz plik w folderze szablonów konta."};
inline constexpr Message use_template{"Use template", "Użyj szablonu"};
inline constexpr Message new_creates_an_untitled_copy{
    "New creates an untitled copy. Edit opens the original.\n",
    "Nowy tworzy kopię bez nazwy. Edycja otwiera oryginał.\n"};
inline constexpr Message new_from_template{"New from template", "Nowy z szablonu"};
inline constexpr Message edit_original{"Edit original", "Edytuj oryginał"};
inline constexpr Message template_changed_choose_it_again{
    "Template changed. Choose it again.",
    "Szablon zmienił się. Wybierz go ponownie."};
inline constexpr Message cannot_update_recovery_draft_worksheet{
    "Cannot update recovery draft. Worksheet kept.",
    "Nie można zaktualizować szkicu odzyskiwania. Zachowano arkusz."};

inline constexpr Message save_worksheet_as{"Save worksheet as", "Zapisz arkusz jako"};
inline constexpr Message szpontcalc_worksheet{"SzpontCalc worksheet", "Arkusz SzpontCalc"};
inline constexpr Message save_as_template_choose_a{
    "Save as template · choose a new name",
    "Zapisz jako szablon · wybierz nową nazwę"};
inline constexpr Message export_working_copy_includes_history{
    "Export working copy · includes history",
    "Eksportuj kopię roboczą · z historią"};
inline constexpr Message szpontcalc_working_copy{"SzpontCalc working copy", "Kopia robocza SzpontCalc"};
inline constexpr Message save_selected_calculations_as_worksheet{
    "Save selected calculations as worksheet",
    "Zapisz wybrane obliczenia jako arkusz"};
inline constexpr Message export_label_detail{"Export · ", "Eksport · "};
inline constexpr Message tab_separated_values{"Tab-separated values", "Wartości rozdzielone tabulatorami"};
inline constexpr Message choose_a_name_in_the{
    "Choose a name in the account Templates folder.",
    "Wybierz nazwę w folderze szablonów konta."};
inline constexpr Message name_already_in_use_choose{
    "Name already in use. Choose a new name.",
    "Nazwa jest zajęta. Wybierz nową."};
inline constexpr Message choose_a_different_name_for{
    "Choose a different name for the copy.",
    "Wybierz inną nazwę kopii."};
inline constexpr Message replace_existing_file{"Replace existing file?", "Zastąpić istniejący plik?"};
inline constexpr Message replace_all_contents_with_the{
    "Replace all contents with the selected calculations?\n",
    "Zastąpić całą zawartość wybranymi obliczeniami?\n"};
inline constexpr Message file_not_saved{"File not saved", "Nie zapisano pliku"};
inline constexpr Message save_elsewhere_prompt{"Save elsewhere…", "Zapisz gdzie indziej…"};
inline constexpr Message cannot_export{"Cannot export", "Nie można wyeksportować"};
inline constexpr Message working_copy_exceeds_the_format{
    "Working copy exceeds the format limits.",
    "Kopia robocza przekracza limity formatu."};
inline constexpr Message no_calculations_to_export{"No calculations to export.", "Brak obliczeń do eksportu."};

inline constexpr Message export_changed_or_unavailable_choose{
    "Export changed or unavailable. Choose the file again.",
    "Eksport zmienił się lub jest niedostępny. Wybierz plik ponownie."};
inline constexpr Message export_not_confirmed{"Export not confirmed", "Eksport niepotwierdzony"};
inline constexpr Message file_published_but_durability_or{
    "File published, but durability or identity is uncertain.\n",
    "Plik opublikowano, ale nie potwierdzono trwałości lub tożsamości.\n"};
inline constexpr Message retry_sync{"Retry sync", "Ponów synchronizację"};
inline constexpr Message pending_export{"Pending export", "Oczekujący eksport"};
inline constexpr Message keep_export{"Keep export", "Zachowaj eksport"};
inline constexpr Message close_export{"Keep this export for the next launch?", "Zachować eksport do następnego uruchomienia?"};
inline constexpr Message forget_export{"Discard this export? Any published file will remain in place.",
    "Odrzucić eksport? Opublikowany plik pozostanie na miejscu."};
inline constexpr Message volatile_export{"Recovery unconfirmed. Keep the app open until saved.",
    "Nie potwierdzono kopii odzyskiwania. Nie zamykaj aplikacji przed zapisem."};
inline constexpr Message journal_full{"Cannot update export recovery. Continue with the in-memory copy only?",
    "Nie można utrwalić eksportu. Kontynuować tylko z kopią w pamięci?"};
inline constexpr Message memory_only{"Use memory", "Tylko w pamięci"};
inline constexpr Message export_cleanup{"Cannot confirm removal of the export checkpoint.",
    "Nie można potwierdzić usunięcia kopii odzyskiwania eksportu."};
inline constexpr Message template_saved{"Template saved", "Zapisano szablon"};
inline constexpr Message use_templates_to_create_a{
    "Use Templates to create a new worksheet.\n",
    "Użyj szablonów, aby utworzyć nowy arkusz.\n"};
inline constexpr Message working_copy_exported{"Working copy exported", "Wyeksportowano kopię roboczą"};
inline constexpr Message open_the_copy_as_an{
    "Open the copy as an independent worksheet.",
    "Otwórz kopię jako niezależny arkusz."};
inline constexpr Message copy_saved{"Copy saved", "Zapisano kopię"};
inline constexpr Message saved_version_copied_current_worksheet{
    "Saved version copied. Current worksheet unchanged.",
    "Skopiowano zapisaną wersję. Bieżący arkusz bez zmian."};
inline constexpr Message local_calculation_rows_exported_unfinished{
    "Local calculation rows exported.\nUnfinished input stays in the worksheet.",
    "Wyeksportowano lokalne wiersze obliczeń.\nNiedokończony wpis pozostanie w arkuszu."};
inline constexpr Message export_complete{"Export complete", "Eksport zakończony"};
inline constexpr Message worksheet_saved{"Worksheet saved", "Zapisano arkusz"};
inline constexpr Message open_new_window{". Open in a new window?\n", ". Otworzyć w nowym oknie?\n"};
inline constexpr Message stay_here{"Stay here", "Zostań tutaj"};
inline constexpr Message templates_folder_changed_choose_the{
    "Templates folder changed. Choose the name again.",
    "Folder szablonów zmienił się. Wybierz nazwę ponownie."};
inline constexpr Message replace_all_worksheet_rows_with{
    "Replace all worksheet rows with ",
    "Zastąpić wszystkie wiersze arkusza wybranymi obliczeniami (liczba: "};
inline constexpr Message selected_calculations{" selected calculations?", ")?"};
inline constexpr Message replace_calculations{"Replace calculations?", "Zastąpić obliczenia?"};

inline constexpr Message select_a_file_or_use{
    "Select a file or use Locate.",
    "Wybierz plik lub użyj opcji Znajdź."};
inline constexpr Message recreate_missing_worksheet{"Recreate missing worksheet?", "Odtworzyć brakujący arkusz?"};
inline constexpr Message save_local_rows_only_if{
    "Save local rows only if the name is still free.\n",
    "Zapisz lokalne wiersze tylko wtedy, gdy nazwa jest nadal wolna.\n"};
inline constexpr Message keep_unfinished_input_and_undo{
    "Keep unfinished input and undo history locally.\n",
    "Zachowaj lokalnie niedokończony wpis i historię cofania.\n"};
inline constexpr Message recreate{"Recreate", "Odtwórz"};
inline constexpr Message permanently_delete_this_draft{
    "Permanently delete this draft?",
    "Trwale usunąć ten szkic?"};
inline constexpr Message its_unfinished_expression_and_calculation{
    "Its unfinished expression and calculation history cannot be recovered.",
    "Nie będzie można odzyskać niedokończonego wyrażenia ani historii obliczeń."};
inline constexpr Message delete_forever{"Delete forever", "Usuń trwale"};
inline constexpr Message manage_draft{"Manage draft", "Zarządzaj szkicem"};
inline constexpr Message repair_project_bindings_or_move{
    "Repair project bindings or move this snapshot to Deleted drafts?",
    "Naprawić powiązania projektu czy przenieść tę kopię do usuniętych szkiców?"};
inline constexpr Message archive{"Archive", "Archiwizuj"};
inline constexpr Message reload_from_disk{"Reload from disk?", "Wczytać ponownie z dysku?"};
inline constexpr Message load_the_recalculated_disk_rows{
    "Load the recalculated disk rows? Undo can restore the local rows.",
    "Wczytać przeliczone wiersze z dysku? Opcja Cofnij przywróci lokalne wiersze."};
inline constexpr Message load_the_disk_version_undo{
    "Load the disk version? Undo can restore the local rows.",
    "Wczytać wersję z dysku? Opcja Cofnij przywróci lokalne wiersze."};
inline constexpr Message reload{"Reload", "Wczytaj"};
inline constexpr Message merge_at_new_location{"Merge at new location?", "Scalić w nowej lokalizacji?"};
inline constexpr Message use_this_path_for_the{
    "Use this path for the draft and merge?\n",
    "Użyć tej ścieżki dla szkicu i scalania?\n"};
inline constexpr Message merge{"Merge", "Scal"};

inline constexpr Message unsaved_calculations{"Unsaved calculations", "Niezapisane obliczenia"};
inline constexpr Message save_the_worksheet_before_continuing{
    "Save the worksheet before continuing?",
    "Zapisać arkusz przed kontynuacją?"};
inline constexpr Message discard{"Discard", "Odrzuć"};
inline constexpr Message import_working_copy{"Import working copy", "Importuj kopię roboczą"};
inline constexpr Message open_worksheet{"Open worksheet", "Otwórz arkusz"};
inline constexpr Message calculate_before_saving_rows_only{
    "Calculate before saving? Rows only discards\nthe unfinished input after a successful save.",
    "Obliczyć przed zapisem? Opcja „Tylko wiersze” usunie\nniedokończony wpis po udanym zapisie."};
inline constexpr Message calculate{"Calculate", "Oblicz"};
inline constexpr Message rows_only{"Rows only", "Tylko wiersze"};
inline constexpr Message worksheet_published{"Worksheet published", "Opublikowano arkusz"};
inline constexpr Message recreated_worksheet_retrying_recovery_checkpoint{
    "Recreated worksheet. Retrying recovery checkpoint.",
    "Odtworzono arkusz. Ponawianie zapisu szkicu odzyskiwania."};
inline constexpr Message split_replaces_only_the_open{
    "Split replaces only the open name.\nOther names keep the old calculations.",
    "Rozdzielenie zastąpi tylko otwartą nazwę.\nPozostałe nazwy zachowają stare obliczenia."};
inline constexpr Message split_save{"Split & save", "Rozdziel i zapisz"};
inline constexpr Message save_not_confirmed{"Save not confirmed", "Zapis niepotwierdzony"};
inline constexpr Message file_published_but_sync_could{
    "File published, but sync could not be confirmed.\n",
    "Plik opublikowano, ale nie potwierdzono synchronizacji.\n"};
inline constexpr Message saved_but_the_recovery_draft{
    "Worksheet saved. Retry the recovery checkpoint only.",
    "Arkusz zapisany. Ponów tylko zapis szkicu odzyskiwania."};

inline constexpr Message insert_row{"Insert row", "Wstaw wiersz"};
inline constexpr Message apply_edit{"Apply edit", "Zastosuj zmianę"};
inline constexpr Message select_a_history_row_first{
    "Select a history row first.",
    "Najpierw wybierz wiersz historii."};
inline constexpr Message enter_an_expression{"Enter an expression.", "Wpisz wyrażenie."};
inline constexpr Message enter_a_single_expression{"Enter a single expression.", "Wpisz jedno wyrażenie."};
inline constexpr Message worksheet_full_save_and_start{
    "Worksheet full. Save and start a new one.",
    "Arkusz jest pełny. Zapisz go i rozpocznij nowy."};
inline constexpr Message copy_result{"Copy result", "Kopiuj wynik"};
inline constexpr Message copy_rows{"Copy rows", "Kopiuj wiersze"};
inline constexpr Message szpontcalc_invalid_worksheet_launch_request{
    "szpontcalc: invalid worksheet launch request\n",
    "szpontcalc: niepoprawne żądanie otwarcia arkusza\n"};

inline constexpr Message copy_at_most_256_worksheets{
    "Copy at most 256 worksheets at a time.",
    "Kopiuj najwyżej 256 arkuszy naraz."};
inline constexpr Message invalid_file_selection_or_non{
    "Invalid file selection or non-local URI.",
    "Niepoprawny wybór plików lub nielokalny URI."};
inline constexpr Message choose_an_accessible_local_file{
    "Choose an accessible local file without symbolic links.\n",
    "Wybierz dostępny plik lokalny bez dowiązań symbolicznych.\n"};
inline constexpr Message cannot_read_worksheet{"Cannot read worksheet.\n", "Nie można odczytać arkusza.\n"};
inline constexpr Message file_or_folder_changed_copy{
    "File or folder changed. Copy the worksheets again.\n",
    "Plik lub folder zmienił się. Skopiuj arkusze ponownie.\n"};

inline constexpr Message auto_bom_or_utf_8{"Auto (BOM or UTF-8)", "Automatycznie (BOM lub UTF-8)"};
inline constexpr Message unknown_encoding{"Unknown encoding", "Nieznane kodowanie"};
inline constexpr Message no_space_left_free_space{
    "Not enough free blocks. Free space and retry.",
    "Za mało wolnych bloków. Zwolnij miejsce i ponów próbę."};
inline constexpr Message no_inodes{"Not enough free inodes. Remove files and retry.",
    "Za mało wolnych inode. Usuń pliki i ponów próbę."};
inline constexpr Message quota_exceeded{"Storage quota exceeded.", "Przekroczono limit miejsca na dysku."};
inline constexpr Message read_only_volume{"Read-only volume.", "Wolumin tylko do odczytu."};
inline constexpr Message rescue_copy{"Save an independent copy on another volume", "Zapisz niezależną kopię na innym woluminie"};
inline constexpr Message rescued{"Copy saved. The original worksheet remains open.", "Zapisano kopię. Oryginalny arkusz pozostaje otwarty."};
inline constexpr Message permission_denied_or_read_only{
    "Permission denied or read-only file.",
    "Brak uprawnień lub plik tylko do odczytu."};
inline constexpr Message file_or_folder_changed_check{
    "File or folder changed. Check the path.",
    "Plik lub folder zmienił się. Sprawdź ścieżkę."};
inline constexpr Message worksheet_i_o_failed_error{
    "Worksheet I/O failed (error ",
    "Błąd odczytu lub zapisu arkusza (kod "};
inline constexpr Message choose_a_regular_worksheet_file{
    "Choose a regular worksheet file.",
    "Wybierz zwykły plik arkusza."};
inline constexpr Message published_folder_sync_failed_retry{
    "Published; durability unconfirmed. Retry sync.",
    "Opublikowano; trwałość niepotwierdzona. Ponów synchronizację."};
inline constexpr Message file_changed_reopen_it_or{
    "File changed. Reopen it or use Save As.",
    "Plik zmienił się. Otwórz ponownie lub użyj opcji Zapisz jako."};
inline constexpr Message protected_file_use_save_as{
    "Protected file. Use Save As.",
    "Plik chroniony. Użyj opcji Zapisz jako."};
inline constexpr Message multiple_hard_links_use_save{
    "Multiple hard links. Use Save As.",
    "Wiele dowiązań twardych. Użyj opcji Zapisz jako."};
inline constexpr Message version_history{"Version history: ", "Historia wersji: "};

inline constexpr Message cannot_access_the_recovery_folder{
    "Cannot access the recovery folder.",
    "Brak dostępu do folderu odzyskiwania."};
inline constexpr Message draft_archive_busy_or_changed{
    "Draft archive busy or changed. Retry.",
    "Archiwum szkiców zajęte lub zmienione. Spróbuj ponownie."};
inline constexpr Message cannot_verify_the_deleted_draft{
    "Cannot verify the deleted draft index.",
    "Nie można zweryfikować indeksu usuniętych szkiców."};
inline constexpr Message recovery_folder_changed_retry{
    "Recovery folder changed. Retry.",
    "Folder odzyskiwania zmienił się. Spróbuj ponownie."};
inline constexpr Message deletion_could_not_be_confirmed{
    "Deletion could not be confirmed. Refresh Drafts.",
    "Nie potwierdzono usunięcia. Odśwież szkice."};
inline constexpr Message could_not_confirm_the_new{
    "Could not confirm the new draft. Archived original kept.",
    "Nie potwierdzono nowego szkicu. Zachowano oryginał w archiwum."};
inline constexpr Message archive_full_32_drafts_32{
    "Archive full (32 drafts / 32 MiB). Restore or permanently delete an entry first.",
    "Archiwum jest pełne (32 szkice / 32 MiB). Najpierw przywróć lub trwale usuń wpis."};
inline constexpr Message cannot_create_archive_entry{
    "Cannot create archive entry.",
    "Nie można utworzyć wpisu w archiwum."};
inline constexpr Message worksheet_already_open_or_drafted{
    "Worksheet already open or drafted. Use New draft for an independent copy.",
    "Arkusz jest otwarty lub ma już szkic. Użyj opcji Nowy szkic, aby utworzyć niezależną kopię."};
inline constexpr Message cannot_check_existing_drafts{
    "Cannot check existing drafts.",
    "Nie można sprawdzić istniejących szkiców."};
inline constexpr Message cannot_verify_another_draft_retry{
    "Cannot verify another draft. Retry or use New draft.",
    "Nie można zweryfikować innego szkicu. Spróbuj ponownie lub wybierz Nowy szkic."};
inline constexpr Message draft_moved_but_folder_sync{
    "Draft moved but folder sync failed. Refresh Drafts.",
    "Przeniesiono szkic, ale synchronizacja folderu nie powiodła się. Odśwież szkice."};

inline constexpr Message import_exceeds_4_mib_or{
    "Import exceeds 4 MiB or 16384 rows. Choose fewer sheets.",
    "Import przekracza 4 MiB lub 16 384 wiersze. Wybierz mniej arkuszy."};
inline constexpr Message source_files_exceed_4_mib{
    "Source files exceed 4 MiB. Choose fewer sheets.",
    "Pliki źródłowe przekraczają 4 MiB. Wybierz mniej arkuszy."};
inline constexpr Message invalid_sheet{"Invalid sheet · ", "Błędny arkusz · "};
inline constexpr Message skip_duplicate{"Skip duplicate · ", "Pomiń duplikat · "};
inline constexpr Message corrected_l{" · corrected L", " · poprawiono wiersz "};

inline constexpr Message choose_a_destination_outside_the{
    "Choose a destination outside the recovery folder.",
    "Wybierz lokalizację poza folderem odzyskiwania."};
inline constexpr Message choose_a_destination_other_than{
    "Choose a destination other than the current worksheet.",
    "Wybierz miejsce docelowe inne niż bieżący arkusz."};
inline constexpr Message choose_1_to_256_files{"Choose 1 to 256 files.", "Wybierz od 1 do 256 plików."};
inline constexpr Message invalid_utf_8_in_file{
    "Invalid UTF-8 in file path.",
    "Niepoprawne kodowanie UTF-8 w ścieżce pliku."};
inline constexpr Message choose_an_accessible_local_path{
    "Choose an accessible local path without links.\n",
    "Wybierz dostępną ścieżkę lokalną bez dowiązań.\n"};
inline constexpr Message file_unavailable_or_changed_select{
    "File unavailable or changed. Select again.\n",
    "Plik niedostępny lub zmieniony. Wybierz ponownie.\n"};
inline constexpr Message select_at_most_256_sources{"Select at most 256 sources.", "Wybierz najwyżej 256 źródeł."};
inline constexpr Message expected_nul_terminated_paths{
    "Expected NUL-terminated paths.\n",
    "Oczekiwano ścieżek zakończonych znakiem NUL.\n"};
inline constexpr Message empty_or_oversized_path{"Empty or oversized path.\n", "Pusta lub zbyt długa ścieżka.\n"};
inline constexpr Message expected_a_local_filename{
    "Expected a local filename.\n",
    "Oczekiwano lokalnej nazwy pliku.\n"};
inline constexpr Message nested_collections_are_not_supported{
    "Nested collections are not supported.\n",
    "Zagnieżdżone kolekcje nie są obsługiwane.\n"};
inline constexpr Message template_exceeds_the_worksheet_limit{
    "Template exceeds the worksheet limit.",
    "Szablon przekracza limit arkusza."};
inline constexpr Message saved_result_differs_on_line{
    "Saved result differs on line ",
    "Zapisany wynik różni się w wierszu "};
inline constexpr Message use_open_to_review_it{
    ". Use Open to review it.",
    ". Użyj opcji Otwórz, aby go sprawdzić."};

inline constexpr Message cannot_access_private_worksheet_history{
    "Cannot access private worksheet history.",
    "Brak dostępu do prywatnej historii arkuszy."};
inline constexpr Message invalid_worksheet_history_registry_left{
    "Invalid worksheet history. Registry left untouched.",
    "Niepoprawna historia arkuszy. Rejestr bez zmian."};
inline constexpr Message unsafe_project_journal{"Unsafe project journal.", "Niebezpieczny dziennik projektu."};
inline constexpr Message finish_the_pending_project_repair{
    "Finish the pending project repair before changing worksheet history.",
    "Przed zmianą historii arkuszy dokończ naprawę projektu."};
inline constexpr Message worksheet_changed_before_history_update{
    "Worksheet changed before history update.",
    "Arkusz zmienił się przed aktualizacją historii."};
inline constexpr Message history_changed_reopen_recent{
    "History changed. Reopen Recent.",
    "Historia zmieniła się. Otwórz ponownie sekcję Ostatnie."};
inline constexpr Message pin_limit_reached_unpin_another{
    "Pin limit reached. Unpin another worksheet first.",
    "Osiągnięto limit przypięć. Najpierw odepnij inny arkusz."};

inline constexpr Message original_folder_missing_or_replaced{
    "Original folder missing or replaced",
    "Brak pierwotnego folderu lub folder zastąpiono"};
inline constexpr Message cannot_search_original_folder{
    "Cannot search original folder",
    "Nie można przeszukać pierwotnego folderu"};
inline constexpr Message search_limit_reached_use_locate{
    "Search limit reached · use Locate for other files",
    "Limit wyszukiwania · użyj opcji Znajdź dla pozostałych plików"};
inline constexpr Message folder_search_incomplete{"Folder search incomplete", "Nie przeszukano całego folderu"};
inline constexpr Message original_not_found_in_this{
    "Original not found in this folder",
    "Nie znaleziono oryginału w tym folderze"};
inline constexpr Message select_the_new_name{"Select the new name", "Wybierz nową nazwę"};
inline constexpr Message merge_detail{"Merge · ", "Scalanie · "};
inline constexpr Message damaged_undo_history_detail{" · damaged undo history", " · uszkodzona historia cofania"};

inline constexpr Message resume_the_pending_project_repair{
    "Resume the pending project repair first.",
    "Najpierw wznów naprawę projektu."};
inline constexpr Message invalid_project_repair_journal_kept{
    "Invalid project repair journal. Kept for inspection.",
    "Niepoprawny dziennik naprawy projektu. Zachowano do sprawdzenia."};
inline constexpr Message no_pending_project_repair{
    "No pending project repair.",
    "Brak oczekującej naprawy projektu."};
inline constexpr Message a_destination_changed_rebuild_the{
    "A destination changed. Rebuild the project preview.",
    "Lokalizacja docelowa zmieniła się. Odśwież podgląd projektu."};
inline constexpr Message worksheet_history_changed_rebuild_the{
    "Worksheet history changed. Rebuild the preview.",
    "Historia arkuszy zmieniła się. Odśwież podgląd."};
inline constexpr Message private_drafts_folder_changed_repair{
    "Private drafts folder changed. Repair paused.",
    "Prywatny folder szkiców zmienił się. Wstrzymano naprawę."};
inline constexpr Message cannot_inspect_a_private_draft{
    "Cannot inspect a private draft. Repair paused.",
    "Nie można sprawdzić prywatnego szkicu. Wstrzymano naprawę."};
inline constexpr Message a_selected_draft_is_busy{
    "A selected draft is busy or unavailable. Close it and resume the repair.",
    "Wybrany szkic jest zajęty lub niedostępny. Zamknij go i wznów naprawę."};
inline constexpr Message cannot_update_a_private_draft{
    "Cannot update a private draft. Resume to retry.",
    "Nie można zaktualizować prywatnego szkicu. Wznów, aby ponowić próbę."};
inline constexpr Message repair_applied_journal_cleanup_could{
    "Repair applied; journal cleanup could not be synced.",
    "Naprawiono, ale nie zsynchronizowano usunięcia dziennika."};
inline constexpr Message cannot_clear_the_completed_journal{
    "Cannot clear the completed journal. Resume to retry cleanup.",
    "Nie można usunąć ukończonego dziennika. Wznów, aby ponowić próbę."};

inline constexpr Message file_bom_indicates{"File BOM indicates ", "Znacznik BOM wskazuje na kodowanie "};
inline constexpr Message choose_that_encoding{". Choose that encoding.", ". Wybierz to kodowanie."};
inline constexpr Message decoded_text_exceeds_2_mib{
    "Decoded text exceeds 2 MiB.",
    "Zdekodowany tekst przekracza 2 MiB."};
inline constexpr Message choose_the_source_encoding_explicitly{
    " Choose the source encoding explicitly (Windows-1250, ISO-8859-2 or UTF-16).",
    " Wybierz ręcznie kodowanie źródła (Windows-1250, ISO-8859-2 lub UTF-16)."};
inline constexpr Message invalid_sequence_or_nul_byte{
    "Invalid sequence or NUL byte.",
    "Niepoprawna sekwencja lub bajt NUL."};
inline constexpr Message invalid_text_character{"Invalid text character.", "Niepoprawny znak tekstu."};
inline constexpr Message undefined_byte_or_control_character{
    "Undefined byte or control character.",
    "Niezdefiniowany bajt lub znak sterujący."};
inline constexpr Message incomplete_code_unit_invalid_surrogate{
    "Incomplete code unit, invalid surrogate pair or forbidden character.",
    "Niepełna jednostka kodowa, niepoprawna para surogatów lub niedozwolony znak."};
inline constexpr Message choose_a_source_encoding{"Choose a source encoding.", "Wybierz kodowanie źródła."};
inline constexpr Message invalid_utf_8_in_worksheet{
    "Invalid UTF-8 in worksheet.",
    "Niepoprawne kodowanie UTF-8 w arkuszu."};
inline constexpr Message choose_an_export_encoding{"Choose an export encoding.", "Wybierz kodowanie eksportu."};
inline constexpr Message export_line{"Export line ", "Eksport, wiersz "};
inline constexpr Message invalid_worksheet_character{
    ": invalid worksheet character.",
    ": niepoprawny znak arkusza."};
inline constexpr Message cannot_encode{": cannot encode “", ": nie można zakodować znaku „"};
inline constexpr Message in_label{"” in ", "” w kodowaniu "};
inline constexpr Message choose_utf_8_or_utf{". Choose UTF-8 or UTF-16.", ". Wybierz UTF-8 lub UTF-16."};
inline constexpr Message select_calculations_first{"Select calculations first.", "Najpierw wybierz obliczenia."};
inline constexpr Message export_exceeds_the_import_size{
    "Export exceeds the import size limit.",
    "Eksport przekracza limit rozmiaru importu."};
inline constexpr Message too_many_nonblank_lines_for{
    "Too many nonblank lines for preview (4096 maximum).",
    "Za dużo niepustych wierszy do podglądu (maksymalnie 4096)."};
inline constexpr Message invalid_quoted_field{"Invalid quoted field.", "Niepoprawne pole w cudzysłowie."};
inline constexpr Message invalid_result_field{"Invalid result field.", "Niepoprawne pole wyniku."};
inline constexpr Message calculated{"Calculated ", "Obliczono "};
inline constexpr Message file{" · file ", " · w pliku "};
inline constexpr Message no_nonblank_lines_to_preview{
    "No nonblank lines to preview.",
    "Brak niepustych wierszy do podglądu."};

inline constexpr Message no_account_home_use_save{
    "No account home. Use Save As.",
    "Brak katalogu domowego konta. Użyj opcji Zapisz jako."};
inline constexpr Message archive_busy_retry{"Archive busy. Retry.", "Archiwum zajęte. Spróbuj ponownie."};
inline constexpr Message damaged_archive_original_kept_use{
    "Damaged archive. Original kept. Use Save As.",
    "Uszkodzone archiwum. Zachowano oryginał. Użyj opcji Zapisz jako."};
} // namespace Msg
} // namespace CalcDocument
