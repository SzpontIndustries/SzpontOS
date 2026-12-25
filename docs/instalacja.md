# Instalacja SzpontOS i rozruch UEFI

## Instalacja z ISO

Profil CLI zbudujesz poleceniem `make iso-cli`; uruchom gościa z
`build/cli/szpontos.iso`. Pełny system desktopowy wraz z bibliotekami, Xorg,
Mesa, SzpontUI, ekranem logowania, aplikacjami i profilami użytkownika zawiera
domyślne `make iso` (obraz `build/szpontos.iso`). Instalator w obu obrazach
korzysta z silnika `szpontinstall`. Desktopowe ISO zawiera też osobny manifest
CLI bez środowiska graficznego. Oba profile używają tych samych plików UEFI.

Podłącz dysk o pojemności co najmniej 8706 MiB. Instalacja używa całego dysku.
Kreator graficzny umożliwia też zastąpienie istniejących partycji. Jeśli chcesz
utworzyć gotowy plik obrazu bez uruchamiania instalatora w gościu, przejdź do
[generatora na hoście](#generator-obrazu-cli-na-hoście).

W QEMU `make run-installer-desktop` podłącza pełne ISO oraz osobny dysk
`installer-uefi-desktop/system.raw`. Na ekranie logowania live wybierz
**Install SzpontOS (F8)**. Po **Installation verified** kliknij **Power off**
w kreatorze lub wróć przez **Close** do ekranu logowania i wybierz
**Power → Power off**. Uruchom `make run-installed-desktop`
bez ISO. Oba cele akceptują ten sam parametr `DESKTOP_INSTALLER_DIR=...`.

Na pulpicie live możesz też zamknąć otwarte okna i wybrać **SzpontOS Installer**
z menu aplikacji. **Sign out and continue** kończy sesję i otwiera ten sam kreator
co F8. Wybór dysku i potwierdzenie zapisu odbywają się dopiero w kreatorze.

Aby odczytać kod zakończenia, uruchom instalator jako root w terminalu X11.
Wykonaj całą linię i pozostaw terminal otwarty:

```sh
/usr/bin/szpontinstall-gui; echo $?
```

1. Porównaj model i pojemność w **Target disk**, sprawdź **Current partitions**
   i wybierz **Desktop** lub **Command line**. Tab przenosi fokus, strzałki
   zmieniają wybór. **Refresh (F5)** ponownie wykrywa dyski i usuwa wybór celu.
2. Jeśli dysk zawiera partycje, zabezpiecz dane i zaznacz **Replace existing partitions**
   tylko w celu ponownej instalacji. Ta opcja obsługuje poprawną GPT lub podstawowe
   partycje MBR. Nie można zastąpić partycji zamontowanych ani tylko do odczytu.
3. Kliknij **Review installation** lub naciśnij Enter. Po sprawdzeniu plików
   zobaczysz układ GPT: ESP FAT32, Ext2 z `/home` i pozostałe nieprzydzielone miejsce.
4. **Zapis usuwa dane z całego wybranego dysku.** Wpisz w polu dokładną ścieżkę
   dysku, np. `/dev/sda`. Kliknij aktywny przycisk **Erase and install** lub
   naciśnij Enter. Pasek pokazuje postęp bieżącego etapu; procenty kopiowania
   i weryfikacji dotyczą wpisów manifestu. Poczekaj na wynik weryfikacji.

- **Wybór dysku i profilu:** Esc zamyka kreator z kodem `1`.
- **Sprawdzanie (preflight):** Esc zamyka okno. Sprawdzenie nie zapisuje danych na dysku.
- **Potwierdzenie:** **Back** lub Esc wraca do listy dysków. Kreator zachowuje dysk i profil,
  ale usuwa wpisaną ścieżkę, podgląd i zgodę na zastąpienie partycji. Zatwierdzenie
  błędnej ścieżki Enterem lub nieudany start instalacji wymaga nowego sprawdzenia i wpisania
  całej ścieżki od początku. Zmiana inwentarza wymaga ponownego wyboru.
- **Instalacja:** po uruchomieniu przez F8 kreator pozostaje widoczny do końca zapisu
  i weryfikacji. W trybie okienkowym Esc lub zamknięcie okna usuwa je z ekranu,
  ale proces roboczy kontynuuje instalację. Nie wyłączaj komputera.
- **Odmowa przed zapisem:** jeśli np. zmienił się inwentarz, a silnik potwierdził
  brak zmian na dysku i pomyślne lub zbędne sprzątanie, kreator odświeża listę
  dysków i pokazuje przyczynę odmowy. Sprawdź ponownie dysk i profil, wybierz
  **Review installation** i po nowym preflight wpisz od początku pełną ścieżkę dysku.
  Możliwy częściowy zapis, błąd sprzątania lub dziennika, utrata procesu albo
  brak pełnego wyniku końcowego wykluczają automatyczny powrót do wyboru.
- **Wynik:** Esc zamyka okno.

Po odmowie **Review installation** kreator wraca do wyboru bez pytania o wymazanie
i bez otwierania dysku do zapisu. Wiersze pod listami pokazują przyczynę i dalszy krok:

- **Existing partitions detected** — wybierz inny pusty dysk lub po zabezpieczeniu
  danych zaznacz **Replace existing partitions**. Aby sprawdzić wykryty dysk bez zapisu, użyj polecenia z okna,
  np. `szpontinstall --inspect --disk /dev/sdc`. Dopiero jeśli inspekcja to zaleci,
  uruchom `--verify-all` z oryginalnego ISO z profilem zainstalowanego systemu.
  Desktop wymaga pełnego ISO.
- **Disk or child partition is mounted** — sprawdź montowania przez `szpontinstall --list`
  lub wybierz inny pusty dysk. Dotyczy to również montowań tylko do odczytu.
- **Unknown mount state** — sprawdź informacje o montowaniu w SysFS i wynik
  `szpontinstall --list`. Nie zakładaj, że dysk jest wolny.
- **Private mountpoint /install unavailable** — sprawdź, czy `/install` jest używany.
  Pozostaw jego zawartość bez zmian.

Zmiana dysku lub profilu usuwa wskazówkę. Po zmianie inwentarza ponownie wybierz
dysk i uruchom **Review installation**. Polecenie inspekcji dotyczy tylko dysku
sprawdzonego w danej próbie.

Przy uruchomieniu w terminalu poczekaj na powrót do powłoki. Nawet po zamknięciu okna instalator czeka na
zakończenie procesu roboczego i sprawdza jego status oraz końcowy komunikat.
`echo $?` natychmiast wypisze kod zakończenia tego uruchomienia instalatora:

- `0` — instalacja zweryfikowana. Wykonaj `poweroff`, odłącz ISO i uruchom dysk przez UEFI.
- `1` — anulowanie, odmowa, błąd lub wynik niepotwierdzony. Kod nie rozstrzyga,
  czy dysk został zmieniony.

Kolejne próby dopisują wpisy do wspólnego dziennika `/var/log/szpontinstall-gui.log`
w systemie live. **Nie wyłączaj komputera na podstawie wpisu `Installation verified`.**
Może dotyczyć poprzedniej próby. Nawet w bieżącej próbie po tym wpisie może
wystąpić błąd zamknięcia dziennika lub utrata końcowego komunikatu (`Worker lost`).

Po błędzie, utracie procesu roboczego lub braku kodu przyjmij, że zapis mógł
być częściowy. Nie uruchamiaj drugiej instalacji. Upewnij się, że proces roboczy
już nie działa, sprawdź w dzienniku etap błędu i stan sprzątania oraz przez
`mount` sprawdź, czy cel został odmontowany. Z tego samego ISO ustal aktualną
nazwę całego dysku przez `szpontinstall --list` i podstaw ją za `/dev/sdX`
w poleceniu tylko do odczytu `szpontinstall --inspect --disk /dev/sdX`.
Kod `0` inspekcji oznacza uzyskanie diagnozy. Jeśli wskazuje ona `--verify-all`,
wykonaj zalecane polecenie. Przed ponowieniem instalacji zabezpiecz dane i usuń
przyczynę błędu.

W konsoli live uruchom jako root `szpontinstall --interactive`, aby wybrać dysk
z listy, następnie profil (`1` — CLI, `2` — desktop na pełnym ISO) i po
sprawdzeniu planu potwierdzić dysk pełną ścieżką. Jeśli podasz `--profile cli`
lub `--profile desktop` przy `--interactive`, kreator pominie pytanie o profil.
Nadal musisz wybrać i potwierdzić dysk. Kreator pokazuje
etap i czas od rozpoczęcia instalacji. Przy kopiowaniu i weryfikacji Ext2
wyświetla liczbę przetworzonych wpisów manifestu; pozostałe etapy, takie jak
zapis ESP czy synchronizacja, pokazuje bez procentów. Przy błędzie podaje etap
awarii i informuje, czy rozpoczęto zapis na dysk. Osobno zgłasza błąd sprzątania
prywatnego punktu montowania. Odmowa przed zapisem (także po zmianie listy
urządzeń), anulowanie i błędne potwierdzenie kończą kreator z kodem `1` bez
ostrzeżenia o częściowej instalacji.

Jeśli awaria nastąpiła po rozpoczęciu zapisu, kreator zwraca `1` i podaje wybrany profil
oraz polecenia dla całego dysku. **Najpierw zabezpiecz dane.** Do diagnostyki
użyj oryginalnego ISO instalacji (dla desktopu wymagane jest pełne ISO).
Sprawdź nazwę dysku po ponownym uruchomieniu. Dla `/dev/sda` zacznij od
`szpontinstall --inspect --disk /dev/sda`. Tylko gdy wynik inspekcji zaleca
pełną weryfikację, wykonaj polecenie dla wybranego profilu:

- CLI: `szpontinstall --verify-all --disk /dev/sda --profile cli`;
- desktop: `szpontinstall --verify-all --disk /dev/sda --profile desktop`.

Weryfikacja nie zatwierdza instalacji. Nie próbuj uruchamiać niezatwierdzonego systemu.

Te same czynności można wykonać poleceniami nieinteraktywnymi opisanymi poniżej.
Domyślny profil poleceń nieinteraktywnych to CLI, także na pełnym ISO.
Aby zainstalować desktop, użyj pełnego ISO i dodaj `--profile desktop`
do `--verify-source`, `--preflight` i `--install` (lub `--deploy`). Przy
późniejszym `--verify` i `--verify-all` wskaż ten sam profil i użyj tego samego ISO.

`szpontinstall --help` działa bez sysfs i oznacza te siedem trybów składnią
`[--profile cli|desktop]`. Błąd argumentów kończy polecenie z kodem `2` przed
dostępem do dysku. Komunikat na stderr wskazuje, jak poprawić polecenie:

- `missing value for --profile` — wpisz `cli` albo `desktop` bezpośrednio po opcji;
- `unknown profile` — zastąp podaną nazwę przez `cli` albo `desktop`;
- `duplicate --profile` — zostaw tylko jedną opcję z wybranym profilem;
- `--profile is not supported in this mode` — usuń opcję razem z wartością
  (np. przy `--inspect` lub `--verify-esp`).

Na ISO CLI polecenia `--verify-source`, `--preflight` i `--install` z `--profile desktop`
zwracają kod `1` i komunikat `desktop profile unavailable; use the full ISO`
wraz z nazwą brakującego programu. Nawet po poprawnym `--confirm-erase` instalator
odmawia przed zapisem GPT, formatowaniem i kopiowaniem plików. Aby zainstalować
desktop, uruchom pełny obraz `build/szpontos.iso`. Możesz też pozostać w tej samej
sesji live i wybrać CLI w kreatorze.

W powłoce live jako root sprawdź źródło instalacji i listę urządzeń.
`--verify-source` sprawdza system live i pliki rozruchowe UEFI bez wskazywania dysku.

```sh
szpontinstall --verify-source
szpontinstall --list
```

Porównaj model i pojemność z wybranym nośnikiem. W miejsce `/dev/sdX` wpisz
ścieżkę całego dysku bez wykrytych partycji. Sprawdź plan i gotowość do zapisu:

```sh
szpontinstall --dry-run --disk /dev/sdX
szpontinstall --preflight --disk /dev/sdX
```

Kontynuuj tylko po `Installation ready.`. Ten wynik nie potwierdza, że dysk jest pusty.

**Uwaga: instalacja niszczy dane. Zabezpiecz je wcześniej i podaj dwukrotnie tę samą ścieżkę dysku.**

```sh
szpontinstall --install --disk /dev/sdX --confirm-erase /dev/sdX
```

Po `Installation complete.` wykonaj `poweroff`, odłącz ISO i wybierz dysk
w menu UEFI. Uruchom domyślny wpis Limine. `mount` powinno pokazać drugą
partycję jako `/` na Ext2 (`rw`). Nazwa dysku może zmienić się po restarcie.

## Dyski i partycje w systemie live

W konsoli CLI i w terminalu pulpitu `szpontinstall` bez argumentów wyświetla listę i krótką instrukcję. Lista i plan korzystają wyłącznie z metadanych `/sys/class/block`.

```sh
szpontinstall --list                  # wszystkie dyski i ich partycje
szpontinstall --list --disk /dev/sdX  # jeden cały dysk
szpontinstall --dry-run --disk /dev/sdX  # plan GPT bez zapisu
szpontinstall --help
```

Lista zawiera model, rozmiar IEC, rozmiar sektora logicznego i tryb dostępu (`ro` — tylko odczyt, `rw` — możliwy zapis). Przy partycjach widać też numer, przesunięcie od początku dysku i PARTUUID. Ten etap instalatora nie zapisuje danych na dysku.

- `partition_table` opisuje wynik skanowania dysku przy rozruchu: `mbr` lub `gpt` oznacza poprawną tablicę, `gpt-degraded` — jedną sprawną kopię GPT, `unrecognized` — nierozpoznaną zawartość, `rejected` — odrzuconą tablicę, `io-error` — błąd odczytu, a `incomplete` — niepełne skanowanie lub rejestrację partycji.
- `partition_table=stale` oznacza, że po skanowaniu rozpoczęto zapis metadanych partycji. Instalator ukrywa nieaktualne partycje i odmawia planowania. Uruchom system ponownie, aby odczytać aktualny układ.
- `szpontinstall --list` nadal wyświetla dysk ze statusem `unknown`, gdy w SysFS brakuje `partition_table` albo atrybut jest pusty, zbyt długi, uszkodzony lub ma nieobsługiwaną wartość. W odróżnieniu od `unrecognized` oznacza to brak wiarygodnej informacji o wyniku skanowania.
- Jeśli `szpontinstall --list` pokazuje `unknown`, `stale`, `io-error` lub `incomplete` na **dowolnym dysku**, instalator nie może potwierdzić jednoznaczności PARTUUID root. Niewidoczna partycja może mieć ten sam identyfikator, nawet jeśli dysk nie ma widocznych partycji lub wszystkie widoczne partycje mają poprawne PARTUUID. `--preflight`, `--deploy`, `--install`, `--inspect`, `--verify`, `--verify-esp` i `--verify-all` zwracają wtedy kod `1`. Jeśli problem pojawi się podczas przygotowywania metadanych, końcowa kontrola zatrzyma instalację przed pierwszym zapisem GPT.
  Przy `io-error` sprawdź nośnik i jego podłączenie, a przy `incomplete` sprawdź komunikaty jądra dotyczące skanowania i rejestracji partycji. Po usunięciu przyczyny uruchom system ponownie i sprawdź w `--list` status wszystkich dysków. Pusty dysk `unrecognized` ani poprawne partycje MBR bez PARTUUID nie blokują tej kontroli.

  Przykład: `szpontinstall --preflight --disk /dev/sdX` zgłasza:

  ```text
  szpontinstall: Preflight refused for /dev/sda: cannot establish partition identity: incomplete partition scan: /dev/sdb; no disk changes made
  ```

  Celem jest `/dev/sda`, ale odmowę powoduje sąsiedni `/dev/sdb`. Sprawdź `cat /sys/class/block/sdb/partition_table` (w tym przypadku `incomplete`) i komunikaty jądra dla `sdb`.
- `mounted=1` oznacza, że zakres urządzenia pokrywa się z montowaniem, także tylko do odczytu. Na całym dysku wystarczy jedna zamontowana partycja. Po odmontowaniu ostatniej kolejne wywołanie pokaże `mounted=0`.
- `unknown` oznacza brak atrybutu, błąd odczytu lub niepoprawną wartość. Błędy odczytu trafiają też na stderr. Model i PARTUUID są opcjonalne. `size` i `start` liczą jednostki 512 B, również przy sektorach 4096 B.
- `--disk` wybiera tylko cały dysk. Nawet uszkodzony lub nieczytelny `parent`, `partition`, `start` lub `partuuid` wyklucza taki wybór. Partycje bez rozpoznanego dysku nadrzędnego widać tylko na pełnej liście. Ani `mounted=0`, ani brak wykrytych partycji nie potwierdza, że dysk jest pusty lub dostępny do instalacji.

### Plan GPT bez zapisu

`--dry-run` wymaga `--disk` i nie łączy się z `--list`. Pokazuje proponowany układ jak w domyślnym obrazie UEFI: ESP FAT32 512 MiB i Ext2 8192 MiB z `/home` na partycji systemowej. Zakresy `[początek,koniec)` liczą sektory logiczne LBA, bez sektora końcowego. Obie granice każdej partycji są wyrównane do 1 MiB. Plan pokazuje też obie kopie GPT, lukę wyrównania i wolne miejsce za Ext2.

Przed wyświetleniem planu instalator generuje w pamięci ochronny MBR i obie kopie GPT z sumami CRC32. Obsługuje sektory 512 i 4096 B. Losuje nowe GUID dysku i partycji przy każdej próbie. Jeśli nie uda się pobrać losowości lub uzyskać różnych GUID, polecenie kończy się kodem `1` bez wyświetlenia planu. Tryb `--dry-run` nie otwiera urządzenia blokowego ani nie tworzy systemów plików.

Poprawna MBR lub GPT oznacza, że proponowany układ zastąpiłby istniejącą tablicę. Przy `unrecognized` dane nadal mogą być obecne. Plan nie potwierdza bezpieczeństwa nadpisania. Instalator odmawia planowania dla partycji, dysku zamontowanego, tylko do odczytu lub za małego, przy nieznanym stanie dostępu lub montowania, błędnej geometrii oraz uszkodzonej tablicy lub niepewnym wyniku skanowania.

### Kontrola gotowości i rezerwacja dysku

Jeśli `--preflight`, `--deploy`, `--install` lub kreator terminalowy wykryją partycje na wybranym dysku (`existing partition nodes`), instalator zwróci kod `1` i potwierdzi, że nie zmienił dysku. **Najpierw zabezpiecz dane.** Do nowej instalacji możesz wybrać inny pusty dysk. Aby sprawdzić zawartość wybranego urządzenia bez zapisu, użyj wskazanego polecenia, np. `szpontinstall --inspect --disk /dev/sdb` dla drugiego dysku. Uruchom `--verify-all` tylko wtedy, gdy zaleci to inspekcja. Użyj oryginalnego ISO i profilu systemu na dysku, który może się różnić od wybranego do nowej instalacji. Desktop wymaga pełnego ISO.

W GUI zaznaczenie **Replace existing partitions** wiąże zgodę z konkretnym spisem dysków i partycji. Po potwierdzeniu instalator uzyskuje wyłączną rezerwację `SZPONT_BLK_RESERVE_REPLACE` i jeszcze raz porównuje spis przed zapisem. Po weryfikacji obu kopii nowej GPT jądro publikuje nowe partycje w DevFS i SysFS w jednej operacji. Stare deskryptory nie uzyskują dostępu do nowych partycji o tych samych nazwach. Zwykła rezerwacja nie pozwala zastąpić istniejącej mapy.

`--preflight` odczytuje stan dysku z SysFS, sprawdza manifest i pliki systemowe oraz zasoby UEFI. Przygotowuje w pamięci GPT, FAT32, konfigurację Limine i Ext2. Raport podaje geometrię dysku i partycji, wymagane i dostępne bloki oraz i-węzły Ext2 (z uwzględnieniem znacznika instalacji i rezerwy roota), a także wynik kontroli miejsca na ESP. Kod `0` i `Installation ready.` oznaczają gotowość; kod `1` oznacza odmowę ze wskazaniem przyczyny, np. zbyt małej pojemności, montowania, trybu tylko do odczytu lub istniejących węzłów partycji.

`--preflight`, `--deploy` i `--install` wymagają pełnej listy urządzeń z `/sys/class/block`. Błąd odczytu, nieprawidłowa nazwa urządzenia, partycja bez rozpoznanego dysku nadrzędnego lub brakujący albo wadliwy PARTUUID partycji GPT powodują odmowę. Dotyczy to także innych dysków, bo instalator musi sprawdzić jednoznaczność PARTUUID partycji systemowej. Partycje MBR bez PARTUUID są dozwolone. `--list` nadal pokazuje dostępne urządzenia i ostrzega o błędach odczytu oraz pominiętych nazwach.

Po przygotowaniu metadanych w pamięci, tuż przed pierwszym zapisem GPT, `--deploy` i `--install` ponownie odczytują pełną listę urządzeń przy aktywnej rezerwacji dysku. Zmiana celu, pojawienie się jego partycji, niepełny odczyt lub kolizja wygenerowanego PARTUUID root z dowolną opublikowaną partycją (bez rozróżniania wielkości liter) kończą operację kodem `1` bez zmiany dysku. `--preflight` wykonuje tę samą kontrolę bez rezerwacji i otwierania dysku do zapisu. Po publikacji partycji instalator ponownie sprawdza tożsamość root przed kopiowaniem plików.

`--deploy` i `--install` powtarzają kontrolę po uzyskaniu rezerwacji. W razie błędu zwalniają rezerwację i usuwają własny katalog `/install` przed pierwszym zapisem GPT. Po publikacji partycji instalator ponownie sprawdza urządzenia pod rezerwacją i po jej zwolnieniu. Błąd na tym etapie oznacza nieukończoną instalację: dysk został już zmodyfikowany, ale instalator nie montuje Ext2 ani nie kopiuje systemu.

`--verify-source`, `--preflight`, `--deploy` i `--install` sprawdzają metadane `/etc` zapisane w manifeście, ponieważ instalator odtwarza je na Ext2. Rekord `etc` musi opisywać rzeczywisty katalog `root:root` bez bitów zapisu `0022` (np. `0755` lub `0750`). Nawet przy poprawnym CRC wadliwy rekord powoduje odmowę przed utworzeniem `/install`, otwarciem dysku do zapisu i rozpoczęciem zapisu GPT.

Ścieżka `/install` musi być wolna. `--preflight` sprawdza ją przez `lstat()` bez tworzenia katalogu. Tylko `ENOENT` oznacza brak ścieżki. Nawet pusty katalog, plik, dowiązanie (także uszkodzone) lub błąd inspekcji powodują odmowę. `--install` i `--deploy` powtarzają kontrolę i tworzą prywatny katalog `0700` przed otwarciem dysku. Jeśli `mkdir()` zawiedzie, instalator nie zapisze GPT. Po sukcesie lub obsłużonym błędzie usuwa wyłącznie własny katalog. Jeśli nie uda się odmontować Ext2, pozostawia `/install` i zgłasza błąd. Przed ponowną próbą sprawdź stan montowania.

Preflight nie przyjmuje `--confirm-erase`, nie otwiera ani nie rezerwuje urządzenia, nie zapisuje, nie formatuje, nie montuje i nie zleca ponownego skanowania partycji. Wynik dotyczy chwili sprawdzenia i nie potwierdza braku danych.

### Manifest i pojemność

Generator initramfs i instalator przed zapisem GPT sprawdzają ten sam kontrakt `SZDEP001` (nagłówek z liczbą wpisów i CRC32, rekordy po 376 bajtów). Ścieżki względne muszą być unikalne, posortowane bajtowo i mieć najwyżej 246 bajtów, aby wraz z `/install/` i końcowym NUL zmieściły się w 256 bajtach. Każdy komponent ma od 1 do 127 bajtów; `.` i `..` są zabronione. Rodzic musi wystąpić wcześniej jako katalog.

PID 1 potrzebuje rzeczywistych katalogów `dev`, `proc`, `sys`, `tmp`, `run` i `rescue` do przełączenia systemu plików. Instalator wymaga również `mnt` i `var/run`. Generator pomija zawartość tych katalogów oraz pliki live `etc/fstab` i `etc/szpontinstall.commit`; instalator odrzuca takie wpisy w manifeście. Wymagane są też niepuste, wykonywalne pliki zwykłe `bin/init` i `bin/sh` oraz wpisy `lib/libc.so`, `lib/libm.so`, `etc/rc` i `etc/ttys`.

Po weryfikacji źródeł i ponownym sprawdzeniu zarezerwowanego dysku `--deploy` i `--install` porównują wymagania manifestu z planowaną pojemnością Ext2. Szacunek uwzględnia dane, katalogi, adresowanie pośrednie, `/etc/fstab` i tylko dla `--install` znacznik zatwierdzenia. Dostępna pula wyklucza 5% bloków zarezerwowanych dla roota. Przy niedoborze instalator podaje wymagane i dostępne liczby bloków oraz i-węzłów i kończy pracę bez zapisu GPT. Po zamontowaniu Ext2 ponownie sprawdza rzeczywistą pojemność przez `statfs()` przed kopiowaniem. `--write-gpt` i `--prepare-disk` nie wymagają manifestu.

### Zatwierdzenie instalacji

`--install` tworzy GPT, zapisuje Limine, jądro i archiwum ratunkowe na ESP FAT32 oraz kopiuje system na Ext2. Limine i `/etc/fstab` wskazują tę samą partycję przez PARTUUID; `/home` znajduje się na `/`. Dopiero po synchronizacji, pełnej weryfikacji tylko do odczytu i odmontowaniu systemu `--install` ponownie sprawdza UUID Ext2 i tworzy `/etc/szpontinstall.commit` (root:root, 0644).

Po drugiej synchronizacji i odmontowaniu `--install` montuje Ext2 po raz czwarty, tylko do odczytu. Tak jak PID 1 sprawdza kolejno `/etc`, `/etc/szpontinstall.commit` i `/etc/fstab`. Przy pierwszym błędzie wskazuje odrzuconą ścieżkę, rozróżnia błąd I/O od braku lub niepoprawności metadanych i próbuje odmontować Ext2. Po komunikacie `Installation complete.` wykonaj `poweroff`, odłącz ISO i uruchom dysk przez UEFI.

Instalator i PID 1 akceptują wyłącznie zwykły plik (bez dowiązania symbolicznego) z UID 0, GID 0 i trybem dokładnie `0644`, bez bitów setuid, setgid i sticky. Znacznik ma dokładnie 62 bajty (`INSTALL_COMMIT_SIZE`): dwie linie zakończone LF, `SZPONTINSTALL 1` oraz `PARTUUID=<identyfikator partycji root>` (niezerowy UUID w formacie `8-4-4-4-12`, małe litery). Ścieżka jest zastrzeżona i nie należy do manifestu. `--prepare-disk` i `--deploy` nie tworzą znacznika.

Normalny wpis Limine przekazuje `szpontinstall.require_commit`. Zanim PID 1 odczyta którykolwiek plik instalacji, sprawdza przez `lstat` typ, właściciela, grupę i prawa `/newroot/etc`. Jeśli katalogu brakuje, jest dowiązaniem symbolicznym lub ma niewłaściwe metadane, PID 1 wskazuje `/etc` jako przyczynę przejścia do rescue. Dopiero po zaakceptowaniu katalogu PID 1 sprawdza metadane, format i PARTUUID znacznika, a na końcu `/etc/fstab`, jeszcze przed przeniesieniem montowań. Przy pierwszym błędzie PID 1 wskazuje odrzuconą ścieżkę, raz próbuje odmontować `/newroot` i pozostaje w rescue. Jawny tryb `rescue` i rozruch bez tego parametru, w tym z obrazów tworzonych przez `scripts/make_system_disk.py`, pomijają te kontrole.

Instalator i PID 1 wymagają dokładnie jednego wpisu `/` ze źródłem `PARTUUID=<identyfikator partycji root>` i typem `ext2`. `/etc/fstab` musi być plikiem zwykłym (bez dowiązania symbolicznego), mieć najwyżej 4096 bajtów i kończyć się znakiem nowej linii. Można dodawać komentarze `#`, puste wiersze i wpisy innych punktów montowania. Podczas instalacji dodatkowo sprawdzane są metadane, rozmiar i CRC wygenerowanego pliku.

## Odzyskiwanie po nieudanym rozruchu lub przerwaniu instalacji

W powłoce ratunkowej sprawdź komunikat `[BOOT]` i wynik `mount`: `/` na ramfs
oznacza, że pracujesz w środowisku ratunkowym. Wyłącz system i uruchom ponownie
z ISO użytego do instalacji. Sprawdź nazwę dysku przez `szpontinstall --list`.
Nie ponawiaj zapisu jako próby naprawy. Przed zmianą metadanych zabezpiecz dane.

Aby sprawdzić stan istniejącej instalacji, np. po utracie zasilania, uruchom jako root:

```sh
szpontinstall --inspect --disk /dev/sdX
```

`--inspect` przyjmuje cały dysk, także tylko do odczytu. Nie przyjmuje `--confirm-erase`, nie potrzebuje manifestu ani plików EFI z ISO. Tylko dla zgodnej geometrii GPT i jednoznacznego PARTUUID root montuje Ext2 w prywatnym `/install` z `MS_RDONLY`. Nie zapisuje danych ani nie publikuje partycji.

Po udanej inspekcji jedna linia `Next step:` podpowiada dalszą czynność. Przy zgodnym wpisie root w `fstab` pokazuje polecenie dla CLI, a kolejna linia podaje wariant dla desktopu. Wybierz **tylko polecenie dla profilu użytego przy instalacji** i uruchom je z tego samego ISO:

- CLI (również z pełnego ISO): `szpontinstall --verify-all --disk /dev/sdX`.
- Desktop (wymaga pełnego ISO): `szpontinstall --verify-all --disk /dev/sdX --profile desktop`.

Instalator podstawia ścieżkę wybranego dysku. Inspekcja nie rozpoznaje profilu na podstawie manifestów na nośniku. Przy odmowie lub błędzie sprzątania nie podaje wskazówki.

`--verify` i `--verify-all` wypisują wybrany profil porównania: `File comparison profile: cli` (domyślny) albo `File comparison profile: desktop` (po dodaniu `--profile desktop`). Zgodność plików CLI nie potwierdza zgodności plików desktopu.

Linia `File comparison profile:` zapowiada zakres porównania. Dopiero końcowa linia `Verification passed:` oznacza sukces całego polecenia. Przykłady dla `/dev/sda`:

- `szpontinstall --verify --disk /dev/sda --profile desktop` z pełnego ISO kończy się wynikiem `Verification passed: /dev/sda, profile desktop, Ext2 only.` Metadane i wymagane pliki desktopu na Ext2 są zgodne. Stan ESP pozostaje nieznany.
- `szpontinstall --verify-all --disk /dev/sda` (także z `--profile cli`) kończy się wynikiem `Verification passed: /dev/sda, profile cli, ESP and Ext2 match. Desktop-only files were not checked.` ESP i zakres CLI na Ext2 są zgodne. Nawet uszkodzony plik wymagany wyłącznie przez desktop nie zmieni tego wyniku.

Zgodność z manifestem nie gwarantuje rozruchu UEFI. Sprawdź rozruch z dysku po odłączeniu ISO.

Sama inspekcja nie sprawdza ESP. Nawet gdy zwróci `0` i potwierdzi zgodność metadanych, uszkodzenie samego `boot/limine/limine.conf` spowoduje, że `--verify-all` zwróci `1`, wskaże ten plik i wypisze `ESP: mismatch` oraz `Ext2: match`.

| Wynik inspekcji | Bezpieczny kolejny krok |
| --- | --- |
| Zgodny znacznik i `fstab` | Porównaj ESP i Ext2 z ISO przez `--verify-all`. |
| Brak znacznika, zgodny `fstab` | Użyj `--verify-all`, aby sprawdzić ESP i pliki niezatwierdzonej instalacji. |
| Wadliwy znacznik | Przy zgodnym `fstab` użyj `--verify-all`. Przy obu błędach zabezpiecz dane i sprawdź znacznik oraz `fstab`. |
| Brak lub błędny wpis root w `fstab` | Zabezpiecz dane i sprawdź metadane `fstab` oraz PARTUUID. |
| Brak lub nieprawidłowy `/etc` | Zabezpiecz dane i sprawdź typ, właściciela oraz uprawnienia `/etc`. |
| Obcy układ partycji | Zidentyfikuj zawartość dysku i wykonaj kopię danych. |
| Nierozpoznana tablica partycji | Zidentyfikuj zawartość i wykonaj kopię danych. Nie zakładaj, że dysk jest pusty. |

Kod `0` oznacza, że uzyskano diagnozę. Inspekcja i PID 1 sprawdzają kolejno katalog `/etc`, znacznik `/etc/szpontinstall.commit` i wpis `/` w `/etc/fstab`. `/etc` musi być rzeczywistym katalogiem należącym do `root:root` (UID i GID 0), bez prawa zapisu dla grupy i pozostałych użytkowników. Instalator i `scripts/make_system_disk.py` nadają mu tryb `0755`. Tryb `0700` również spełnia warunki kontroli tożsamości.

Jeśli `/etc` nie istnieje lub nie spełnia tych warunków, oba programy pomijają odczyt znacznika i `fstab`. Instalator zgłasza `INSPECT_INVALID_ETC`, a `--verify` pomija porównanie plików z ISO. PID 1 zatrzymuje się na pierwszym błędzie. Po zaakceptowaniu `/etc` inspekcja sprawdza `fstab` również przy brakującym lub wadliwym znaczniku:

- Wadliwy znacznik ma pierwszeństwo w jedynej linii z prefiksem urządzenia. Jeśli jednocześnie brakuje `fstab` lub wpis root jest nieprawidłowy, `--inspect` i `--verify` wypisują dodatkowo, tylko raz i bez prefiksu urządzenia, `Inconsistent metadata: missing or invalid fstab root entry.` Obie diagnozy pochodzą z jednej kontroli metadanych.
- Jeśli brakuje znacznika i `fstab` jest błędny lub nie istnieje, inspekcja zgłasza problem z `fstab`. **Brak znacznika przy zgodnym `fstab` nie dowodzi przerwania instalacji**: taki stan pozostawia też `--deploy`.
- Błąd I/O podczas kontroli wyklucza diagnozę. Zgodność samych metadanych nie potwierdza kompletności plików ani możliwości rozruchu.

`--inspect` zwraca `0` również po wykryciu obu niespójności. Kod `1` oznacza odmowę lub niepewny wynik, m.in. przy zamontowanym dysku lub partycji, nieaktualnych danych SysFS, powtórzonym PARTUUID root, zajętym `/install`, błędzie odczytu lub sprzątania. Po nieudanym odmontowaniu `/install` pozostaje na miejscu. Kod `2` oznacza błędne argumenty.

### Powielony PARTUUID

Komunikat `ambiguous root PARTUUID` w `--inspect`, `--verify`, `--verify-esp` lub `--verify-all` oznacza, że identyfikator nie wskazuje jednoznacznie partycji root. Na stderr zobaczysz PARTUUID, oczekiwaną ścieżkę (np. `/dev/sda2`), pierwszą leksykograficznie konfliktującą ścieżkę i ewentualną liczbę dalszych dopasowań (`additional matches`). Polecenie zwraca `1` przed montowaniem Ext2, otwarciem dysku do kontroli ESP i weryfikacją plików.

Sprawdź urządzenia przez `szpontinstall --list`. Jeśli podłączono klon dysku, ustal, którą kopię chcesz zachować podłączoną. Wyłącz system, odłącz zbędną kopię i uruchom system ponownie. Sprawdź w `--list` aktualną nazwę dysku i ponów polecenie. Jeśli konflikt dotyczy dwóch partycji tego samego dysku, zabezpiecz dane i sprawdź tablicę GPT.

### Porównanie Ext2 z ISO

Aby porównać zainstalowany system z bieżącym ISO, uruchom jako root:

```sh
szpontinstall --verify --disk /dev/sdX
```

Przy brakującym lub wadliwym `fstab` polecenie zwraca `1` i wyjaśnia, że porównanie wymaga zgodnego wpisu root. Sprawdza źródło live, ale nie zaczyna czytać zawartości zainstalowanych plików z manifestu.

`--verify` stosuje te same zasady wyboru dysku, montowania tylko do odczytu, kontroli metadanych i sprzątania co `--inspect`. Odrzuca `--confirm-erase`. Porównuje pliki z manifestem ISO tylko przy poprawnym `fstab` i bez błędów operacyjnych, także gdy znacznika brakuje lub jest wadliwy. W pozostałych przypadkach zawartość pozostaje niesprawdzona. `fstab` może zawierać dodatkowe wpisy i komentarze. Weryfikacja porównuje typy, tryby i właścicieli plików i katalogów, rozmiary i CRC32 plików oraz cele dowiązań. Pomija dodatkowe pliki, np. w `/home`. Nie sprawdza ESP ani możliwości rozruchu.

Kod `0` wymaga zgodnych metadanych, poprawnego znacznika i wszystkich wpisów manifestu. Brak znacznika oznacza instalację niezatwierdzoną (kod `1`), nawet gdy pliki są zgodne. Polecenie nie ustala przyczyny ani nie tworzy znacznika. Przy niezgodności wskazuje ścieżkę i zwraca `1`; różnica może wynikać z lokalnych zmian lub innej wersji ISO i sama nie dowodzi awarii dysku. Odmowa lub błąd również daje `1`, błędne argumenty `2`.

### Kontrola ESP

Partycję rozruchową sprawdzisz osobno z bieżącego ISO:

```sh
szpontinstall --verify-esp --disk /dev/sdX
```

Wskaż cały niezamontowany dysk, także tylko do odczytu. Polecenie wymaga zgodnego układu GPT opublikowanego w SysFS i jednoznacznego PARTUUID drugiej partycji. Otwiera dysk tylko do odczytu, bez rezerwacji, tworzenia `/install` ani montowania Ext2. Sprawdza metadane FAT32 oczekiwane przez instalator i porównuje `EFI/BOOT/BOOTX64.EFI`, `boot/szpontos-kernel` oraz `boot/initramfs.tar` z ISO. Wzorzec `boot/limine/limine.conf` odtwarza z rzeczywistym PARTUUID root.

Kod `0` potwierdza zgodność czterech plików i metadanych ESP. Nie sprawdza zawartości Ext2 (do tego służy `--verify`) ani rzeczywistego rozruchu UEFI, który trzeba przetestować bez ISO. Kod `1` oznacza odmowę, błąd źródła ISO lub odczytu, niezgodność metadanych FAT32 albo zawartości pliku (ze ścieżką). Brak `--disk`, inny tryb w tym samym poleceniu lub `--confirm-erase` daje kod `2`.

### Wspólna kontrola ESP i Ext2

```sh
szpontinstall --verify-all --disk /dev/sda
```

Z bieżącego ISO wskaż cały niezamontowany dysk. Instalator raz odczytuje inwentarz urządzeń, sprawdza układ GPT i jednoznaczność PARTUUID root. Odmowa na tym etapie oznacza `not run` dla obu kontroli. Po dopuszczeniu dysku instalator sprawdza ESP jak w `--verify-esp`, a następnie metadane i wymagane pliki Ext2 jak w `--verify`, nawet po błędzie ESP. Dysk otwiera i Ext2 montuje tylko do odczytu.

Dla każdej partycji zobaczysz osobny wynik: `match` (zgodność), `mismatch` (niezgodność) lub `error` (błąd wykonania). Błąd odmontowania lub usuwania `/install` unieważnia wynik Ext2, ale zachowuje diagnozę ESP. Kod `0` wymaga dwóch wyników `match` i poprawnego sprzątania. Kod `1` oznacza odmowę, niezgodność lub błąd. Brak `--disk`, dodatkowy tryb lub `--confirm-erase` daje kod `2`. Kontrola nie zastępuje próby rozruchu bez ISO.

Po zakończeniu obu kontroli jedna linia `Recovery:` podpowiada, co zrobić dalej. Przy `not run`, błędzie wykonania lub błędzie sprzątania instalator pomija tę wskazówkę.

| ESP | Ext2 | Zalecenie |
|---|---|---|
| `match` | `match` | Spróbuj rozruchu UEFI bez ISO. Zgodność nie gwarantuje rozruchu. |
| `mismatch` | `match` | Sprawdź metadane ESP i pliki rozruchowe. |
| `match` | `mismatch` | Sprawdź metadane i wymagane pliki Ext2. |
| `mismatch` | `mismatch` | Sprawdź metadane i pliki obu partycji. |

Przy każdej niezgodności najpierw zabezpiecz dane. Do diagnostyki użyj tego samego obrazu ISO, z którego wykonano instalację. Różnice względem bieżącego ISO nie dowodzą awarii dysku.

Jeśli znacznika zatwierdzenia brakuje lub jest niepoprawny, `Recovery:` wskazuje niezatwierdzoną instalację Ext2, nawet gdy wymagane pliki są zgodne z ISO. Przy równoczesnej niezgodności ESP wskazuje też tę partycję. Nie twórz znacznika ręcznie.

### Kwalifikacja CLI z pełnego ISO przed pierwszym rozruchem

`make check-installer-cli-from-desktop` instaluje profil CLI z pełnego ISO. Po sprawdzeniu zawartości Ext2 test ponownie uruchamia system live z tego samego ISO i dwukrotnie wykonuje `/usr/bin/szpontinstall --verify-all --disk /dev/sda --profile cli`. Obie próby muszą zwrócić `0` i potwierdzić `File comparison profile: cli`, `ESP: match` oraz `Ext2: match`. W wyniku `Verified: N/N entries` obie liczby muszą odpowiadać liczbie rekordów z osadzonego `szpontinstall/cli.manifest`. Brak tego manifestu lub licznik z manifestu desktopowego oznacza błąd.

Przed pierwszą próbą i po drugiej test sprawdza diagnozę oraz wskazówki `--inspect`. Po każdej operacji sprawdza, czy usunięto montowanie i katalog `/install` oraz czy obraz dysku pozostał niezmieniony. Pierwszy rozruch z dysku następuje dopiero po obu udanych próbach, końcowej inspekcji i ponownym sprawdzeniu odcisku obrazu po wyłączeniu gościa live.

### Kwalifikacja desktopu przed pierwszym rozruchem

Po instalacji z pełnego ISO `make check-installer-desktop-uefi` ponownie uruchamia system live z tego samego ISO. Przed pierwszym rozruchem z dysku test dwukrotnie wykonuje `/usr/bin/szpontinstall --verify-all --disk /dev/sda --profile desktop`. Obie próby muszą zwrócić `0`, wypisać dokładnie jedną linię `File comparison profile: desktop`, potwierdzić `ESP: match`, `Ext2: match` i zgodność znacznika oraz `fstab` z PARTUUID. Obie liczby w końcowym `Verified: N/N entries` muszą odpowiadać liczbie wpisów manifestu desktopowego.

Przed pierwszą i po drugiej próbie test sprawdza diagnozę i wskazówki `--inspect`. Po każdej operacji sprawdza usunięcie montowania i katalogu `/install` oraz niezmienność obrazu dysku. Po wyłączeniu gościa ponownie porównuje odcisk obrazu. Błąd zatrzymuje próbę rozruchu z dysku. Raport `m3-report.json` wskazuje log `partitions-installer-verify-all-desktop.log` i metadane sesji `.json`.

Następnie test potwierdza, że `/usr/bin/szpontdesktop` występuje w manifeście desktopowym, a nie występuje w CLI. Na osobnej kopii sparse `desktop-content.img` zmienia jeden bajt tego pliku, zachowując rozmiar, właściciela, grupę, tryb, GPT, znacznik instalacji i `fstab`. Kontrola Ext2 musi przejść.

Z tego samego pełnego ISO test najpierw dwukrotnie wykonuje `--verify-all --disk /dev/sda --profile cli` na uszkodzonej kopii. Obie próby muszą zwrócić `0`, `ESP: match`, `Ext2: match` i `Verified: N/N entries` dla liczby rekordów w `szpontinstall/cli.manifest`. Wynik CLI potwierdza zgodność plików wymaganych przez CLI. Nie potwierdza integralności dodatkowych programów desktopu.

W nowej sesji z tego samego ISO i na tej samej kopii obie próby `--verify-all --disk /dev/sda --profile desktop` muszą zwrócić `1` i wypisać:

```text
File comparison profile: desktop
szpontinstall: /install/usr/bin/szpontdesktop: content verification failed
/dev/sda: ESP: match
/dev/sda: Ext2: mismatch
```

Po każdej próbie `/install` musi być odmontowany i usunięty. Odcisk kopii musi pozostać taki sam od zmiany bajtu do końca obu sesji. Raport M3 wskazuje osobne pliki `.log` i `.json` dla `partitions-installer-verify-all-desktop-content-cli` oraz `partitions-installer-verify-all-desktop-content` także przy niepowodzeniu drugiej sesji. Po sprawdzeniu odcisku oryginału test uruchamia z niego desktop przez UEFI bez ISO. Żaden profil nie gwarantuje poprawnego rozruchu.

## Generator obrazu CLI na hoście

Na Linuksie uruchom `bash scripts/setup_linux.sh` (instalacja pakietów używa `sudo`).
Samą kontrolę i tworzenie obrazu wykonuj jako zwykły użytkownik, bez montowania partycji.
Oprócz narzędzi do budowy systemu potrzebne są Python 3.9+ oraz zależności wybranego profilu:

| Profil | Narzędzia hosta |
|---|---|
| `image` | `readelf` (binutils), `sgdisk` (gdisk/gptfdisk), `mkfs.fat` i `fsck.fat` (dosfstools), `mcopy` (mtools), `mke2fs` i `e2fsck` (e2fsprogs). Generator nie wymaga QEMU ani OVMF. |

```sh
export PATH="$PATH:/usr/sbin:/sbin"
make check-uefi-tools UEFI_TOOLS_PROFILE=image # tylko generator
```

Kontrola sprawdza dostępność programów. `mke2fs -d` musi umieć czytać archiwa tar
przez libarchive. W katalogu projektu wybierz ścieżkę nowego pliku:

```sh
disk="$HOME/szpontos-cli.img"
make system-image-cli SYSTEM_IMAGE="$disk"
```

Domyślnie obraz trafia do `build/cli/szpontos-uefi.img` (ESP FAT32 512 MiB, Ext2 8192 MiB).
**Generator odmawia zastąpienia pliku lub dowiązania.** Wybierz nową nazwę albo uruchom
istniejący obraz bez ponownej generacji. Trwałe obrazy przechowuj poza `build/`, bo
`make clean` usuwa ten katalog. Przed eksperymentami wykonaj kopię wyłączonego dysku.

Gotowy plik podłącz jako dysk raw bez ISO. Zobacz [przykład QEMU z OVMF](testy-instalatora.md#ręczny-rozruch-obrazu-hosta-w-qemu-z-ovmf).
Parametry `make system-image` dla pulpitu opisują [etapy D2–D3](modernizacja-jadra.md#d2-obraz-instalacji-uefi);
pełny pulpit z dysku wymaga jeszcze osobnej weryfikacji.

## Wybór root i diagnostyka PID 1

PID 1 odczytuje całe `/proc/cmdline` (do 4095 bajtów parametrów jądra, bez LF dodawanego przez procfs).
Pusta linia lub brak `root=` oznacza tryb live. Osobny parametr `rescue` ma pierwszeństwo
nawet przed błędnymi opcjami root, niezależnie od kolejności. Oba tryby pomijają skan urządzeń.
Pozostałe parametry jądra niezwiązane z wyborem root są ignorowane.

Rozruch z dysku wymaga jednego `root=PARTUUID=<id>`. Domyślnie obowiązują `rootfstype=ext2`
i `rw`; `ro` wybiera montowanie tylko do odczytu. Bez znacznika można podać UUID GPT
bez rozróżniania wielkości liter lub identyfikator MBR (np. `abcd1234-01`, partycje `01`–`04`).
`szpontinstall.require_commit` wymaga jawnego root z niezerowym UUID GPT zapisanym małymi literami.
Błędny identyfikator, powtórzone `root=` lub `rootfstype=`, typ inny niż `ext2`, konflikt `ro`/`rw`
lub brak wymaganego root powodują `[BOOT] Invalid root boot options; using rescue` przed skanem.

PID 1 szuka partycji root w `/sys/class/block` najwyżej 20 razy, z przerwą 100 ms
tylko między próbami. Ponawia skan wyłącznie wtedy, gdy inwentarz jest kompletny, ale nie znaleziono root.
Rozpoznaje partycje po atrybutach `parent`, `partition`, `start` i `partuuid`, niezależnie od nazw i kolejności wpisów.
Każda partycja musi wskazywać widoczny dysk, a partycja GPT mieć poprawny, niezerowy PARTUUID.
Pusty dysk `unrecognized` i partycja MBR bez PARTUUID nie blokują rozruchu.
PID 1 próbuje raz zamontować Ext2 na `/newroot` dopiero po pełnym skanie z jednym dopasowaniem. Przyczynę
przejścia do powłoki ratunkowej wskazuje komunikat:

- `[BOOT] Root device for PARTUUID=<UUID> not found; using rescue` — wyczerpano próby bez znalezienia partycji.
- `[BOOT] Cannot enumerate /sys/class/block for PARTUUID=<UUID> (<błąd>); using rescue` — nie udało się otworzyć katalogu lub zakończyć skanu.
- `[BOOT] Incomplete block inventory at /dev/<urządzenie>: <przyczyna>; using rescue` — nie można potwierdzić jednoznaczności root. Sprawdź wskazaną partycję lub `partition_table` dysku. Status `stale`, `io-error`, `incomplete`, `unknown`, brak atrybutu lub nieprawidłowa wartość na dowolnym dysku wystarczą do odmowy montowania.
- `[BOOT] Ambiguous root PARTUUID; using rescue` — ten sam identyfikator ma więcej niż jedna partycja.
- `[BOOT] Cannot mount /dev/sda2 on /newroot for PARTUUID=<UUID> (<błąd>); using rescue` — wykryto urządzenie pod wskazaną ścieżką, ale montowanie nie powiodło się.

### Program init i biblioteki

Przed przeniesieniem montowań i `pivot_root` PID 1 wymaga na partycji Ext2 rzeczywistego
katalogu `/bin` oraz niepustego, zwykłego pliku `/bin/init` z co najmniej jednym bitem
wykonywania i dostępem `X_OK`. Dowiązanie symboliczne w którymkolwiek z tych dwóch miejsc
powoduje odmowę nawet wtedy, gdy prowadzi do poprawnego celu.

Także dla obrazów tworzonych na hoście PID 1 sprawdza przed przełączeniem root, czy
`/lib/libc.so` i `/lib/libm.so` prowadzą do niepustych plików zwykłych. Dopuszcza do 16
dowiązań na bibliotekę, wliczając dowiązania katalogów. Cele względne liczy od katalogu
dowiązania, a bezwzględne od `/newroot`. Plik dostępny tylko w initramfs nie wystarcza.
Brak składnika, cykl, wyjście ponad root, zbyt długa ścieżka lub niewłaściwy cel powodują
odmontowanie `/newroot` i start rescue na ramfs bez `Starting /bin/init from`. Komunikat
wskazuje bibliotekę, np. `[BOOT] Missing or invalid library /lib/libm.so; using rescue`.

## Pozostałe tryby zapisu

To alternatywy dla `--install`, a nie kolejne etapy instalacji. `--deploy`
przygotowuje świeży dysk, kopiuje system i weryfikuje go, ale nie instaluje
programu rozruchowego ani nie tworzy znacznika zatwierdzenia.

**Tryby zapisu zastępują tablicę partycji i mogą spowodować utratę danych.** Sprawdź model, rozmiar i plan przez `--list` i `--dry-run`. Wybierz **jedno** z poniższych poleceń. Zastąp oba wystąpienia `/dev/sdX` dokładnie tą samą ścieżką całego dysku.

```sh
szpontinstall --deploy --disk /dev/sdX --confirm-erase /dev/sdX
```

Aby zamiast tego przygotować dysk z pustymi systemami plików, uruchom:

```sh
szpontinstall --prepare-disk --disk /dev/sdX --confirm-erase /dev/sdX
```

Instalator zapisuje i sprawdza kolejno GPT, ESP FAT32 (512 MiB) oraz Ext2 (8192 MiB). **Przygotowany dysk nie jest jeszcze rozruchowy.** Trzeba na niego skopiować system i pliki rozruchowe. Formatowanie nie kasuje bezpiecznie zawartości wolnych bloków.

Aby zapisać wyłącznie GPT i ochronny MBR, bez formatowania, użyj zamiast tego:

```sh
szpontinstall --write-gpt --disk /dev/sdX --confirm-erase /dev/sdX
```

Wymagane są EUID 0 i wyłączna rezerwacja dysku. Po rezerwacji instalator ponownie sprawdza cel. Najpierw zapisuje zapasową tablicę GPT i jej nagłówek, wykonuje `fsync`, a następnie odczytuje i porównuje całą kopię zapasową. Tylko jeśli porównanie się powiedzie, zapisuje główną tablicę GPT, jej nagłówek i ochronny MBR. Po drugim `fsync` weryfikuje MBR i obie kopie GPT.

Po zapisie **uruchom system ponownie**, aby odczytać nowy układ partycji. Do tego czasu `--list` pokazuje `partition_table=stale`, a kolejny zapis jest zablokowany. Pierwszy błąd przerywa operację. Sprawdź wskazany etap i przyczynę: dysk może być częściowo zmodyfikowany, a instalator nie wycofuje zmian.

Kody zakończenia: `0` — powodzenie (także lista pusta lub z polami `unknown`), `1` — odmowa lub błąd operacji, `2` — błędne argumenty, w tym brak lub niezgodność potwierdzenia zapisu.

### Ograniczenia formatowania FAT32 i Ext2

[API FAT32](../userland/szpontinstall/install_fat32.h) tworzy pustą ESP na obrazie lub zarezerwowanym dysku z sektorami 512 lub 4096 B. Po pierwszym `fsync` odczytuje i porównuje każdy bajt metadanych od drugiego sektora ESP do końca katalogu głównego. Dopiero po udanym porównaniu zapisuje główny sektor rozruchowy (BPB). Po drugim `fsync` ponownie sprawdza cały zapisany zakres, łącznie z BPB.

**Formatowanie nie jest atomowe.** Błąd wczesnej weryfikacji pozostawia pierwszy sektor ESP bez zmian, ale pozostałe metadane są już nadpisane. Poprzedni system plików może być niezdatny do użycia. API nie wycofuje zmian.

[Biblioteka instalatora](../userland/szpontinstall/install_ext2.h) tworzy pusty Ext2 na partycji systemowej 8192 MiB. `install_ext2_write(fd, plan)` przyjmuje zwykły plik obrazu całego dysku, a `install_ext2_write_disk(fd, plan)` — deskryptor wyłącznie zarezerwowanego całego dysku lub jego kopię z `dup()`. Obie funkcje wymagają `O_RDWR` bez `O_APPEND` i rozmiaru zgodnego z planem. Dla sektorów 512 i 4096 B zapisują metadane porcjami do 64 KiB. CLI `szpontinstall --write-gpt` zapisuje tylko GPT.

Wywołujący musi utrzymać rezerwację od sprawdzenia zgodności GPT z planem do zakończenia formatowania. Funkcja sprawdza geometrię dysku, ale nie odczytuje GPT. Po błędzie I/O wywołujący musi przerwać instalację i potraktować partycję jako potencjalnie częściowo nadpisaną. Nawet gdy wczesna weryfikacja zatrzyma zapis przed zmianą głównego superbloku, pozostałe metadane mogły już ulec zmianie.
