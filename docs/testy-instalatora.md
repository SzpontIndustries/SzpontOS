# Testy instalatora i kwalifikacja UEFI M3

## Odzyskiwanie przerwanego zapisu UTF-8

`make check-installer-m3-host` uruchamia także rzeczywistą ścieżkę C w `homecheck`
w prywatnym katalogu tymczasowym. Proces ma logiczną tożsamość `1000:1000`, a
wrapper hostowy wymusza `EPERM` dla każdego `fchown`; regresja musi przejść bez
wywołania tej funkcji. Własność dokumentu pochodzi z `open(..., O_CREAT)` przez
użytkownika, tryb `0640` jest ustawiany przez `fchmod`, a `commit_file` wykonuje
`write`, `fsync` i `close`. Celowo przerwany zapis korzysta z tego samego etapu
deskryptora dla dokumentu, lecz osobno zamyka niepełny `.new` i nie wykonuje
`rename`.

Hostowy przebieg CLI uruchamia `homecheck utf8-crash` przy pierwszym rozruchu.
Polecenie zapisuje kontrolowany plik `.new` z nazwą `niepoprawny-zażółć.new`,
pozostawia go po przerwaniu i nie podmienia celu `recovery-zażółć.txt`. Taki
rozruch nie jest zaliczany jako zakończony zapis. Przy kolejnym rozruchu
`homecheck utf8-recover` wykrywa i usuwa pozostałość, zapisuje dokładne bajty
UTF-8, sprawdza typ regularny, tryb `0640`, właściciela `1000:1000` oraz jedną
liczbę dowiązań. Otwarty deskryptor starego celu zachowuje poprzedni inode do
chwili `rename`.

Diagnostyka zawiera fazę, ścieżkę i nazwę wpisu. Nazwy z nieASCII oraz bajtami
niepoprawnymi dla UTF-8 są renderowane przez `surrogateescape`, więc nie mogą
wywołać `UnicodeEncodeError`.

`make check-uefi` sprawdza obraz wygenerowany na hoście. [Kwalifikacja M3](#kwalifikacja-m3)
sprawdza instalację wykonaną przez gościa z ISO na tymczasowym dysku i rozruch bez ISO.
Ręczną instalację opisuje [instrukcja instalatora](instalacja.md). W przykładach
poleceń gościa `/dev/sdX` oznacza dysk testowy, zwykle `/dev/sda`.

## Przyrostowa kompilacja instalatora

`make check-installer-incremental` wymaga Pythona 3, GNU Make i kompilatora `cc`
z preprocesorem C i C++. Test uruchamia `userland/szpontinstall/Makefile` na
osobnych kopiach w katalogach tymczasowych. Preprocesor tworzy rzeczywiste pliki
zależności `.d`, a linkowanie jest symulowane. Test sprawdza decyzje Make o
przebudowie, nie poprawność kodu wynikowego. Nie wymaga gotowego `build/` ani QEMU.

Każdy wiersz `PASS` oznacza zgodność zestawu przebudowanych plików w danym profilu.
`no changes` wymaga braku kompilacji i linkowania. Zmiana czasu `install_gpt.h`
ma odświeżyć wszystkich konsumentów, także `blockcheck`. Podgląd
(`szpontinstall-preview`) jest obecnie modułem `install_preview.o` w
`libszpontinstall.so` w obu profilach. Zmiana biblioteki wymaga ponownego linkowania
programów. Zmiana źródła GUI ma przebudować tylko jego obiekt i `szpontinstall-gui`.
Profil `cli` buduje `szpontinstall` i `blockcheck` bez źródeł i bibliotek GUI.
Przy `FAIL` sprawdź profil i nazwę zmienionego pliku: `missing` wskazuje brakujące
przebudowy, a `unexpected` zbędne. Błąd samego Make wypisuje dziennik polecenia.

## Powrót do wyboru dysku w GUI

`make check-partitions-host` uruchamia preflight na drugim dysku testowego
inwentarza. Sprawdza istniejące partycje, montowanie dysku lub potomka, nieznany
stan montowania i zajęty `/install`. Kontroluje brak otwarć do zapisu i montowań,
odrzucenie potwierdzenia oraz powiązanie `--inspect` z właściwym dyskiem nawet
po zmianie wyboru. Test protokołu sprawdza obydwa profile i odrzucenie wyniku
dla innego urządzenia.

`make check-partitions-host` sprawdza sygnał `safe_to_reselect` bez analizowania
treści komunikatów. Test symuluje odmowę `INSTALL_UEFI` przy `DISK_UNCHANGED`
z `CLEANUP_OK` lub `CLEANUP_NOT_NEEDED` i sprawdza, że kontroler odrzuca ponowne
potwierdzenie. Obejmuje też częściowy zapis, nieudane sprzątanie, brak błędu
silnika, błędy dziennika, niepełną lub brakującą ramkę i błędny kod wyjścia.

## Ponowienie zapisu SzpontEdit na hoście

`make check-szpontedit-host` wymaga kompilatora C++17 i linkera z `--wrap`.
Test uruchamia kod zapisu edytora bez GUI w katalogu tymczasowym. Tylko testowy
program przechwytuje `fsync` i zwraca `EIO` dla wybranego rodzaju
deskryptora. Dla zwykłego zapisu i „Save as” sprawdza dwa momenty awarii:

- Przed `rename` błąd synchronizacji pliku pozostawia poprzedni dokument i jego
  stan referencyjny, także gdy wcześniejszy zapis nadal wymaga synchronizacji.
- Po `rename` nowe bajty są już widoczne pod docelową ścieżką. Błąd synchronizacji
  katalogu pozostawia znacznik zmian i ostrzeżenie przy zamykaniu. Pierwsze Ctrl+S
  bez dalszych zmian ponownie otrzymuje `EIO`, następne synchronizuje katalog.
  Obie próby zachowują inode bez dodatkowego `rename` ani plików `.szpontedit-*`.
  Dopiero sukces usuwa ostrzeżenie. Po dalszej edycji można zapisać nową wersję.

Test wymusza też `EROFS` i `ENOSPC` przy tworzeniu pliku tymczasowego oraz
`ENOSPC` i `EIO` po zapisaniu pierwszych trzech bajtów. Sprawdza, czy przy braku
miejsca edytor proponuje zwolnienie miejsca lub „Save as” w innej lokalizacji.
Błąd `close` jest zgłaszany tylko wtedy, gdy wcześniej nie zawiodły `write` ani
`fsync`. Po każdej odmowie test sprawdza oryginał, niezapisany bufor, usunięcie
pliku tymczasowego i skuteczne ponowienie zapisu.

Przy zapisie przez Ctrl+S i zastępowaniu istniejącego celu przez „Save as” test
w osobnych próbach wymusza jednorazowy błąd `EPERM` lub `EIO` z `fchmod` pliku
tymczasowego. Wtedy edytor odrzuca zapis przed `fsync`. Test symuluje też sukces
`fchmod` z dodanym lub utraconym prawem odczytu dla grupy albo z dodatkowym bitem
`sticky`. Wtedy odmowa następuje po `fsync`. W każdym przypadku test sprawdza,
że edytor nie wykonał `rename`, usunął plik tymczasowy i zachował niezapisane zmiany
oraz dotychczasowe pliki. Ponowienie musi zapisać nową treść z trybem celu
(`0600` lub `0640`), nawet gdy źródło „Save as” ma inne uprawnienia.

Edytor porównuje cel z pierwotną migawką po zapisaniu bajtów do pliku tymczasowego
i ponownie po udanym `fsync`, kontroli metadanych i zamknięciu deskryptora,
tuż przed `rename`. Druga kontrola ogranicza okno wyścigu, ale nie zapewnia
atomowego compare-and-swap: inny proces może zmienić cel między odczytem a `rename`.

Po udanej synchronizacji pliku tymczasowego, przed powrotem z `__wrap_fsync`,
test jednorazowo zmienia treść lub uprawnienia celu, podmienia inode przy
identycznej treści, usuwa plik albo tworzy go pod wolną nazwą „Save as”.
Edytor musi zgłosić właściwy konflikt, usunąć plik tymczasowy bez `rename`
i zachować zewnętrzną zmianę oraz tożsamość dokumentu. Test odzyskuje niezapisany
bufor przez „Save as” pod inną nazwą.

Bez `chown` i uprawnień administratora test zmienia
osobno oczekiwany UID lub GID dokumentu i potwierdzonego celu „Save as”.
Przechwytuje też `fstat`, by zasymulować inną własność pliku tymczasowego.
Odmowa musi zachować treść, inode, tryb, UID i GID obu plików, usunąć plik
tymczasowy i pozostawić bufor do odzyskania przez „Save as”. Konflikt własności
przy ponowieniu Ctrl+S nie może wywołać synchronizacji katalogu ani skasować
`sync_pending`.

Osobny przypadek pozostawia plik zapisywalny, ale zmienia tryb katalogu na
0555. Test uruchomiony jako root porzuca uprawnienia w prywatnym katalogu.
Rzeczywista odmowa `mkstemp` musi zachować oryginalny inode, treść i stan
niezapisanych zmian. „Save as” zapisuje cały bufor w katalogu nadrzędnym.

Test tworzy drugą nazwę pliku przez `link()` przed otwarciem dokumentu, po jego
otwarciu oraz po pobraniu migawki `Destination`. Plik można odczytać, ale gdy
`st_nlink > 1`, Ctrl+S i „Save as” nad takim celem odmawiają zastąpienia inode.
Kontrola obejmuje też ponowny odczyt celu po zapisaniu pliku tymczasowego.
Po prefiksie `[SzpontEdit] Save rejected:` pojawia się `file has multiple hard links`
dla otwartego dokumentu lub `destination has multiple hard links` dla celu „Save as”
i ponownej walidacji. Obie nazwy zachowują wspólny inode, treść, tryb, UID, GID
i liczbę dowiązań. Nie pozostaje plik `.szpontedit-*`. Stan dokumentu i zmiany
w buforze pozostają dostępne do zapisu pod wolną nazwą w niezależnym inode.
Po usunięciu dodatkowego dowiązania Ctrl+S znów zapisuje dokument. Przy
`sync_pending` bez dalszych zmian Ctrl+S może ponowić samo `fsync` katalogu
nawet z dodatkowym dowiązaniem, bo nie zastępuje pliku.

Test sprawdza osobno `S_ISUID`, `S_ISGID` i `S_ISVTX`. Ctrl+S i „Save as”
odmawiają zastąpienia pliku z takim bitem i sugerują zapis pod nową nazwą.
Zmiana samego bitu po otwarciu dokumentu lub pobraniu migawki `Destination`
powoduje konflikt uprawnień. Oryginał zachowuje treść, inode, UID, GID i pełny
tryb. Nie pozostaje plik `.szpontedit-*`, a bufor można odzyskać pod nową
nazwą z trybem `0600`. Ponowienie samego `fsync` katalogu jest możliwe tylko
przy zgodnym stanie dokumentu, w tym bitach specjalnych.

Wynik `PASS` dotyczy operacji na plikach i stanu
dokumentu używanego przez GUI; test nie uruchamia X11 ani QEMU.

## Trwała podmiana przez `rename --fsync` na hoście

`make check-rename-fsync-host` kompiluje rzeczywisty `userland/bin/rename.c` z
linkerowym `--wrap=fsync` i `--wrap=rename`, a następnie uruchamia go na plikach
w katalogu tymczasowym. Wrapper rozpoznaje deskryptor katalogu przez `fstat` i
`S_ISDIR`, więc test nie zależy od kolejności wywołań ani numerów deskryptorów.
Operacje, których test nie wstrzykuje, trafiają do funkcji systemowych.

Test wymaga dla sukcesu kolejności `fsync` pliku, `rename`, `fsync` katalogu,
statusu 0 i dokładnych bajtów celu. Przy wymuszonym `EIO` pliku oczekuje statusu
1, diagnostyki `rename: fsync source`, braku `rename` oraz niezmienionych obu
plików. Przy `EIO` katalogu oczekuje statusu 1 i diagnostyki
`rename: fsync directory`, ale także potwierdza, że podmiana już nastąpiła:
źródło zniknęło, a cel zawiera nowe dane. Ten ostatni stan nie jest traktowany
jako dowód trwałości na dysku. `check-installer-m3-host` uruchamia ten test
przed pozostałą kwalifikacją hostową.

## Desktopowy initramfs na hoście

`make check-installer-desktop-payload` buduje w razie potrzeby `build/initramfs.tar`
z domyślnego profilu desktopowego. Oprócz narzędzi do budowy systemu potrzebne są
Python 3 i kompilator C17 hosta. Test działa bez QEMU, ISO, montowania i uprawnień
administratora. Rozpakowuje archiwum do katalogu tymczasowego, odtwarzając dowiązania
tak jak SzpontOS. Porównuje tryby i właścicieli z manifestem oraz sprawdza wpisy
`usr/bin/Xorg`, `usr/bin/szpontlogin`, `usr/bin/szpontdesktop` i `etc/rc.conf`
z aktywnym `x11_enable="YES"`.

Hostowa kompilacja instalatora wykonuje `--verify-source` i `--preflight --disk /dev/sda` z `--profile desktop`
na syntetycznym inwentarzu pustego dysku (8706 MiB, sektory 512 B). Test wymaga
poprawnych zasobów UEFI, planu GPT z ESP 512 MiB i Ext2 8192 MiB oraz braku prób
otwarcia urządzenia docelowego. Po zmianie bajtu w kopii `etc/szpontinstall.manifest`
obie operacje muszą zgłosić błąd nagłówka, długości lub sumy kontrolnej manifestu,
bez komunikatu o niedostępnym profilu. Zmiana jednego bajtu kopii `szpontdesktop` musi
zostać wykryta przez kontrolę źródła. Po przywróceniu pliku niezależna zmiana bajtu
`BOOTX64.EFI` musi zatrzymać preflight. Próby nie zmieniają `build/rootfs`, archiwum
ani manifestu.

## Instalacja desktopu w QEMU

Przy instalacji z pełnego ISO kreator dla obu profili (CLI i desktop) otrzymuje
cel `/dev/sda` i oznaczony dysk kontrolny `/dev/sdb` (32 MiB). Test porównuje
SHA-256 całego obrazu `/dev/sdb` przed uruchomieniem maszyny i po jej zamknięciu.
Zmiana choćby jednego bajtu przerywa kwalifikację przed inspekcją, weryfikacją
i rozruchem. Komunikat wskazuje profil i `/dev/sdb`. Kontrola korzysta z tej
samej sesji QEMU co instalacja. Próba awarii GPT desktopu odbywa się osobno.

`make check-partitions-host` sprawdza dla każdego profilu cztery przypadki:
brak zmian oraz zmianę bajtu przy starcie, podczas instalacji lub przy zamykaniu
maszyny. Symulacja działa bez QEMU.

Przed uruchomieniem kreatora z pełnego ISO test zapisuje kopię manifestu
w `/tmp` gościa i uszkadza wyłącznie manifest wybranego profilu w RAM:

| Scenariusz | Uszkodzony manifest | Polecenie, które nadal musi zwrócić 0 |
|---|---|---|
| `make check-installer-cli-from-desktop` | `/szpontinstall/cli.manifest` | `szpontinstall --verify-source --profile desktop` |
| `make check-installer-desktop-uefi` | `/etc/szpontinstall.manifest` | `szpontinstall --verify-source --profile cli` |

Dla wybranego profilu `--preflight` i `--install` z potwierdzeniem wymazania
`/dev/sda` muszą zwrócić 1, wskazać ścieżkę wadliwego manifestu, błąd nagłówka,
długości lub sumy kontrolnej oraz potwierdzić brak zmian na celu. Test wyklucza
gotowość do instalacji, zapis GPT, formatowanie FAT32 i Ext2 oraz wdrażanie systemu.
Po każdej odmowie sprawdza brak montowania Ext2 i katalogu `/install` oraz porównuje
odciski `/dev/sda` i `/dev/sdb` ze stanem sprzed próby. Przywraca manifest przed
instalacją w tej samej sesji, a przy błędzie również podejmuje próbę przywrócenia.
Ewentualny błąd przywracania uzupełnia pierwotną diagnozę. `make check-partitions-host`
sprawdza oba profile, w tym zmianę każdego dysku przy każdej odmowie i obsługę błędów.

`make check-installer-cli-from-desktop` (`--cli-from-desktop`) wybiera CLI
w kreatorze pełnego ISO. Liczniki kopiowania i weryfikacji muszą odpowiadać
`szpontinstall/cli.manifest`. Dla desktopu i nośnika wyłącznie CLI obowiązuje
`etc/szpontinstall.manifest`.

Test sprawdza brak `startx` i `szpontdesktop` na Ext2 i dwukrotnie uruchamia
`--verify-all` dla profilu CLI z pełnego ISO. Następnie, tak samo jak po instalacji
CLI przez GUI (`--gui`), uruchamia dwie niezależne sesje QEMU bez ISO na tym
samym obrazie dysku i z tą samą kopią OVMF VARS. W obu sprawdza PARTUUID z GPT,
start PID 1 z `/dev/sda2`, montowanie tej partycji jako `/` (Ext2 `rw`), wynik
`uname -s` w powłoce konsoli oraz brak X11.

1. `first`: zapisuje różne, losowe znaczniki w `/home/szpont/cli-check.txt`
   i `/etc/cli-check.txt`, wykonuje `/bin/sync` i czeka na zakończenie `poweroff`.
2. `reboot`: bez ponownego zapisu sprawdza oba znaczniki i wyłącza gościa.
   `/bin/ls --numeric-stat` zwraca `uid gid tryb_ósemkowy bajty ścieżka`.
   Test wymaga zwykłego pliku pod dokładną ścieżką (odrzuca dowiązania symboliczne),
   sprawdza liczbę bajtów wraz z końcowym LF i porównuje jedyny wiersz z `cat`.
   Profil CLI nie zawiera `wc`.

Zarówno dla `--cli-from-desktop`, jak i dla CLI z kreatora `--gui` host przed
`first` sprawdza geometrię root i oblicza sumy SHA-256 obszarów przed i za root.
Po `first` i `reboot` porównuje rozmiar obrazu i obie sumy z tą samą migawką.
Zmiana GPT, ESP lub wolnego miejsca poza root przerywa test przed kolejnym
startem. Przy błędzie gościa diagnostyka integralności uzupełnia pierwotny wyjątek.

Brak pliku, zmiana danych, rescue lub start X11 przerywa test ze wskazaniem fazy
i logu. Dla `--cli-from-desktop` są to `build/uefi-4cpu-installer-cli-from-desktop-<first|reboot>.log`.

### Trzy rozruchy CLI i atomowa aktualizacja ustawień oraz dokumentu UTF-8

#### Kontrakt diagnostyki różnic bajtowych

Kontrole dokumentu UTF-8, `appearance.conf` oraz payloadów używają wspólnego
formatu:

```
<faza>: <ścieżka>: <rodzaj>: expected=<N> actual=<M> first differing byte offset=<O>
```

Faza to np. `second boot` lub `desktop payload`. Rodzaj to `content changed`,
`truncated` albo `extra data`. `O` wskazuje pierwszy różny bajt od zera lub
koniec krótszego pliku, gdy wspólny prefiks jest identyczny. Przy przerwanym
odczycie `actual>=M` zastępuje `actual=M`, jeśli rozmiar inode jest nieznany
lub mniejszy niż liczba odebranych bajtów. Porównanie strumieniowe ma limit
`expected + 1` bajtów i nie gromadzi całego pliku. Komunikat nie zawiera
treści plików; znaki sterujące i niepoprawne bajty nazw są zapisywane
w postaci sekwencji ucieczki, np. `\n` i `\udcff`.

#### Test hostowy Ext2

`make check-installer-cli-ext2-host` (także w `make check-installer-m3-host`)
wymaga Pythona 3 i narzędzi `mke2fs`, `debugfs`, `e2fsck` z e2fsprogs. Test
tworzy tymczasowy obraz Ext2 o rozmiarze 8 MiB bez montowania, roota i QEMU.
Po każdym etapie uruchamia te same kontrole offline co test UEFI:

1. `first`: `/home/szpont/Documents/cli-check.txt` zawiera dokładne bajty UTF-8
   `Zażółć gęślą jaźń\nWersja 1\n`, a `/home/szpont/.config/szpontos/appearance.conf`
   ma motyw `light`, skalę `125`, pustą tapetę i wyrównanie `center`.
2. `second`: drugi wiersz dokumentu zmienia się na `SzpontOS\n`, ustawienia na
   `dark`, `150`, pustą tapetę i `right`. `debugfs` tworzy każdy nowy plik przed
   usunięciem starego, więc oba numery inode muszą się zmienić.
3. `third`: bez zapisu oba pliki zachowują bajty i numery inode z `second`.

W każdej fazie wymagane są zwykłe pliki `0600`, `1000:1000`, z jednym dowiązaniem,
bez `cli-check.txt.new` ani `.szpont-XXXXXX`. Wynik `OK` oznacza także czysty
`e2fsck -fn` oraz wykrycie celowych naruszeń tych warunków. Przy różnicy treści
komunikat podaje fazę, ścieżkę i `first differing byte offset` liczony od zera:
zamiana `ż` na `ź` w pierwszym wierszu daje offset 3, cofnięcie motywu daje 6.

Po każdym rozruchu `stream_debugfs` porównuje wynik `debugfs cat` z wzorcem
w pamięci. Czyta stdout fragmentami do 8192 bajtów, łącznie najwyżej o jeden
bajt więcej niż długość wzorca (8194 dla dokumentu `rename-check/document.txt`).
Pierwsza różnica przerywa odczyt i kończy proces. Limit dotyczy bajtów pobranych
z potoku przez hosta, nie wewnętrznych odczytów `debugfs` z Ext2.

Raport podaje fazę, ścieżkę gościa i offset od zera. Po przerwaniu odczytu
korzysta z rozmiaru inode z wcześniejszego `stat` lub podaje dolną granicę
(`actual>=N`), gdy rozmiar jest nieznany. Dopiero poprawne zakończenie `debugfs`
potwierdza obcięcie i jego dokładny rozmiar. Timeout (30 s), niezerowy status
i błędy na stderr mają osobną diagnostykę. Oba układy korzystają z już wyodrębnionych
partycji. Przy osobnym `/home` host czyta `/szpont/persist.txt`, ale raportuje
`/home/szpont/persist.txt`.

Kwalifikacja obrazu CLI wykonuje trzy rozruchy tego samego dysku: `first` uruchamia
`homecheck create` i zapisuje początkowy `appearance.conf`, `second` uruchamia
`homecheck update`, sprawdza poprzednią treść i publikuje wersję zaktualizowaną,
a `third` uruchamia wyłącznie `homecheck verify-updated`. Aktualizacja używa pliku
tymczasowego, `fsync` pliku, `rename` i `fsync` katalogu. Otwarty deskryptor starego
pliku musi nadal czytać pierwotne bajty, a po `rename` mieć `st_nlink == 0`.

Po każdym rozruchu host odczytuje właściwą dla fazy wersję z Ext2 i wymaga zwykłego
pliku `0600` należącego do `1000:1000`. Regresje odrzucają pozostawienie starej
wersji po drugim rozruchu, cofnięcie ustawień po trzecim oraz błędny typ, tryb lub
właściciela. Diagnostyka zawiera fazę i ścieżkę `appearance.conf`, a kontrola GPT,
ESP, wolnych obszarów i sąsiedniego dysku pozostaje aktywna.

Po każdym z trzech `poweroff` kontrola strumieniowa `debugfs ls -p` sprawdza także
pełny listing `/home/szpont/.config/szpontos`. Odrzuca nieoczekiwane nazwy
`.szpont-XXXXXX`, zgodne z sześcioma znakami zestawu używanego przez `mkstemp`
w `homecheck save`, i podaje fazę, katalog oraz nazwę wpisu. `appearance.conf`
oraz inne, niezwiązane pliki użytkownika są dozwolone; dotychczasowe kontrole
treści i metadanych `appearance.conf` nadal obowiązują. Parser zachowuje limity
wiersza i całego strumienia, także gdy wpis przychodzi w kilku fragmentach.
Weryfikacja korzysta z już wyodrębnionego obrazu partycji w tej samej ścieżce
offline, bez kolejnej ekstrakcji.

W tych samych sesjach `homecheck` sprawdza `/home/szpont/Documents/cli-check.txt`:

1. `first` tworzy szkic `Zażółć gęślą jaźń\nWersja 1\n`.
2. `second` odczytuje szkic i zastępuje go tekstem `Zażółć gęślą jaźń\nSzpontOS\n`.
   Oba zapisy używają `cli-check.txt.new`, `fsync` pliku, `rename` i `fsync` katalogu
   `Documents`. Po zastąpieniu stary deskryptor nadal musi zwracać szkic.
3. `third` otwiera dokument wyłącznie do odczytu i wymaga zaktualizowanej wersji.

Gość oraz host przez `debugfs` po każdym `poweroff` sprawdzają typ zwykłego pliku,
tryb `0600`, UID:GID `1000:1000`, rozmiar, dokładne bajty UTF-8 z końcowym LF
i brak wpisu `cli-check.txt.new`. Obie wersje mają tę samą długość. Przy różnicy
treści raport podaje fazę, ścieżkę, oczekiwaną i rzeczywistą długość w bajtach
oraz liczony od zera offset pierwszego różnego bajtu (przy wspólnym prefiksie
jest to długość krótszej wersji).

`make check-installer-desktop-uefi` porównuje zakres obu profili przed rozruchem
desktopu. Po sprawdzeniu oryginału test potwierdza, że tylko manifest desktopowy
wymienia `/usr/bin/szpontdesktop`, i zmienia jeden bajt tego pliku na kopii
`desktop-content.img`. Obie sesje korzystają z tego samego pełnego ISO i tej
samej kopii. Każda wykonuje `--verify-all` dwukrotnie:

| Kolejność i profil | Status każdej próby | ESP | Ext2 | Wymagany wynik |
| --- | --- | --- | --- | --- |
| 1. `cli` | `0` | `match` | `match` | `Verified: N/N entries`, gdzie N to liczba rekordów `szpontinstall/cli.manifest` |
| 2. `desktop` | `1` | `match` | `mismatch` | `szpontinstall: /install/usr/bin/szpontdesktop: content verification failed` |

`Ext2: match` dotyczy metadanych instalacji i plików wybranego manifestu.
CLI nie sprawdza plików wyłącznie desktopowych, a nawet pełny profil nie
porównuje całego dysku bajt po bajcie. Niezmienność kopii między sesjami
i po nich oraz oryginału przed rozruchem test sprawdza osobno przez SHA-256.
W razie błędu drugiej sesji raport M3 zachowuje log i metadane JSON obu
wariantów: `desktop-content-cli` i `desktop-content`.

`make check-installer-gui-uefi` uruchamia kreator SzpontUI z ISO desktopowego
na osobnych parach dysków AHCI. Klawiaturą QMP wybiera dysk i profil:

| Profil | `/dev/sda` | `/dev/sdb` | Wybór dysku | Błędne potwierdzenie |
| --- | --- | --- | --- | --- |
| CLI | cel 8706 MiB | kontrolny 32 MiB | Home | `/dev/sdb` |
| desktop | kontrolny 32 MiB | cel 8706 MiB | Home, ↓ | `/dev/sda` |

Test sprawdza nazwę celu podczas preflight i na ekranie potwierdzenia.
Po wpisaniu `/dev/s` naciska Esc i sprawdza powrót do tego samego dysku.
Sam Enter musi uruchomić nowy preflight dla tego samego dysku i profilu.
W próbie anulowania Esc wraca z nowego podglądu, a kolejne Esc zamyka kreator
z kodem `1`. Po tej próbie oraz po osobnej próbie odrzucenia ścieżki sąsiedniego dysku
test porównuje SHA-256 obu obrazów z początkowymi sumami. W próbie instalacji
po ponownym sprawdzeniu wpisuje pełną ścieżkę celu, co wymaga wyczyszczenia
poprzedniego wpisu. Klawiszem Esc zamyka okno przy rozpoczęciu
kopiowania, a następnie sprawdza status procesu oraz nazwę celu, liczniki kopiowania
i weryfikacji manifestu profilu i wynik sprzątania w dzienniku. Po wyłączeniu gościa
potwierdza niezmienność SHA-256 dysku kontrolnego. Na dysku docelowym weryfikuje GPT,
ESP, Ext2, `fstab`, znacznik instalacji i zawartość profilu (m.in. `szpontdesktop`
tylko na desktopie). Przy błędzie raportuje profil, oczekiwany dysk, ostatni stan kreatora
i ścieżkę do `partitions-installer-gui-<profil>-<etap>.log`.

Po inspekcji hostowej każdego profilu test uruchamia pełne ISO w nowej maszynie
z samym obrazem docelowym. Jest on teraz widoczny jako `/dev/sda`, także dla
desktopu instalowanego na `/dev/sdb`. Między dwiema inspekcjami instalacji
test dwukrotnie wykonuje `--verify-all --disk /dev/sda --profile <profil>`.
Sprawdza ESP i zawartość Ext2 według manifestu wybranego profilu, a po każdym
poleceniu kontroluje sprzątanie montowań i niezmienność SHA-256 obrazu.
Po wyłączeniu gościa ponownie porównuje sumę. Błąd blokuje rozruch z dysku;
diagnostyka wskazuje profil i `partitions-installer-verify-all-gui-<profil>.log`.

Po udanej weryfikacji test uruchamia ten sam obraz pod OVMF bez ISO: dwa razy dla CLI i trzy dla desktopu.
Wymaga profilu narzędzi `uefi` i tworzy osobną kopię OVMF VARS dla każdej
instalacji. Przy każdym rozruchu sprawdza PARTUUID z GPT odczytany po instalacji,
start PID 1 z oczekiwanej partycji i montowanie jej jako `/` na Ext2 `rw`.
W CLI oba rozruchy odbywają się bez sąsiada (`/dev/sda2`) z opisaną wyżej
kontrolą trwałości danych w `/home/szpont` i `/etc` oraz konsoli bez X11.

Na desktopie test za każdym razem loguje użytkownika i czeka na gotowość pulpitu:

1. `first`: na pierwszym porcie AHCI podłącza oryginalny `neighbor.img` z instalacji,
   na drugim dysk systemowy (`/dev/sdb2`). Zapisuje unikalny plik w `/home/szpont`
   i wykonuje `sync`. Po zamknięciu QEMU porównuje SHA-256 sąsiada z odciskiem
   sprzed rozruchu. Zmiana przerywa kwalifikację przed drugim startem.
2. `reboot`: po odłączeniu sąsiada wymaga `/dev/sda2` z tym samym PARTUUID
   oraz dokładnej treści i liczby bajtów pliku, w tym końcowego znaku nowej linii.
3. `third`: po kolejnym wyłączeniu ponawia kontrolę na samym dysku systemowym.

Rescue, niezgodny PARTUUID, przedwczesne zakończenie X11
lub przekroczenie limitu czasu przerywa test z nazwą profilu, etapem i ścieżką
do logu: `build/uefi-4cpu-installer-gui-cli-<first|reboot>.log` lub
`build/desktop-uefi-*/uefi-4cpu-<first|reboot|third>.log`.

### Trzy zimne rozruchy desktopu

Uruchom `make check-installer-desktop-three-boots` (alias poniższego celu).
Po instalacji test porównuje SHA-256 całego sąsiedniego dysku `/dev/sdb`
z wartością sprzed instalacji. Każdy start używa nowego procesu QEMU, tego
samego obrazu systemu i tej samej roboczej kopii OVMF VARS. Test wymaga kolejno
komunikatów `startx` o uruchomieniu Xorg, `szpontlogin` o gotowości i
`szpontdesktop` o rozpoczęciu sesji. Każdą sesję kończy wylogowanie i `poweroff`.

`make check-installer-desktop-uefi` uruchamia pełne `build/szpontos.iso`, wybiera
desktop w kreatorze i wyłącza gościa. Test porównuje pliki Xorg, SzpontDesktop
i bibliotek na Ext2 z initramfs, sprawdza `fstab` i znacznik instalacji oraz
weryfikuje FAT32, pliki EFI, jądro, archiwum ratunkowe i PARTUUID w Limine.
Następnie trzykrotnie uruchamia ten sam dysk pod OVMF bez ISO (profil narzędzi
`uefi`). Przy każdym starcie sprawdza PID 1, PARTUUID i montowanie `/dev/sda2`
jako `/` w trybie `rw`, po czym loguje użytkownika `szpont` w SzpontDesktop.
Przed pierwszym zapisem edytora powłoka tworzy `/home/szpont/.szpontedit-Az_9-0`
z osobnym wierszem `interrupted-<UUID>` zakończonym LF. Test sprawdza treść
i liczbę bajtów (`cat`, `wc -c`), po czym wykonuje `/bin/sync`. Plik symuluje
pozostałość po przerwanym zapisie. Scenariusz sprawdza współistnienie z takim
plikiem, bez wymuszania kolizji nazw `mkstemp`.

W dwóch pierwszych sesjach test czeka do 20 s na `[SzpontEdit] Editor ready` od znacznika
konsoli sprzed uruchomienia edytora. Okno zgłasza gotowość tylko raz, gdy
uzyska fokus X11 i przekaże wejście do pola tekstowego. Stary wpis, połączenie
innej aplikacji ani komunikat MIT-SHM nie wystarczają. Po przekroczeniu limitu
`SzpontEdit startup timeout` test przerywa sesję przed wpisaniem tekstu lub Ctrl+O.

W pierwszej sesji przez klawiaturę QMP zapisuje losowy tekst w SzpontEdit do
`/home/szpont/desktop-check.txt`. Dopiero po potwierdzeniu treści i liczby bajtów
odczytuje przez `/bin/ls --numeric-stat`
w gościu UID i GID (1000:1000), tryb (zwykły plik `0600`) i rozmiar w bajtach.
Przed pierwszym zastąpieniem pliku powłoka tworzy obok niego `notes.txt`
z niezależnym wierszem `notes-<UUID>` zakończonym LF (1000:1000, `0640`).
Test wymaga różnych numerów inode i jednego dowiązania dla każdego dokumentu.
Bezpośrednio po Ctrl+S, po ponownym rozruchu oraz offline po obu wyłączeniach
sprawdza, czy `notes.txt` zachował treść, rozmiar, inode, liczbę dowiązań,
właściciela, grupę i tryb.

W tym samym oknie test podwaja tekst, aż przekroczy granicę bloku Ext2
(4096 bajtów). W każdym kroku zaznacza całość (Ctrl+A), kopiuje ją (Ctrl+C),
przechodzi na koniec (Ctrl+End) i wkleja kopię (Ctrl+V). Dla 32 cyfr UUID
siedem takich kroków daje 128 wierszy `desktop-<UUID>` (5248 bajtów).
Test dopisuje na końcu jeden wiersz `replace-<UUID>` i zapisuje dokument
przez Ctrl+S. SzpontEdit zastępuje istniejący plik przez `rename`. Test
porównuje całą treść i rozmiar z modelem `DesktopState` oraz ponownie
sprawdza właściciela, grupę i tryb.

W tej samej sesji powłoka tworzy `/home/szpont/conflict.txt` z wierszem
`base-<UUID>`. Test otwiera go przez Ctrl+O i czeka na `Document opened`
z SzpontEdit. Dopisuje w buforze `edit-<UUID>`, a przez powłokę zastępuje
plik wierszem `external-<UUID>`. Po Ctrl+S wymaga w ciągu 10 s nowego komunikatu
`[SzpontEdit] Save rejected: file changed on disk` na konsoli szeregowej.
Zmianę sprzed Ctrl+S wykrywa `before != saved_` w `save_to`; kontrola
`latest != before` w `store_file` jest sprawdzana osobno.

Po odmowie powłoka przywraca `base-<UUID>` i tworzy obok `conflict.txt.new`
z tymi samymi bajtami, UID:GID `1000:1000` i trybem `0600`. Oba pliki istnieją
jednocześnie, więc mają różne inode. `/usr/bin/rename` zastępuje otwarty plik.
Test sprawdza treść i metadane przed podmianą, po niej i po Ctrl+S. W ciągu
10 s wymaga komunikatu `[SzpontEdit] Save rejected: file replaced on disk`.

Test wybiera przez
„Zapisz jako” istniejący plik kontrolny `desktop-<UUID>-delete.txt` z tekstem
`pending`. Po `Awaiting replacement confirmation` powłoka zmienia jego zawartość
na `desktop-<UUID>`. Test potwierdza zastąpienie (Tab, Enter), wymaga komunikatu
`Save rejected: destination changed` i ponownie sprawdza treść pliku kontrolnego.

Niezależnie test tworzy `/home/szpont/protected.txt` z wierszem `protected-<UUID>`,
ustawia UID:GID `1000:1000` i tryb `0644`, po czym sprawdza treść i metadane.
Podczas kolejnego potwierdzenia „Zapisz jako” powłoka wykonuje wyłącznie
`chmod 0600`. Przed potwierdzeniem, po odmowie, po restarcie i podczas kontroli
offline Ext2 test wymaga niezmienionej treści, rozmiaru, typu i właściciela
oraz trybu `0600`. W ciągu 10 s od potwierdzenia musi pojawić się nowy komunikat
`[SzpontEdit] Save rejected: destination permissions changed`.
Test ponownie wybiera `protected.txt` i podczas potwierdzania podmienia go
przez `rename` na inny inode o identycznych bajtach i trybie `0600`. Po Tab
i Enter oczekuje `[SzpontEdit] Save rejected: destination replaced` i sprawdza
zachowanie pliku zewnętrznego.

SzpontEdit otwiera cel z `O_NOFOLLOW`, pobiera typ, rozmiar, tryb, UID, GID, liczbę dowiązań i parę
`(st_dev, st_ino)` przez
`fstat` na deskryptorze używanym do odczytu i pilnuje limitu także podczas
czytania. Ctrl+S porównuje właściciela i grupę ze stanem z otwarcia lub ostatniego
zastąpienia pliku. Edytor zapisuje bufor do prywatnego pliku `mkstemp` (`0600`), a następnie
ponownie odczytuje cel i porównuje tożsamość, treść, UID, GID oraz pełny tryb uprawnień (`07777`) ze stanem
sprzed potwierdzenia. Przy konflikcie zamyka i usuwa plik tymczasowy, zachowując
bufor. Przed `fchmod` i po `fsync` sprawdza przez `fstat`, czy plik tymczasowy
ma ten sam UID i GID co istniejący cel. Niezgodność powoduje osobny komunikat
o konflikcie własności i odmowę `rename`. Dla nowego celu nie ma tego ograniczenia.
Po udanej walidacji istniejącego celu edytor kopiuje tylko bity `0777` przez `fchmod`,
wykonuje `fsync` i pobiera tożsamość pliku tymczasowego przez `fstat` przed
zamknięciem deskryptora. Jeśli bity `07777` pliku tymczasowego różnią się od
żądanych `0777` istniejącego celu, edytor odmawia `rename` i zaleca ponowienie
zapisu. Po udanym zapisie używa nowej tożsamości przy kolejnym Ctrl+S,
ponieważ własny `rename` też zmienia inode. Porównanie nie jest atomowe
z `rename`: nie wyklucza późniejszej zmiany ani ponownego użycia tego samego
numeru inode.

Test sprawdza zewnętrzny wiersz `base-<UUID>` i rozmiar przed Ctrl+S, po odmowie oraz po
zapisaniu obu wierszy bufora przez Ctrl+Shift+S do `/home/szpont/recovered.txt`.
Oba pliki muszą zachować niezależne treści po restarcie i w kontroli offline
Ext2. Testy hostowe obejmują nadpisanie mimo odmowy, brak sygnału odmowy
i błędne dane każdego z plików po restarcie.

Następnie edytor otwiera osobny `removed.txt` z wierszem `source-<UUID>`
i dopisuje `unsaved-<UUID>` w buforze. Powłoka usuwa plik. Ctrl+S musi
zgłosić `Save rejected: file deleted on disk` i wskazać „Save as”. Test
potwierdza ENOENT przed Ctrl+S, po odmowie, po odzyskaniu obu wierszy
do `rescued.txt` przez Ctrl+Shift+S oraz po restarcie. Inny błąd odczytu
nie potwierdza usunięcia. Po restarcie i offline test wymaga braku oryginału
oraz dokładnej treści kopii, UID i GID 1000 i trybu 0600.

W kolejnym scenariuszu SzpontEdit otwiera `linked.txt` (`local-<UUID>`)
i dopisuje `pending-<UUID>` w buforze. Powłoka zastępuje plik dowiązaniem
symbolicznym do `/home/szpont/target.txt` z niezależnym wierszem `control-<UUID>`.
Ctrl+S musi zgłosić `Save rejected: file unavailable on disk`. Przed zapisem,
po odmowie, po odzyskaniu obu wierszy przez „Save as” do `salvaged.txt`
i po restarcie test sprawdza samo dowiązanie (`readlink`) i osobno plik
docelowy. Po wyłączeniu ograniczony odczyt `debugfs stat` sprawdza typ
`symlink`, długość i dokładny cel krótkiego dowiązania (`Fast link dest`).
Cel i odzyskana kopia muszą pozostać zwykłymi plikami o oczekiwanej treści,
UID i GID 1000 oraz trybie 0600.

Następnie test otwiera `/home/szpont/locked/source.txt` (0600, UID i GID 1000)
z wierszem `original-<UUID>`, dopisuje `draft-<UUID>` i ustawia tryb katalogu
`locked` na 0555. Ctrl+S musi zgłosić `Save rejected: temporary file permission denied`,
a nie konflikt treści. Test sprawdza oryginał przed i po odzyskaniu obu wierszy
przez Ctrl+Shift+S do `/home/szpont/draft.txt`, bez ponownego wpisywania tekstu.

Następnie edytor otwiera `/home/szpont/group.txt` i dopisuje `private-<UUID>`
do bufora. Konsola roota przez `chown 1000:0` zmienia tylko GID, bez podmiany
inode. UID 1000 i tryb 0600 nadal pozwalają edytorowi odczytać plik. Po Ctrl+S
test wymaga `[SzpontEdit] Save rejected: file ownership changed on disk`.
Oryginał musi zachować wiersz `group-<UUID>` i GID 0, a kopia zapisana przez
Ctrl+Shift+S do `/home/szpont/private.txt` oba wiersze, UID i GID 1000 oraz
tryb 0600. Test sprawdza oba pliki także po zimnym restarcie i offline.

Po dopisaniu `extra-<UUID>` w buforze `/home/szpont/shared.txt`
konsola tworzy dowiązanie twarde `alias.txt` w tym samym katalogu. Przed Ctrl+S
test odczytuje przez `/bin/ls --inode-stat` wspólny numer inode i wymaga dwóch
dowiązań. Po `[SzpontEdit] Save rejected: file has multiple hard links` obie
nazwy muszą nadal wskazywać ten sam inode z wierszem `shared-<UUID>`.
Ctrl+Shift+S zapisuje oba wiersze do `separate.txt` na osobnym inode z jednym
dowiązaniem. Po obu wyłączeniach `debugfs stat` porównuje numery inode i pola
`Links:` z wartościami z sesji, więc nawet podmiana na identyczną kopię przerywa test.

Na koniec konsola zapisuje `sticky-<UUID>` do `/home/szpont/sticky.txt`, ustawia
UID i GID 1000, a dopiero potem tryb `01600` (bit `sticky`). Przed Ctrl+O test
sprawdza rzeczywisty tryb przez `/bin/ls --numeric-stat` i zapamiętuje numer inode.
Po dopisaniu `added-<UUID>` Ctrl+S musi wywołać komunikat
`[SzpontEdit] Save rejected: file has special permission bits`. Po odmowie i po
odzyskaniu edycji przez Ctrl+Shift+S oryginał musi zachować treść, inode i tryb.
`plain.txt` ma zawierać oba wiersze na osobnym inode z trybem `0600`, bez bitów
specjalnych. Test ponownie sprawdza oba pliki po zimnym restarcie i offline po
każdym wyłączeniu.

Po restarcie i zalogowaniu test porównuje metadane ze stanem po zastąpieniu
oraz sprawdza wszystkie wiersze i liczbę bajtów (`cat`, `wc -c`) bez ponawiania.
Dopiero wtedy uruchamia SzpontEdit i po potwierdzeniu gotowości wybiera plik
przez Ctrl+O. Przy każdym otwarciu test czeka do 10 s na `[SzpontEdit] Document opened`
od znacznika tuż przed zatwierdzeniem ścieżki. Brak potwierdzenia zatrzymuje
edycję z błędem `SzpontEdit document open timeout` i ścieżką dokumentu.
Po potwierdzeniu otwarcia test przechodzi na koniec
(Ctrl+End), dopisuje `reboot-<UUID>` i zapisuje plik (Ctrl+S).
Przed skróceniem sprawdza cały wieloblokowy dokument (ponad 4096 bajtów),
w tym kolejność znaczników `replace-<UUID>` i `reboot-<UUID>`, oraz metadane.
W tym samym oknie zaznacza całość (Ctrl+A), wpisuje `short-<UUID>` z nowym
UUID, naciska Enter i zapisuje przez Ctrl+S. Teraz oczekuje tylko tego wiersza
z końcowym LF (39 bajtów). Przez `/bin/ls --numeric-stat` ponownie sprawdza
rozmiar, typ, UID, GID i tryb pliku.

Po każdym udanym zapisie edytora test od razu sprawdza przez konsolę szeregową treść i kolejność
wierszy (`cat`), a po ich dopasowaniu dokładną liczbę bajtów (`wc -c`). Pierwszy
zgodny odczyt kończy oczekiwanie. Jeśli pliku jeszcze nie ma, widać poprzednią
wersję lub rozmiar się nie zgadza, test ponawia odczyt co 200 ms. Oba polecenia
i wszystkie próby dzielą limit 10 s na zapis, mierzony zegarem monotonicznym.
Po jego wyczerpaniu błąd wskazuje fazę (`first` lub `reboot`), ścieżkę dokumentu,
limit, podgląd oczekiwanej treści, rozmiar oraz ścieżkę logu. Błąd komunikacji, zakończenie
QEMU lub krytyczny błąd sesji przerywa test bez ponawiania.
Drugą sesję dokumentują `reboot-szpontedit.ppm` i `uefi-4cpu-reboot.log`.

W pierwszej sesji test tworzy też `/home/szpont/desktop-<UUID>-delete.txt`,
sprawdza znacznik i liczbę bajtów, wykonuje `/bin/sync` i usuwa plik przez
`/bin/rm`. Po restarcie, przed otwarciem zachowanego dokumentu, wymaga od
`/bin/ls --numeric-stat` statusu 1 i komunikatu `No such file or directory`
dla pliku kontrolnego. Inny błąd odczytu nie potwierdza usunięcia.

W trzeciej sesji test bez uruchamiania edytora sprawdza skrócony dokument,
pliki kontrolne z pierwszej sesji, ich metadane, dowiązania i brak usuniętych wpisów.
Po każdym z trzech zamknięć QEMU, przed odpowiednim `PASS`, tylko scenariusz
z SzpontEdit ponownie odczytuje GPT dysku instalacji i kopiuje aktualną partycję
root do tymczasowego obrazu sparse. Na tej kopii `check_ext2()` sprawdza stan
superbloku, a następnie uruchamia `e2fsck -fn` z limitem 120 sekund. Nieczysty
superblok, niezerowy kod wyjścia lub przekroczenie limitu przerywają test
z komunikatem `UEFI desktop offline`. Dopiero po udanej kontroli `debugfs`
odczytuje `/home/szpont/desktop-check.txt` z tej samej kopii, bez montowania
Ext2 na hoście. Test wymaga zwykłego pliku
`0600` o UID i GID 1000 oraz zgodności każdego bajtu po pierwszym wyłączeniu
z dokumentem wieloblokowym, a po drugim i trzecim z krótkim wierszem
`short-<UUID>` zakończonym LF, bez pozostałości poprzedniej treści.
Testy hostowe symulują ucięcie pliku do 4096 bajtów i zmianę jednego bajtu
w drugim bloku bez zmiany rozmiaru, a po skróceniu także zachowany fragment
starej treści, nieaktualny rozmiar inode i zmianę uprawnień. Przed `debugfs cat` test wymaga,
aby rozmiar pliku z `debugfs stat` był poprawną liczbą dziesiętną równą liczbie
oczekiwanych bajtów. Ze standardowego wyjścia `cat` odczytuje najwyżej tyle
bajtów plus jeden, aby wykryć nadmiar danych mimo poprawnych metadanych.
Po wykryciu nadmiaru lub przekroczeniu limitu 30 s test kończy proces `debugfs`.
Po błędzie usuwa kopię roboczą i podaje ścieżkę dokumentu oraz przyczynę.

Odczyt i-węzła przez `debugfs stat` ma wspólny limit 15 s na oba strumienie
i zakończenie procesu. Limit `stdout` wynosi 4 MiB, aby pomieścić również listę
bloków dużego pliku. Na `stderr` (do 4 KiB) test dopuszcza tylko wiersz wersji
`debugfs`. Każda inna diagnostyka oznacza FAIL przed `cat`, nawet przy kodzie
wyjścia 0 i pozornie poprawnych metadanych. Test wymaga numeru i-węzła, typu,
trybu ósemkowego, UID, GID i rozmiaru z wiersza właściciela (nie z `Fragment`).
Po przekroczeniu limitu kończy proces i odbiera jego status. Komunikat błędu
`stat` zawiera ścieżkę i ma najwyżej 512 znaków.

Na tej samej kopii `debugfs` wykonuje `ls -p /home/szpont`. Test wymaga wpisów
`.`, `..` i `desktop-check.txt` oraz braku usuniętego pliku. W tym samym
odczycie oraz w `ls -p /home/szpont/locked` po obu sesjach SzpontEdit sprawdza, czy nie
pozostał nieoczekiwany wpis o pełnej nazwie pasującej do wzorca
`\.szpontedit-[a-zA-Z0-9_-]{6}` (szablon edytora i alfabet `mkstemp`).
Wśród nazw pasujących do wzorca wymagany jest wyłącznie wpis `.szpontedit-Az_9-0`.
Po restarcie i w kontroli offline po drugim wyłączeniu treść i rozmiar tego
pliku muszą być identyczne jak przed pierwszym zapisem. Regresje hostowe
obejmują brak wpisu, nadpisanie bez zmiany długości, skrócenie oraz dodatkowy
plik tymczasowy. Podobne nazwy z krótszym lub dłuższym sufiksem nie
wywołują błędu. Test zgłasza katalog i pierwszą nieoczekiwaną nazwę.
Wariant bez edytora pomija tę kontrolę.

Test odrzuca błędne
wiersze, w tym ostatni wiersz bez LF, i diagnostykę błędów nawet przy zerowym
kodzie wyjścia `debugfs`. Czyta listing do końca, składając wiersze z kolejnych
porcji danych. Pamięta tylko bieżący wiersz i nazwy objęte kontrolą. Limit
wiersza wynosi 1024 bajty bez LF, a całego `stdout` listingu — 16 MiB.
Zarówno dla `ls -p`, jak i `cat` test równocześnie odczytuje `stderr` (do 4 KiB)
i stosuje jeden limit 30 s na odczyt obu strumieni oraz zakończenie polecenia.
Po przekroczeniu limitu kończy proces, odbiera jego status i podaje przyczynę
ze ścieżką katalogu lub pliku. Test usuwa kopię partycji również po błędzie.

Log instalacji to `build/partitions-installer-desktop.log`. Logi trzech rozruchów,
konfiguracje QEMU i zrzuty PPM pozostają w wypisanym katalogu `build/desktop-uefi-*`.
Po przekroczeniu limitu oczekiwania na komunikat konsoli test podaje wzorzec,
limit i ścieżkę logu. Jeśli QMP odpowiada, zapisuje też ekran błędu.

`make check-installer-desktop-boot` (`--desktop-boot`) wykonuje tę samą instalację
z ISO i inspekcję przed rozruchem, ale sprawdza trwałość bez edytora.
Trzy rozruchy OVMF używają jednego dysku AHCI, bez ISO i osobnego obrazu `/home`,
z 2 GiB RAM i VirtIO VGA. Test wymaga właściwego PARTUUID, PID 1 z `/dev/sda2`,
Ext2 zamontowanego jako `/` w trybie `rw` i gotowości `szpontlogin` niezależnie
od kolejności komunikatów GUI i powłoki. Rescue, przedwczesne zakończenie X11
lub przekroczenie limitu oczekiwania (180 s na powłokę i 180 s na GUI) to błąd.
W pierwszym rozruchu test zapisuje losowy znacznik w `/home/szpont`, wykonuje
`sync` i `poweroff`. W drugim i trzecim porównuje treść i liczbę bajtów pliku, w tym
końcowy znak nowej linii. W `build/desktop-uefi-*` pozostają osobne pary
`.log` i `.json` dla `first`, `reboot` i `third` z konsolą szeregową i konfiguracją QEMU.
Przed pierwszym rozruchem test zapisuje rozmiar obrazu i SHA-256 obu zakresów
poza geometrią partycji root; po każdym wyłączeniu sprawdza je ponownie, zatem
zapis GPT, ESP, wolnego miejsca lub końca obrazu jest wykrywany niezależnie
dla każdej z trzech faz, a zmiany wewnątrz root pozostają dozwolone. Przy GUI
z sąsiednim dyskiem pierwszy rozruch dodatkowo kontroluje jego cały obraz;
diagnostyka podaje fazę, urządzenie, zakres bajtów i log sesji.

## Profile narzędzi hosta

`make check-installer-docs` sprawdza lokalne odnośniki i porównuje przykłady poleceń
z pomocą hostowej kompilacji `szpontinstall` oraz celami Makefile. Wystarczą Python 3
i kompilator C na hoście, bez QEMU, OVMF i obrazu ISO.

W README i przewodniku instalacji test wymaga bloku `sh` z uruchomieniem GUI
na pierwszym planie i natychmiastowym odczytem `$?` w tej samej linii.
W tej sekcji sprawdza też wzmianki o root i Esc, znaczenie kodów 0 i 1 po
słowach kluczowych, komunikaty `Installation verified` i `Worker lost`, dopisywanie
do dziennika, jego ścieżkę
z `INSTALL_GUI_LOG` w `install_gui_controller.h` oraz przykład inspekcji dysku.
Na kopiach tekstu w pamięci sprawdza odrzucenie błędnej nazwy programu,
starej ścieżki dziennika, braku przykładu, dodatkowego polecenia przed odczytem
statusu i błędnego kodu sukcesu. Test nie wykonuje poleceń z dokumentacji.

Na Linuksie uruchom `bash scripts/setup_linux.sh` (instalacja pakietów używa `sudo`).
Samą kontrolę i tworzenie obrazu wykonuj jako zwykły użytkownik, bez montowania partycji.
Oprócz narzędzi do budowy systemu potrzebne są Python 3.9+ oraz zależności wybranego profilu:

| Profil | Narzędzia hosta |
|---|---|
| `image` | `readelf` (binutils), `sgdisk` (gdisk/gptfdisk), `mkfs.fat` i `fsck.fat` (dosfstools), `mcopy` (mtools), `mke2fs` i `e2fsck` (e2fsprogs). Generator nie wymaga QEMU ani OVMF. |
| `ext2` | `mke2fs`, `debugfs` i `e2fsck` (e2fsprogs) dla `python3 scripts/test_installer_verify.py`. |
| `m3-host` | `ext2`, GNU `cp` i `dd` oraz kompilator C (`CC`, domyślnie `cc`) dla `make check-installer-m3-host` lub `python3 scripts/test_installer_m3.py`. |
| `partitions-host` | `m3-host` oraz `sfdisk` (util-linux, pakiet `fdisk` na Debianie/Ubuntu), `fsck.fat` (dosfstools), `mdir` i `mcopy` (mtools). Kompilator musi obsługiwać C17 i pthreads. |
| `partitions` | Wszystko z `partitions-host` oraz `dumpe2fs`, Git i `qemu-system-x86_64`. |
| `uefi` | Wszystko z `image` oraz GNU `cp` i `dd`, `mtype` (mtools), `debugfs` i `dumpe2fs` (e2fsprogs), Git, `qemu-system-x86_64` (qemu-system-x86) i OVMF (ovmf/edk2-ovmf). |
| `all` | Suma `uefi` i `partitions`, domyślny profil kontroli. |

```sh
export PATH="$PATH:/usr/sbin:/sbin"
make check-uefi-tools                         # wszystkie profile, bez budowy i startu VM
make check-uefi-tools UEFI_TOOLS_PROFILE=image # tylko generator
make check-uefi-tools UEFI_TOOLS_PROFILE=m3-host # bez QEMU i OVMF
```

`make check-partitions-host` sprawdza zależności przed pierwszym testem. Dla narzędzi
e2fsprogs, `sgdisk`, `sfdisk`, `mkfs.fat` i `fsck.fat`
testy najpierw przeszukują `PATH`, a następnie standardowe katalogi systemowe.
Komunikat `outside PATH` podaje używany katalog i polecenie `export` dla powłoki.
Jeśli programu nie znaleziono, `not found` wskazuje pakiet do zainstalowania.

Kontrola sprawdza dostępność plików i programów. Wymagana jest wersja `mke2fs -d`
czytająca archiwa tar przez libarchive, a do testów
partycji `sfdisk` z `--sector-size`. Starsze wydania dystrybucji mogą wymagać aktualizacji.

## Ręczny rozruch obrazu hosta w QEMU z OVMF

Jeżeli obraz już istnieje, pomiń `make system-image-cli`. Generator nie nadpisuje plików.

```sh
disk="$HOME/szpontos-cli.img"
make system-image-cli SYSTEM_IMAGE="$disk"
make check-uefi-tools UEFI_TOOLS_PROFILE=uefi
```

Przepisz do powłoki obie linie `OVMF_CODE=…` i `OVMF_VARS=…` wypisane przez kontrolę
(ścieżki ze spacjami ujmij w cudzysłowy). Jeśli QEMU nie dostarcza odpowiedniego
deskryptora, wyeksportuj obie zmienne przed kontrolą, wskazując pasujące pliki raw
x86_64 bez Secure Boot. Do zapisu użyj prywatnej kopii szablonu NVRAM:

```sh
vars="$disk.vars.fd"
cp -n "$OVMF_VARS" "$vars" # zachowaj tę kopię na kolejne uruchomienia
qemu-system-x86_64 -M q35 -cpu max -m 512M -smp 1 -display none -serial stdio -monitor none -nic none \
  -drive "if=pflash,format=raw,readonly=on,file=$OVMF_CODE" \
  -drive "if=pflash,format=raw,file=$vars" \
  -drive "if=none,id=system,format=raw,file=$disk" \
  -device ide-hd,drive=system,bus=ide.0,bootindex=0
```

W konsoli COM1 poleceniem `mount` potwierdź `/dev/sda2` jako `/` na Ext2 (`rw`).
Zakończ przez `poweroff`, aby zapisać dane. `make check-uefi` na osobnym obrazie
sprawdza rozruch AHCI na 1 i 4 CPU, trwałość danych i tryb ratunkowy z ESP po błędach I/O.
Po każdej z dwóch sesji, również nieudanej, host porównuje rozmiar obrazu i sumy
SHA-256 obszarów poza root i `/home` (GPT, ESP, luki i końcówka obrazu).
Przy drugim starcie sprawdza też cały dysk kontrolny 8 MiB (`/dev/sda`),
a w gościu weryfikuje trwałość `/home` i wykonuje `blockcheck freeze`.

`make check-uefi` sprawdza brak partycji, odmowę montowania nieczystego Ext2 do zapisu
(`Read-only file system`) i błąd flush (`Input/output error`). W każdym przypadku
powłoka rescue działa z `/` na ramfs bez montowań Ext2. Dla brakującej i nieczystej
partycji test porównuje też sumy SHA-256 całego obrazu przed rozruchem i po nim.

Przy błędzie flush podczas montowania host dopuszcza zmiany tylko w root, więc
chroni też niezamontowane `/home`. Przy anulowaniu i ponowieniu `poweroff` zapis
jest dozwolony w root i `/home`. W obu przypadkach przed startem QEMU host mierzy
rozmiar kopii sparse i oblicza SHA-256 pozostałych obszarów (obie kopie GPT, ESP,
luki wyrównania i końcówka obrazu). Sektor używany przez QMP do wyłączenia awarii
musi być zerowy przed startem i nadal podlega porównaniu po zamknięciu gościa.
Jeśli start, praca lub zamknięcie gościa kończy się wyjątkiem, host również
sprawdza obraz i dołącza wykryte różnice do pierwotnego błędu.

### Odzyskiwanie po anulowaniu shutdown

`make check-uefi-shutdown-recovery` buduje profil CLI i uruchamia tylko dwie
próby odzyskiwania w QEMU/OVMF (po dwa starty z dysku). Dla gotowego profilu
użyj `python3 scripts/test_uefi.py --shutdown-recovery build/cli`. Bez selektora
`make check-uefi` nadal wykonuje pełną kwalifikację, w tym obie próby.

`RUN shutdown` oznacza błąd flush root, a `RUN home-shutdown` błąd odmontowania
`/home`. Pierwszy log każdej próby to `build/cli/uefi-4cpu-<wariant>-error.log`;
`error` oznacza wstrzyknięcie awarii. Kolejne `PASS` potwierdzają anulowanie
i stan `rw`, odczyt `after-cancel.txt` przed ponowieniem oraz czyste wyłączenie.
`retry disk checks` potwierdza kontrolę obrazu przed `RUN …: reboot`. Dopiero
`PASS …: disk reboot and persistent write after shutdown retry` dla **obu** prób
potwierdza trwałość po restarcie. Logi drugiego startu z tabeli są w `build/cli/`.

Test `poweroff` działa na dwóch niezależnych kopiach. Na pierwszej odmontowuje
`/home` przed włączeniem błędów flush, aby sprawdzić błąd przy przełączaniu root
na `ro`. Na drugiej pozostawia `/home` zamontowane i zapisuje plik na `/dev/sda3`.
PID 1 musi zgłosić `Input/output error` przy odmontowaniu i anulować wyłączenie
bez `Power down machine`. Po powrocie powłoki `/dev/sda2` na `/` i `/dev/sda3`
na `/home` muszą nadal działać w trybie `rw`, a plik zachować treść. Po wyłączeniu
awarii ponowny `poweroff` musi odmontować `/home` i przełączyć root na `ro`.
Host sprawdza znacznik czystego Ext2 i `e2fsck -fn` na obu partycjach oraz
porównuje bajty pliku odczytane przez `debugfs` z właściwej partycji.

Po udanym ponowieniu `poweroff` w każdej próbie host uruchamia tę samą
kopię z tym samym plikiem zmiennych UEFI, bez ISO, `blkdebug` i naprawy Ext2.
Błąd którejkolwiek kontroli po pierwszej
sesji blokuje rozruch. Obie sesje korzystają z jednej migawki chronionych zakresów.
W drugim starcie `/bin/init` z `/dev/sda2` musi
działać jako PID 1 bez rescue, a root i `/home` z `/dev/sda3` muszą być `rw`.
Gość tak samo jak w próbie CLI sprawdza przez `/bin/ls --numeric-stat` i `cat`
zwykły plik (`flush-retry` z jednym LF, 12 bajtów). Po usunięciu błędu flush,
ale przed ponowieniem `poweroff`, zapisuje na tej samej partycji niezależny
`after-cancel.txt` (`after-cancel` z jednym LF), po czym sprawdza oba pliki.
W drugim rozruchu ponownie sprawdza oba znaczniki z poprzedniej sesji, zapisuje
`reboot-write` z LF na drugiej partycji i wykonuje czysty `poweroff`.

| Próba | Pliki sprzed ponowienia `poweroff` | Zapis po restarcie | Log drugiego startu |
|---|---|---|---|
| Flush root | `/etc/flush-retry.txt`, `/etc/after-cancel.txt` | `/home/szpont/reboot-write.txt` | `uefi-4cpu-shutdown-reboot.log` |
| Odmontowanie `/home` | `/home/szpont/flush-retry.txt`, `/home/szpont/after-cancel.txt` | `/etc/reboot-write.txt` | `uefi-4cpu-home-shutdown-reboot.log` |

Host ponownie sprawdza oba woluminy Ext2 oraz dokładne bajty wszystkich trzech
plików przez `debugfs`. Kontrola po pierwszym wyłączeniu obejmuje oba znaczniki
zapisane przed ponowieniem shutdown, a po drugim także `reboot-write.txt`.
Diagnostyka błędu wskazuje log odpowiedniej sesji.

Po komunikacie `SzpontOS UEFI rescue:` przyczyny przejścia do powłoki ratunkowej
szukaj we wcześniejszym komunikacie `[BOOT]` procesu PID 1. W rescue sprawdź
parametry rozruchu (`cat /proc/cmdline`), urządzenia (`ls /dev`) i bieżące
montowania (`mount` bez argumentów). Ratunkowy `/etc/rc` tylko wyświetla
instrukcje. Nie montuje partycji, nie naprawia ich ani nie zapisuje danych na dysku.

Do dalszej diagnostyki uruchom komputer z **oryginalnego ISO**. Dopiero tam
wykonaj `szpontinstall --list`, a następnie `szpontinstall --inspect --disk /dev/sdX`,
zastępując `/dev/sdX` nazwą właściwego dysku z listy. W rescue nie ma instalatora.
Testy UEFI obu obrazów sprawdzają kolejność komunikatów i treść instrukcji.
`scripts/test_installer_payload.py` porównuje oba archiwa bajt po bajcie oraz
sprawdza treść i uprawnienia `/etc/rc` (`root:root`, `0755`) i dostępność narzędzi.

Przed przeniesieniem montowań i `pivot_root` PID 1 wymaga rzeczywistego katalogu `/bin`
i zwykłego, niepustego, wykonywalnego pliku `/bin/init`. Oba muszą należeć do `root:root`
i nie mogą pozwalać na zapis grupie ani pozostałym użytkownikom. Dowiązanie lub błędne
metadane katalogu skutkują komunikatem `[BOOT] invalid metadata /bin; using rescue`,
a błąd metadanych lub pusty plik — `[BOOT] invalid metadata or content /bin/init; using rescue`.
Brak, błędne metadane/zawartość i błąd odczytu są raportowane osobno wraz ze ścieżką.
Niepoprawny ELF ujawniony przez `execve` daje kategorię `invalid content` dla `/bin/init`.
Dotyczy to `/etc`, znacznika instalacji, `fstab` i bibliotek startowych; brak znacznika daje
`[BOOT] missing /etc/szpontinstall.commit for PARTUUID=…; using rescue`, a wadliwy wpis
`fstab` — `[BOOT] invalid /etc/fstab for PARTUUID=…; using rescue`. Testy UEFI sprawdzają
reprezentatywne braki i błędne metadane/zawartość; odmowa montowania nieczystego Ext2
sprawdza osobno diagnostykę błędu I/O przed walidacją metadanych. Test wyklucza
`Starting /bin/init from`.
PID 1 odmontowuje odrzuconą partycję, a powłoka rescue działa
z `/` na ramfs, bez zamontowanego Ext2.

`make check-uefi` sprawdza m.in. granicę 16 i 17 dowiązań. Osobny przypadek `bad-library`
uszkadza nagłówek ELF niepustego pliku i sprawdza powrót do rescue po błędzie `execve`.

## Kwalifikacja M3

Potrzebujesz Pythona 3.11+, GNU `cp` i `dd` oraz profilu `all`.

```sh
make check-uefi-tools
make check-installer-m3
```

Cel z [Makefile](../Makefile) buduje `iso-cli` i `iso-cli-interruption`.
Dla już zbudowanych obrazów równoważne wywołanie skryptu to:

```sh
python3 scripts/test_installer_uefi.py build/cli/szpontos.iso --m3 build/cli-interruption/szpontos.iso
```

Przed startem maszyn [skrypt kwalifikacji](../scripts/test_installer_uefi.py) sprawdza
zależności, kopiowanie plików z obszarami niezapisanymi (sparse), odrębność ISO
i ich katalogów oraz obecność `initramfs.tar` i `szpontos-kernel` obok każdego ISO.
Następnie host oblicza SHA-256 tych sześciu plików oraz obu plików firmware
wybranych przez `uefi_tools.py`: `OVMF_CODE` i szablonu `OVMF_VARS`. Brak pliku lub błąd
odczytu kończy `preflight` wynikiem `BLOCKED` przed uruchomieniem gościa.

Etapy wykonują się w kolejności z tabeli. M3 używa jednej instalacji bazowej
i niezależnych kopii sparse do prób uszkodzeń. Dopiero `uefi` zapisuje dane
użytkownika na oryginale. Ostatnie trzy etapy z gościem mają osobne dyski. Tylko
`interruption` korzysta z ISO z `INSTALLER_INTERRUPTION=1`.

| Etapy w raporcie | Jak powtórzyć osobno | Profil |
|---|---|---|
| `workspace-create` | przed instalacją bazową CLI | host |
| `preflight-install` | `make check-installer-preflight` | `partitions` |
| `inspect`, `inspect-committed` | `make check-installer-uefi` (także rozruch) | `uefi` |
| `verify-content` | `make check-installer-verify-content` | `uefi` |
| `verify-esp` | `make check-installer-verify-esp` | `uefi` |
| `verify-all` | `make check-installer-verify-all` | `uefi` |
| `duplicate-root-inspection` | `make check-installer-duplicate-root-inspection` | `partitions` |
| `commit-rescue` | `make check-installer-commit-rescue` | `uefi` |
| `fstab-rescue` | `make check-installer-fstab-rescue` | `uefi` |
| `metadata-rescue` | `make check-installer-metadata-rescue` | `uefi` |
| `library-rescue` | `make check-installer-library-rescue` | `uefi` |
| `duplicate-root-rescue` | `make check-installer-duplicate-root-rescue` | `uefi` |
| `incomplete-inventory-rescue` | `make check-installer-incomplete-inventory-rescue` | `uefi` |
| `power-loss` | `make check-installer-power-loss` | `uefi` |
| `power-loss-fsync` | `make check-installer-power-loss-fsync` | `uefi` |
| `uefi` | `make check-installer-uefi` | `uefi` |
| `workspace-cleanup` | po ostatnim użyciu instalacji bazowej CLI | host |
| `incomplete-inventory-install` | `make check-installer-incomplete-inventory-install` | `partitions` |
| `failures` | `make check-installer-failures` | `partitions` |
| `interruption` | `make check-installer-interruption` | `uefi` |
| `input-integrity` | na końcu kwalifikacji CLI i desktopu | host |

Warianty `metadata-rescue`, `library-rescue`, `fstab-rescue` i `commit-rescue`
przed startem QEMU sprawdzają geometrię partycji root, a po inspekcji ISO
zapamiętują SHA-256 dysku poza zapisywalnym root. Bez dysku sąsiedniego cel
to `/dev/sda`; z sąsiadem `/dev/sdb`. Po zamknięciu gościa porównują rozmiar
obrazu oraz zakresy przed i za root, obejmujące GPT, ESP i końcową kopię GPT.
Zmiany w root podlegają dotychczasowym kontrolom Ext2, metadanych, bibliotek,
`fstab` i znacznika commit.

Jeśli `workspace-create` nie utworzy katalogu, kwalifikacja kończy się `FAIL`
przed instalacją i uruchomieniem QEMU. Po udanym `uefi` etap `workspace-cleanup`
usuwa katalog ze wspólnym obrazem `installed.img`. Błąd usuwania daje `FAIL`,
zachowuje wyniki wcześniejszych etapów i zatrzymuje kolejne scenariusze.
Jeśli wcześniej zawiódł test, skrypt próbuje usunąć katalog bez otwierania nowego
etapu. Wtórny błąd `workspace-cleanup` trafia osobno na stderr. Raport i komunikat
końcowy zachowują nazwę etapu, przyczynę i artefakty pierwotnej awarii.

Przed ogłoszeniem `PASS M3` etap `input-integrity` ponownie oblicza SHA-256
obu ISO, czterech wzorców i obu plików firmware. Zmiana zawartości (także bez zmiany rozmiaru),
usunięcie pliku lub błąd odczytu skutkuje `FAIL M3 input-integrity` ze ścieżką
pliku. Raport zachowuje początkowe sumy.

Poza M3 `make check-partitions-host` wykonuje kontrole bez QEMU, a `make check-installer-prepare`
sprawdza przygotowanie dysku z ISO w ramach testów partycji.

## Raport i artefakty

`RUN M3` rozpoczyna etap, a `DONE M3` podaje czas jego wykonania w sekundach. `PASS M3` potwierdza zaliczenie wszystkich etapów i podaje łączny czas kwalifikacji. `FAIL M3` podaje czas nieudanego etapu i czas od początku kwalifikacji. Sekcja `Logs` wymienia tylko logi konsoli `.log` i parametry QEMU `.json` utworzone lub nadpisane w tym etapie w `build/cli/*installer*` (dla przerwania: `build/cli-interruption/*installer*`) albo `none`, jeśli ich brak.

**Publikacja artefaktów QEMU.** `Guest` i `UefiGuest` publikują osobno metadane `.json` przed uruchomieniem QEMU i pełny log szeregowy `.log` po zakończeniu procesu. Każdy plik zapisują do prywatnego pliku tymczasowego w katalogu docelowym, zamykają go i atomowo zastępują nazwę docelową przez `os.replace()`. Błąd zapisu lub publikacji pozostawia poprzednią wersję danego pliku i powoduje usunięcie pliku tymczasowego.

Skrypt odrzuca dowiązania symboliczne i pliki specjalne (w tym FIFO) bez otwierania ich do zapisu. Pozostałe dowiązania twarde do zastępowanego pliku zachowują starą treść. Jeśli scenariusz już zgłosił wyjątek, błąd publikacji logu trafia na `stderr`, a pierwotny wyjątek pozostaje przyczyną niepowodzenia. W przeciwnym razie sam błąd publikacji przerywa test.

**Raport M3 (wersja 1).** `--m3` zapisuje `build/cli/m3-report.json`, a `--desktop` i `--desktop-boot` zapisują `build/m3-report.json`. `make check-installer-cli-from-desktop` zapisuje osobny `build/m3-report-cli-from-desktop.json`, zachowując wynik kwalifikacji desktopowej.

`--gui` zapisuje oba wyniki SzpontUI w `build/m3-report-gui.json`. Każdy profil ma własny katalog roboczy i jeden obraz docelowy używany we wszystkich trzech etapach:

| Cel instalacji | Instalacja i inspekcja hostowa | Weryfikacja z ISO | Dwa rozruchy i trwałość danych |
|---|---|---|---|
| CLI (`/dev/sda`) | `gui-cli-install` | `gui-cli-verify-all` | `gui-cli-boot` |
| Desktop (`/dev/sdb`) | `gui-desktop-install` | `gui-desktop-verify-all` | `gui-desktop-boot` |

Błąd weryfikacji zatrzymuje próbę przed rozruchem. Przy awarii desktopu wpisy CLI pozostają w raporcie, a `Logs` wskazuje tylko artefakty nieudanego etapu. Dla `gui-desktop-boot` obejmuje to również logi, konfiguracje JSON i zrzuty `.ppm` z `build/desktop-uefi-*`.

Przed sprawdzeniem miejsca publikacji skrypt zakłada wyłączną blokadę `flock` na katalogu ISO, a w `--m3` także na katalogu ISO przerwania. Blokuje rzeczywiste katalogi w kolejności par (urządzenie, numer i-węzła), pomijając powtórzenia. Blokady obowiązują do zakończenia publikacji wyniku i sprzątania, również przy błędzie lub przerwaniu.

Jeśli choć jeden katalog jest zajęty, druga kwalifikacja natychmiast kończy się niezerowym kodem i komunikatem `BLOCKED M3 preflight: qualification directory busy` ze ścieżką katalogu. Nie uruchamia QEMU ani nie zapisuje `RUNNING` czy `BLOCKED`; raporty i artefakty pozostają bez zmian. Dotyczy to także aliasów katalogów i scenariuszy z różnymi nazwami raportów. Równoległe kwalifikacje wymagają rozłącznych katalogów obu zestawów nośników.

Przed pierwszym zapisem raportu skrypt porównuje jego ścieżkę z ISO, jądrem i initramfs każdego nośnika (w `--m3` także nośnika przerwania) oraz z `OVMF_CODE` i źródłowym `OVMF_VARS`. Uwzględnia `..`, aliasy katalogów, dowiązania symboliczne, również do jeszcze nieistniejącego raportu, oraz tożsamość istniejących plików (urządzenie i numer i-węzła).

Kolizja, błąd ustalania tożsamości lub obiekt inny niż zwykły plik pod nazwą raportu (w tym dowiązanie symboliczne) kończy próbę komunikatem `BLOCKED M3 preflight` bez zapisu raportu, tworzenia pliku tymczasowego lub katalogu roboczego i bez uruchamiania QEMU. Poprzedni raport może więc dotyczyć wcześniejszego wywołania.

Po wykryciu firmware i kontroli kolizji skrypt atomowo zastępuje poprzedni raport. Zwykły brak narzędzia lub pliku wejściowego nadal skutkuje publikacją `BLOCKED`. Skrypt zapisuje JSON w pliku tymczasowym obok głównego ISO i publikuje go przez `os.replace()` na początku i końcu każdego etapu. Raport pozostaje po usunięciu obrazów roboczych i nie trafia do `Logs`.

Przerwanie (`Ctrl+C`) przed zakończeniem kontroli kolizji ścieżek OVMF nie powoduje zapisu raportu. Po zatwierdzeniu ścieżki przerwanie w `preflight` daje `BLOCKED`, `current_stage: preflight` i `error: KeyboardInterrupt`. Raport zachowuje obliczone odciski SHA-256; pozostałe mają wartość `null`.

Przerwanie aktywnego etapu, także podczas końcowego zbierania artefaktów, daje `FAIL` z nazwą etapu, czasem wykonania i przyczyną `KeyboardInterrupt`. Lista artefaktów może być pusta. Kolejne etapy nie startują. Skrypt sprząta katalogi robocze i zwalnia blokady przed zakończeniem kwalifikacji.

Scenariusze z pełnego ISO używają profilu narzędzi `uefi` (`--m3`: `all`). Przed uruchomieniem gościa host sprawdza dostępność ISO, jądra i initramfs oraz oblicza ich SHA-256. Brak zależności lub pliku daje `BLOCKED M3 preflight` z przyczyną. Etap `desktop-uefi` lub `desktop-boot` uwzględnia w `Logs` także nowe lub zmienione logi, konfiguracje JSON i zrzuty `.ppm` z `build/desktop-uefi-*`.

Etap `cli-from-desktop` obejmuje instalację CLI, kontrolę izolacji profilu, weryfikację instalacji i dwa rozruchy z dysku ze sprawdzeniem trwałości danych. Błąd którejkolwiek kontroli daje `FAIL` z artefaktami etapu. We wszystkich scenariuszach z pełnego ISO warunkiem `PASS` jest następnie przejście `input-integrity`, które ponownie sprawdza ISO, jądro, initramfs i oba pliki firmware. W `--gui` oba profile korzystają z sum obliczonych przed instalacją CLI i jednej kontroli po rozruchach desktopu. Zmiana sumy lub błąd odczytu daje `FAIL`, a raport zachowuje początkowe sumy.

- `version`: `1`; `revision`: Git HEAD lub `null`, gdy niedostępny.
- `firmware` zawiera wpisy `OVMF_CODE` i `OVMF_VARS` z rzeczywistą ścieżką `path` i początkową sumą `sha256` (64 cyfry szesnastkowe, przed obliczeniem `null`). Jeśli nie udało się ustalić pary, sekcja jest pusta. `OVMF_VARS` oznacza niezmienny szablon. QEMU zapisuje zmienne w prywatnych kopiach, których `input-integrity` nie porównuje.
- `isos` opisuje obrazy ISO, a `references` zawiera wpisy `kernel` (`szpontos-kernel`) i `initramfs` (`initramfs.tar`) dla każdego profilu. Klucze obu sekcji to `cli` i `interruption` dla `--m3` lub `desktop` dla pełnego ISO (także przy `--cli-from-desktop`). Każdy plik ma pola `path` i `sha256` (początkowa suma lub `null` przed jej obliczeniem).
- `started_at` to czas startu w sekundach Unix, `duration_s` to czas od startu do ostatniej aktualizacji mierzony zegarem monotonicznym. `status` przyjmuje `RUNNING`, `PASS`, `FAIL` lub `BLOCKED` (blokada w `preflight`). `current_stage` wskazuje etap aktywny lub zakończony błędem, `error` podaje przyczynę; brak wartości oznacza `null`.
- `stages` zawiera rozpoczęte etapy w kolejności wykonania, każdy z polami `name`, `status`, `duration_s`, `artifacts` (lista ścieżek z `Logs`), `image_reads` i `error`. Po nagłym zatrzymaniu procesu ostatni wpis `RUNNING` z `duration_s: null` wskazuje niedokończony etap. Wyniki wcześniejszych etapów pozostają w raporcie.

**Koszt odczytów SHA-256.** Główne pole `image_reads` sumuje liczniki z `preflight_reads`
i wszystkich `stages[].image_reads`, w tym `input-integrity`. `bytes` oznacza liczbę
faktycznie zwróconych bajtów logicznych (także zer z dziur w plikach rzadkich),
`operations` liczy wywołania `read()` łącznie z EOF, błędem i przerwaniem, a `duration_ns`
sumuje ich czas w nanosekundach według zegara monotonicznego. Pomiar nie obejmuje
otwierania pliku, `seek`, obliczeń SHA-256, innych kontroli zawartości ani I/O QEMU.

`preflight_reads` i `stages[].image_reads` zawierają też listę `ranges` w kolejności
prób obliczenia sumy. Każdy wpis ma te same trzy liczniki, `path`, opis `region`,
bajtowy zakres `[start, end)` (`end: null` oznacza odczyt do EOF) i `complete`.
Przykładowo dwa zakresy `before root` i `after root` pomijają zapisywalny root.
Powtórne kontrole liczą się osobno. `complete: false` zachowuje koszt nieukończonej
próby; przy błędzie otwarcia liczniki są zerowe. Ukończenie odczytu nie oznacza
zgodności sum. Etap bez odczytów ma zera i `ranges: []`. Dane odzwierciedlają
ostatnią atomowo opublikowaną migawkę, bez zapisu raportu po każdym bloku.

Narzędzia hosta mają domyślnie 15 s na wywołanie (m.in. `debugfs`, `mtype`, odczyt rewizji Git i wersji QEMU). Kontrola ESP przez `fsck.fat` ma 60 s, a `e2fsck` i kopiowanie przez `cp`, `dd` lub `mcopy` — 120 s. Jawne limity mają pierwszeństwo, np. 5 s na próbę `cp` w preflight i 30 s na kontrolę FAT po błędzie instalacji.

Po przekroczeniu limitu host kończy proces i podaje czas oraz polecenie z argumentami. `BLOCKED M3 preflight` oznacza problem przed rozpoczęciem etapów, a `FAIL M3 <etap>` wskazuje etap i przyczynę awarii. Jeśli zawiódł odczyt wersji przed startem maszyny, logów gościa może jeszcze nie być. `make check-partitions-host` sprawdza timeout i oba komunikaty bez QEMU.

Jeśli zapis lub `os.replace()` zawiedzie podczas publikacji `FAIL` albo `BLOCKED`, skrypt wypisuje na stderr osobny komunikat ze ścieżką raportu i błędem publikacji. Zachowuje pierwotną przyczynę, a przy `FAIL` także nazwę etapu, listę artefaktów i wcześniejsze udane etapy. Na dysku pozostaje ostatni poprawnie opublikowany JSON (może nadal wskazywać `RUNNING`), a skrypt usuwa plik tymczasowy `.m3-report-*`. Błąd publikacji `RUNNING` lub `PASS` przerywa kwalifikację bez komunikatu `PASS M3`.

## Instalacja i trwałość

W etapie `inspect` host odczytuje GPT, ESP i Ext2. Sprawdza m.in. zgodność
archiwum ratunkowego z ISO, wpisy Limine (normalny z `szpontinstall.require_commit`
i ratunkowy), UUID Ext2 oraz zgodność `fstab` i znacznika z PARTUUID root.

`make check-installer-preflight` (Python 3.11+, profil `partitions`) uruchamia ISO CLI w QEMU.
Najpierw sprawdza `--verify-source`, `--preflight --disk /dev/sdb` oraz
`--install --disk /dev/sdb --confirm-erase /dev/sdb` z `--profile desktop`.
Każda próba musi zwrócić kod `1`, wskazać pełne ISO i brak `usr/bin/startx`,
bez rozpoczęcia zapisu GPT, formatowania ani wdrażania plików. Po każdej odmowie
w całym scenariuszu, przed kolejnym poleceniem instalatora, host porównuje rozmiar
i SHA-256 obu obrazów (`/dev/sda`, `/dev/sdb`) z ich wzorcami. Zmiana przerywa test
z nazwą polecenia, urządzenia i rodzajem zmiany. Domyślnie gość nie może mieć
montowań Ext2 ani wpisu `/install`.

Po odmowie dla zbyt małego `/dev/sda` test zapisuje `/etc/hostname` w `/tmp/hostname.saved`
i w RAM gościa zamienia `szpontos-box` na `szpontos-alt` (13 bajtów ze znakiem nowej
linii). Manifest pozostaje bez zmian. Te same trzy polecenia dla domyślnego profilu CLI
muszą zwrócić `1` i `etc/hostname: content verification failed`. Preflight i poprawnie
potwierdzona instalacja muszą też wskazać `target /dev/sdb was not modified`.
Po każdej odmowie test wyklucza rozpoczęcie zapisu GPT, ESP i Ext2, porównuje rozmiar
i SHA-256 obu obrazów ze stanem początkowym oraz sprawdza brak montowań Ext2 i `/install`.
Przywraca oryginał także po wyjątku. Jeśli przywracanie również zawiedzie, dopisuje
informację do pierwotnego błędu.

W tej samej sesji po sukcesie `--verify-source` i preflight CLI test sprawdza brak
potwierdzenia oraz błędną ścieżkę w CLI i kreatorze. Przy zajętym `/install` każda
odmowa (`--preflight`, `--install`, `--deploy`, kreator) musi zachować plik z treścią
`occupied` i końcowym znakiem nowej linii. Kreator może wypisać `Installing on /dev/sdb`
przed odmową na etapie sprawdzania dostępności celu.

Po usunięciu przeszkody kreator instaluje CLI. Host aktualizuje tylko wzorzec SHA-256
`/dev/sdb`. Sprawdza odmowę preflight dla istniejących partycji, a potem dla zamontowanej
partycji, wymagając zachowania jedynego montowania Ext2: `/dev/sdb2 on /mnt type ext2 (ro)`.
Po wyłączeniu QEMU ponownie kontroluje oba obrazy, nadal względem początkowego wzorca
dla `/dev/sda`. `make check-installer-m3-host` symuluje zapis jednego bajtu i skrócenie
każdego obrazu przy każdej odmowie oraz przy wyłączeniu.
Log: `build/cli/partitions-installer-preflight.log`. `make check-partitions-host`
sprawdza te same trzy odmowy dla profilu desktop, a także odmowę dla dysku tylko
do odczytu, wadliwego manifestu i brakującego pliku EFI.

`make check-installer-power-loss` (`--power-loss`) uruchamia zainstalowany system CLI na kopii sparse obrazu bazowego i czeka do 40 s na powłokę. Gość zapisuje unikalny znacznik w `/etc/power-loss-document.txt`, wykonuje `/bin/sync` i odczytuje starą wersję. Następnie zapisuje niezależny plik kontrolny `/etc/power-loss.txt` oraz nową wersję dokumentu w `/etc/power-loss-document.txt.new`. Dostępne w profilu CLI polecenie `/usr/bin/rename` zastępuje istniejący dokument plikiem `.new`. Host czeka do 40 s na linię `__SYNC_STATUS_0` po drugim `/bin/sync`, po czym kończy QEMU przez `SIGKILL`.

`/bin/sync` sprawdza wynik `SYS_sync` bezpośrednio, ponieważ POSIX-owe `void sync(void)` nie zwraca statusu. Po błędzie `bflush` program wypisuje przyczynę na stderr (np. `sync: Input/output error` dla `EIO`) i zwraca status 1. Pełna linia z niezerowym statusem natychmiast przerywa test z podaniem statusu, bez kontrolowanego `SIGKILL` i drugiego rozruchu. Echo polecenia, niepełny znacznik i brak potwierdzenia nie upoważniają do przerwania maszyny przez `SIGKILL`.

`make check-installer-power-loss-fsync` (`--power-loss-fsync`) zaczyna od osobnej kopii obrazu bazowego i zmiennych UEFI. Gość utrwala stary dokument i plik kontrolny jednym `/bin/sync`, po czym odczytuje starą wersję. Od utworzenia `.new` do `SIGKILL` nie ma globalnego `sync` ani kontrolowanego wyłączenia. `/usr/bin/rename --fsync OLD NEW` wymaga jednakowego prefiksu katalogu obu ścieżek, wykonuje `fsync` pliku źródłowego, zamyka go, zastępuje dokument przez `rename`, po czym wykonuje `fsync` katalogu i zamyka jego deskryptor. Błąd dowolnego etapu daje diagnostykę i niezerowy status. Host czeka do 40 s na pełną linię `__RENAME_FSYNC_STATUS_0` i natychmiast wysyła `SIGKILL`. Logi i parametry: `build/cli/uefi-4cpu-installer-power-loss-fsync-{write,reboot}.{log,json}`.

W obu testach przed pierwszym startem host wyznacza z GPT dwa zakresy: od początku obrazu do początku root oraz od pierwszego bajtu za root do końca obrazu. Oblicza osobne sumy SHA-256 bez odczytu root, obejmując obie kopie GPT, ESP i wolne miejsce poza root. Po zamknięciu każdej rozpoczętej sesji QEMU (`write` — `before reboot`, `reboot` — `after reboot`) porównuje rozmiar obrazu i obie sumy z tą samą migawką początkową, także po błędzie synchronizacji lub rozruchu.

Jeśli sesja zakończyła się wyjątkiem, host zachowuje jego typ, treść i stos wywołań. Zmianę rozmiaru, naruszenie zakresu lub błąd odczytu dołącza przez `add_note()` ze wskazaniem wariantu, fazy, odpowiednich bajtów i logu sesji. Po udanej sesji błąd integralności przerywa test przed analizą Ext2. Po nieudanej sesji `write` host nie sprawdza zawartości niepotwierdzonych zapisów ani nie uruchamia drugiej maszyny. Regresje hostowe zmieniają bajty tuż przed i tuż za root, także podczas zamykania gościa.

Po potwierdzeniu `SIGKILL`, **przed drugim rozruchem**, host tworzy kopię sparse partycji root w granicach GPT. `debugfs` bez naprawy porównuje dokładne bajty nowej wersji i pliku kontrolnego (łącznie z końcowym `\n`), ograniczając odczyty do oczekiwanych długości. Lista `/etc` musi zawierać oba pliki i nie może zawierać nazwy tymczasowej. Każdy błąd w tej fazie (`before reboot`) wyklucza uruchomienie drugiej maszyny.

Oba warianty sprawdzają też `/home/szpont/Documents/power-loss.txt`. Przed pierwszym `sync` użytkownik `szpont` zapisuje szkic przez `homecheck loss-draft`. Po `sync`, przed zastąpieniem dokumentu w `/etc`, `homecheck loss-save` sprawdza szkic i zastępuje go tekstem `Zażółć gęślą jaźń\nSzpontOS\n` o tej samej długości w bajtach. Zapis wymaga utworzenia `.new`, `fsync` pliku, `rename` i `fsync` katalogu. Przed rebootem i po nim (również po rescue) host porównuje bajty UTF-8, długość, typ zwykłego pliku, UID:GID `1000:1000`, tryb `0640`, numer inode odczytany w gościu po zapisie i liczbę dowiązań `1`. W `Documents` nie może pozostać `power-loss.txt.new`.

Na tej samej kopii `power-loss` i `power-loss-fsync` wymuszają pełną kontrolę struktury Ext2 przez `e2fsck -fn` (limit 120 s). Kontrola nie naprawia obrazu ani nie zmienia `s_state`. Niezerowy kod wyjścia lub przekroczenie limitu przerywa test przed drugim startem QEMU z nazwą wariantu i fazą `before reboot`. Spójny wolumin z `s_state=0` przechodzi kontrolę struktury i nadal wymaga rescue.

Sygnatura i stan Ext2 z tej samej kopii określają oczekiwany wynik startu bez ISO: dla czystego Ext2 rozruch z dysku i odczyt pliku kontrolnego, dla nieczystego odmowa montowania do zapisu i działająca powłoka rescue. Po wyłączeniu gościa host w obu wariantach powtarza kontrolę obu plików i katalogu na świeżej kopii partycji (`after reboot`). Logi i parametry: `build/cli/uefi-4cpu-installer-power-loss-{write,reboot}.{log,json}`.

Po udanym rozruchu z dysku i zamknięciu drugiej sesji QEMU host na tej samej świeżej kopii, po kontroli plików i katalogu, wymaga czystego odmontowania (`s_state=1`) i ponownego powodzenia `e2fsck -fn` (limit 120 s). Nie porównuje sum całej partycji root, ponieważ montowanie może zmienić metadane Ext2. Nieczysty superblok, błąd `e2fsck`, przekroczenie limitu lub błąd wejścia/wyjścia podczas tej kontroli przerywa test z nazwą scenariusza i fazą `after reboot`.

Dla `s_state=0` oba scenariusze wymagają po rescue identycznego SHA-256 całej logicznej partycji root, włącznie z zerami w lukach kopii sparse. Host oblicza sumę po kontroli struktury, a następnie porównuje ją z sumą świeżej kopii po kontroli plików i katalogu. Zmiana choćby jednego bajtu root podczas rescue powoduje błąd z nazwą scenariusza i fazą `after reboot`. Test hostowy sprawdza pierwszy i ostatni bajt partycji.

## Test produkcyjnego launchera CLI

`make check-persistent-cli` buduje `iso-cli` i uruchamia sześć procesów QEMU.
W odróżnieniu od kwalifikacji `UefiGuest`, która składa własne polecenia
rozruchu z dysku, wszystkie sesje korzystają z produkcyjnego launchera
CLI (q35, 512 MiB, 2 vCPU, AHCI, OVMF, konsola szeregowa). Test blokuje
nowy katalog `build/cli/persistent-cli-*/` na cały przebieg i nie używa `INSTALLER_DIR`.

1. `live`: `szpontinstall --interactive` dostaje numer dysku `1`, profil `1`
   i pełne potwierdzenie `/dev/sda`. Test sprawdza postęp, weryfikację instalacji
   i po `poweroff` odczytuje PARTUUID drugiej partycji z GPT.
2. `first`: bez ISO gość zapisuje różne losowe znaczniki w `/home/szpont/cli-check.txt`
   i `/etc/cli-check.txt`, wykonuje `/bin/sync` i `poweroff`. Po zakończeniu
   QEMU host zapamiętuje rozmiar i SHA-256 całego `system.raw`.
3. `live-return`: po powrocie do tego samego ISO test wymaga root na ramfs
   i obecności `/szpontinstall/initramfs.tar`. Na `/dev/sda` polecenie `--inspect`
   musi potwierdzić zgodność `fstab` i znacznika zatwierdzenia z PARTUUID.
   `--preflight`, `--install` i `--deploy` muszą zwrócić kod 1 z diagnozą
   istniejących partycji i wskazówką bezpiecznej inspekcji. Po inspekcji,
   po każdej odmowie i po zakończeniu QEMU host porównuje rozmiar i SHA-256
   obrazu z wartościami z fazy `first`. Błąd wskazuje `live-return.log`.
4. `reboot`: bez ISO, z dotychczasowym NVRAM, test wymaga pierwotnego PARTUUID oraz sprawdza
   typ, rozmiar i dokładną treść obu plików. Utratę danych zgłasza z `reboot.log`.
   Po zakończeniu QEMU host ponownie zapisuje rozmiar i SHA-256 `system.raw`
   i zmienia nazwę prywatnego `OVMF_VARS.fd` na `OVMF_VARS.before-recovery.fd`.
   Próba przygotowania startu installed musi zakończyć się odmową z powodu
   braku NVRAM, bez uruchamiania QEMU, tworzenia plików ani zmiany dysku.
5. `recovery-live`: produkcyjny launcher tworzy nowy `OVMF_VARS.fd` z szablonu.
   Test powtarza inspekcję zatwierdzonej instalacji i odmowy z `live-return`.
   Wszystkie porównania dysku, w tym po wyłączeniu live, odnoszą się do odcisku
   sprzed zmiany nazwy NVRAM. Log konsoli: `recovery-live.log`.
6. `recovery-boot`: bez ISO i bez przywracania starego NVRAM test powtarza
   kontrole z `reboot` z tym samym PARTUUID i tymi samymi znacznikami
   z `first`. Log konsoli: `recovery-boot.log`.

Wszystkie sesje używają tego samego `system.raw`. Każdy start z dysku sprawdza PARTUUID,
root `/dev/sda2` zamontowany jako Ext2 do zapisu i działanie powłoki (`uname -s`).
W katalogu testu pozostają logi COM1 oraz osobne pliki `.json` (polecenie QEMU)
i `.log` (konsola) dla każdej uruchomionej fazy.

## Test produkcyjnego launchera Desktop

`make check-persistent-desktop` uruchamia sześć sesji QEMU w tym samym
katalogu maszyny, z jednym `system.raw` i prywatnym `OVMF_VARS.fd`:

1. `live`: z pełnego ISO test otwiera instalator klawiszem F8, sprawdza
   profil Desktop, potwierdza `/dev/sda` i wymaga weryfikacji instalacji.
   Po wyłączeniu odczytuje PARTUUID partycji głównej z GPT.
2. `first`: bez ISO użytkownik `szpont` zapisuje w SzpontEdit losowy tekst
   w `/home/szpont/Documents/persistent.txt`. Po wylogowaniu i wyłączeniu
   maszyny host zapamiętuje rozmiar i SHA-256 całego `system.raw`.
3. `live-return`: z tego samego ISO test naciska F8 i Enter (Review installation).
   Po `GUI checking /dev/sda profile=desktop` wymaga dokładnie komunikatu
   `GUI select /dev/sda: /dev/sda: Existing partitions detected. Disk unchanged.`
   Ekran potwierdzenia, rozpoczęcie instalacji, utrata workera lub przekroczenie
   czasu oznaczają błąd (180 s na rozruch, 40 s na otwarcie GUI, 300 s na kontrolę).
   Test zapisuje `live-return.ppm`, sprawdza obraz, wraca przez Esc do logowania
   (40 s) i wyłącza maszynę. Po zakończeniu QEMU ponownie porównuje rozmiar
   i pełny SHA-256 z fazą `first`. Błąd wskazuje `live-return.log`.
4. `reboot`: ponownie bez ISO test wymaga tego samego PARTUUID i tak jak
   w fazie `first` sprawdza dokładną treść dokumentu, UID i GID `1000:1000`
   oraz tryb `0600`.
5. `recovery-live`: po wyłączeniu QEMU host zapamiętuje rozmiar i pełny
   SHA-256 `system.raw` i przenosi `OVMF_VARS.fd` do `OVMF_VARS.before-recovery.fd`.
   Launcher Desktop musi odmówić startu bez ISO z powodu braku prywatnego
   NVRAM, bez utworzenia plików ani zmiany dysku. Start z pełnego ISO odtwarza
   NVRAM z szablonu. Test powtarza kontrolę z `live-return` i porównuje obraz
   ze stanem po `reboot` zarówno po odmowie GUI, jak i po wyłączeniu QEMU.
   Sprawdza też, czy nowy NVRAM jest oddzielnym plikiem o pierwotnym rozmiarze.
   Dowody: `recovery-live.log` i `recovery-live.ppm`.
6. `recovery-boot`: bez ISO, z nowym NVRAM, test sprawdza pierwotny PARTUUID
   `/dev/sda2`, loguje się jako `szpont` i weryfikuje treść oraz metadane
   dokumentu z `first` bez ponownego zapisu. Dowody: `recovery-boot.log`
   i `recovery-boot-desktop.ppm`.

## Artefakty kwalifikacji CLI i Desktop

`make check-persistent-cli` i `make check-persistent-desktop` wypisują przed
pierwszym rozruchem ścieżkę nowego katalogu obok ISO (`build/cli/persistent-cli-*/`
lub `build/persistent-desktop-*/`). Blokada obejmuje wszystkie sesje QEMU
i sprzątanie. Dopiero gdy cały scenariusz zakończy się sukcesem i ostatni gość
zostanie zamknięty, test usuwa `system.raw`, `OVMF_VARS.fd` oraz
diagnostyczny `OVMF_VARS.before-recovery.fd`. Zachowuje logi,
zrzuty ekranu i wszystkie pozostałe pliki. Sprzątanie nie podąża za dowiązaniami
symbolicznymi ani nie obejmuje maszyn `INSTALLER_DIR` i `DESKTOP_INSTALLER_DIR`.

Po błędzie lub przerwaniu test ponownie wypisuje ścieżkę na stderr i zachowuje
wszystkie utworzone artefakty. Aby zbadać obrazy również po udanym teście,
uruchom odpowiedni skrypt z gotowym ISO:

```sh
python3 scripts/test_persistent_cli.py --keep-images build/cli/szpontos.iso
python3 scripts/test_persistent_desktop.py --keep-images build/szpontos.iso
```

## Samodzielny test trzech zimnych rozruchów CLI

```sh
make check-uefi-tools
make check-installer-uefi
```

Gość instaluje system z ISO CLI na tymczasowym obrazie sparse. Po kontroli GPT, ESP
i Ext2 na hoście druga sesja ISO sprawdza zatwierdzoną instalację przez `--inspect`.
Następnie trzy osobne procesy QEMU uruchamiają ten sam dysk bez ISO z tą samą kopią OVMF VARS.
Po każdej udanej kontroli host wypisuje `PASS UEFI AHCI without ISO` z nazwą fazy.

W `build/cli/` każda sesja ma log konsoli `.log` i parametry QEMU `.json`:
`partitions-installer-uefi`, `partitions-installer-inspect-committed`,
`uefi-1cpu-installer-first`, `uefi-4cpu-installer-second` i `uefi-1cpu-installer-third`.
Krótki test nie aktualizuje `build/cli/m3-report.json`. Ten raport tworzy pełna
[kwalifikacja M3](#kwalifikacja-m3), która obejmuje też scenariusze awarii i przerwania instalacji:

```sh
make check-installer-m3
```

Przed pierwszym startem instalacji dwupartycyjnej host zapisuje rozmiar obrazu i skróty SHA-256 zakresów przed i za root (obie kopie GPT, ESP i wolne miejsce). Po zamknięciu każdej sesji QEMU porównuje je z tą samą migawką. Sektor tuż przed ESP musi początkowo zawierać same zera. `retry_fsync` zapisuje tam ponownie 512 zer przez QMP, a sektor nadal podlega porównaniu. Przy drugim starcie host dodatkowo sprawdza rozmiar i skrót całego `spare.img` (`/dev/sda`), a system przechodzi na `/dev/sdb`.

Błąd po dowolnej sesji blokuje kolejne starty. Diagnostyka wskazuje fazę, urządzenie, zakres bajtów `[początek, koniec)` i log QEMU. Jeśli sama sesja zawiodła, host dołącza wynik nieudanej kontroli do pierwotnego wyjątku.

- Pierwszy start (1 CPU, `sda`): test zapisuje pliki w `/etc` i `/usr`, a `homecheck create` jako `szpont` (`1000:1000`) tworzy `persist.txt` i `/home/szpont/.config/szpontos/appearance.conf`. Ustawienia zapisuje przez plik tymczasowy, `fsync`, `rename` i `fsync` katalogu.
- Przy drugim starcie `homecheck` zastępuje ustawienia `theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n` wersją `theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n` i aktualizuje dokument UTF-8. Przy trzecim starcie tylko je odczytuje. Dla obu pełnych ścieżek (`/home/szpont/Documents/cli-check.txt` i `/home/szpont/.config/szpontos/appearance.conf`) host zapamiętuje inode z pierwszego startu, wymaga innego inode po drugim starcie i tego samego inode po trzecim. Każdy odczyt wymaga zwykłego pliku oraz `Links: 1`; brak pliku tymczasowego jest zgłaszany z fazą i pełną ścieżką.
- Następnie `ext2writecheck replace` działa w jednej sesji CLI bez zapisów desktopu. Seria 0 mierzy stan przed utworzeniem katalogu i dokumentu, a seria 1 rozgrzewa oba wpisy katalogowe. Każda z serii 1–4 wykonuje sześć zastąpień przez `rename` (naprzemiennie 65537 i 8193 bajty), z `fsync` pliku i katalogu. Po `sync` liczniki `statfs` wolnych bloków i inode w seriach 2–4 muszą być takie jak po rozgrzewce. Błąd wskazuje serię, wartości początkowe i końcowe oraz różnice.
- Host przez QMP włącza błąd `flush` w `blkdebug`. `ext2writecheck flush-retry` zapisuje `retry.txt` w tym samym katalogu i wymaga dwóch kolejnych `fsync` z `EIO`. Po każdym sprawdza odczyt, inode, metadane i brak plików tymczasowych. Po drugim potwierdzeniu host wyłącza awarię i wznawia gościa przez konsolę. Trzeci `fsync` musi się udać na tym samym otwartym deskryptorze, bez ponownego zapisu. Po restarcie `ext2writecheck flush-check` ponawia kontrolę pliku i katalogu.
- Drugi start (4 CPU, `sdb`): test odczytuje te pliki, uruchamia zachowany program i sprawdza aktualizację danych użytkownika przez `homecheck update`.
- Trzeci start (1 CPU, bez `spare.img`): root wraca z `/dev/sdb2` na `/dev/sda2`. Test ponownie czyta pliki z `/etc` i `/usr` oraz uruchamia `/usr/bin/persistent-uname -s`. `homecheck verify-updated` jako `1000:1000` otwiera `/home/szpont/persist.txt` wyłącznie do odczytu. Brak pliku, stara wersja lub jakakolwiek różnica względem `persistent-home-updated\n` oznacza `FAIL`. Wymagany jest zwykły plik `0600` właściciela `1000:1000` z jednym dowiązaniem. Log: `build/cli/uefi-1cpu-installer-third.log`.
- Przy każdym starcie PID 1 musi użyć drugiej partycji z tym samym PARTUUID, `/` ma być na Ext2 `rw`, a `/home` pozostaje na `/`. Próba przygotowania zamontowanego dysku musi zakończyć się odmową.
- Po każdym `poweroff` host wykonuje `e2fsck -fn` i przez `debugfs` sprawdza dane systemowe, oczekiwaną wersję pliku użytkownika, całą treść `/home/szpont/rename-check/document.txt` (8193 bajty `X`) oraz `retry.txt` (`fsync-recovered\n`, ten sam inode, tryb `0600`, UID i GID 0).

Komunikat `second boot: /etc/persist.txt: truncated: expected=15 actual=12 first differing byte offset=12`
oznacza, że po drugim rozruchu brakuje trzech końcowych bajtów. `offset` liczy bajty od zera
w pliku, nie w obrazie dysku. Przy zgodnym początku wskazuje pierwszy brakujący (`truncated`)
lub nadmiarowy bajt (`extra data`). `content changed` wskazuje pierwszą zmianę przed końcem
krótszego pliku, nawet gdy rozmiary też się różnią. Raport nie zawiera treści pliku.

Przed testami trwałości etap `inspect-committed` (także w `make check-installer-uefi`) uruchamia ponownie ISO z zatwierdzoną instalacją. Inspekcja ma potwierdzić zgodność `fstab` i znacznika z PARTUUID oraz zaznaczyć, że nie zweryfikowano możliwości rozruchu. Log i parametry QEMU: `build/cli/partitions-installer-inspect-committed.{log,json}`.

## Zapis atomowy po zapełnieniu Ext2

`make check-ext2` buduje obraz CLI i uruchamia tylko kwalifikację dyskową z `make check-kernel`. Dla gotowego obrazu użyj `python3 scripts/test_kernel.py build/cli/szpontos.iso --ext2-only`. Profil pomija macierz VirtIO-GPU i sesje bez dysku. Opcje `--ext2-only` i `--gpu-only` wzajemnie się wykluczają. Wybór profilu można sprawdzić bez QEMU: `python3 scripts/test_kernel_profiles.py`.

Osiem sesji QEMU obejmuje po cztery etapy dla `pc` (1 CPU, 1024 B) i `q35` (4 CPU, 4096 B):

- `save` — zapis i wyczerpanie bloków, następnie restart;
- `verify` — kontrola trwałości po zmianie kolejności dysków i wyczerpanie inode na osobnym obrazie;
- `retry` — ponowienie zapisu po pojedynczym błędzie I/O (`WRITEBACK_RETRY_PASS`) i kontrola całego pliku przed odmontowaniem oraz po nim;
- `fallback` — przejście na ulotny `/home` oraz zapis i odczyt `ram-profile` bez zmiany odrzuconego woluminu. Po wyzerowaniu pola stanu superbloku i zamknięciu pliku host przed startem QEMU zapisuje rozmiar i oblicza strumieniowo SHA-256 całego obrazu. Po zakończeniu sesji sprawdza znacznik, rozmiar i odcisk. Przy rozbieżności komunikat `FAIL` i log etapu zawierają oczekiwany i rzeczywisty rozmiar oraz oba odciski.

Skrypt podaje konfigurację, etap i czas razem z kontrolami hosta. Także przed startem QEMU brak narzędzia, przekroczenie czasu lub niezerowy kod zakończenia powodują `FAIL` z nazwą narzędzia, przyczyną i ścieżką logu obok ISO, np. `build/cli/pc-1cpu-save.log`. Każde wywołanie `brew --prefix e2fsprogs` ma limit 15 s, odczyt `debugfs` 30 s, a `mke2fs`, zapis `debugfs` i `e2fsck -fn` po 120 s. Po przekroczeniu czasu host kończy proces potomny. Generator publikuje obraz atomowo dopiero po udanej kontroli, więc błąd nie zastępuje poprzedniego obrazu. Testy generatora: `python3 scripts/test_disk_images.py`.

Przy odczycie `debugfs` host porównuje surowe bajty. Limit odpowiedzi to długość oczekiwanego pliku, jeden blok dla pierwszego odczytu `/szpont.txt` lub 64 B dla numeru bloku. Na `stderr` dopuszczalny jest tylko banner wersji (limit 4096 B). Nadmiar danych lub komunikat błędu przerywa etap nawet przy kodzie wyjścia 0.

Przed sesją `retry` host odczytuje przez `debugfs` całą treść `/szpont.txt` i numer jego jedynego bloku danych. `blkdebug` odrzuca pierwszy zapis tego bloku. Po nadpisaniu pierwszych pięciu bajtów przez `retry` gość wymaga `EIO` z `fsync`, sprawdza odczyt prefiksu i ponawia synchronizację przez `fdatasync` bez kolejnego zapisu. Po sukcesie `ext2writecheck retry`, przed `poweroff`, host wykonuje `pread` z obrazu RAW pod wcześniejszym adresem bloku. Bez dodatkowego `sync` ani odmontowania porównuje wszystkie bajty pliku z prefiksem `retry` i niezmienionym sufiksem oryginału. Krótki odczyt oznacza błąd.

Ten odczyt potwierdza widoczność danych dla hosta po `fdatasync` i `close`. Nie sprawdza wtedy metadanych ani odporności na utratę zasilania: dane mogą nadal być w pamięci podręcznej hosta. Po kontrolowanym odmontowaniu `/home` host sprawdza przez `debugfs` dokładną treść i długość pliku, a przez `e2fsck -fn` spójność woluminu.

W ramach `make check-kernel` skrypt `scripts/test_kernel.py` uruchamia `ext2writecheck fill` na `/mnt` w dwóch konfiguracjach QEMU: `pc` (bloki 1024 B) i `q35` (4096 B). Przed zapełnieniem woluminu test tworzy dokument `recovered.txt` w trybie `0640`, odkłada rezerwę i przygotowuje miejsce na wpis `.recovered.tmp`. Po sprawdzeniu przydziałów pośrednich przez `check_indirect()` na tym samym pełnym woluminie zwalnia jeden blok.

Pierwszy `write` do pliku tymczasowego musi zapisać dokładnie jeden blok z 8193 bajtów, a próba dopisania reszty musi zwrócić `ENOSPC`. Po usunięciu niepełnej kopii test sprawdza brak jej nazwy, inode, rozmiar, tryb i całą treść oryginału oraz powrót liczników wolnych bloków i inode do stanu sprzed próby.

Po zwolnieniu reszty rezerwy test ponawia pełny zapis, wykonuje `fsync` pliku, `rename` i `fsync` katalogu. Po sprzątaniu pozostaje jeden inode i 9 lub 3 bloki danych. Host wymaga obu markerów: `EXT2_FULL_PASS` i `EXT2_ATOMIC_ENOSPC_PASS`. Przed ponownym rozruchem i po nim `verify_disk()` uruchamia `e2fsck -fn` i przez `debugfs` porównuje wszystkie bajty `/recovered.txt` na obrazie: po 1024 powtórzenia kolejnych liter od `A` do `H` i końcowy `\n`.

W drugiej sesji CLI obu konfiguracji `ext2writecheck inodes` (limit 30 s) używa osobnego obrazu Ext2 o rozmiarze 8 MiB z 32 inode. Po utworzeniu dokumentu test zajmuje pozostałe inode pustymi plikami. `statfs` musi wykazać `f_ffree == 0` i `f_bavail > 0`. Próba utworzenia `.recovered.tmp` musi zwrócić `ENOSPC` bez pozostawienia wpisu ani zmiany oryginału.

Po usunięciu jednego pustego pliku test wymaga dokładnie jednego wolnego inode i ponawia zapis przez `fsync`, `rename` i `fsync` katalogu. Po usunięciu pozostałych pustych plików sprawdza bilans jednego dokumentu i wypisuje `EXT2_INODE_ENOSPC_PASS`. Po odmontowaniu i wyłączeniu gościa host sprawdza obraz przez `e2fsck -fn` i porównuje treść dokumentu przez `debugfs`.

## Weryfikacja plików Ext2 i ESP

Etap `verify-content` można uruchomić osobno przez `make check-installer-verify-content`. Na niezależnej kopii sparse instalacji gościa host zmienia pierwszy bajt `/bin/init`. Przez `debugfs` porównuje cały plik i potwierdza zachowanie rozmiaru, typu, trybu, UID i GID, a przez `e2fsck -fn` sprawdza Ext2.

Na obu dyskach `--inspect` z tego samego ISO ma potwierdzić znacznik i `fstab`. Dwukrotne `--verify` ma potwierdzić zgodność wymaganych plików z manifestem ISO (kod 0) na oryginale, a na kopii wskazać niezgodność zawartości `/install/bin/init` (kod 1) i zaznaczyć, że nie dowodzi ona awarii dysku. Po każdej komendzie test sprawdza brak montowania Ext2 i katalogu `/install`, a po wyłączeniu gościa porównuje SHA-256 obrazu ze stanem sprzed sesji. Logi i parametry QEMU: `build/cli/partitions-installer-verify-content-{valid,changed}.{log,json}`.

Po `verify-content` etap `verify-esp` używa tej samej instalacji. Osobno uruchomisz go przez `make check-installer-verify-esp`. Host odczytuje `boot/limine/limine.conf` przez `mtype` i wymaga dokładnie jednego wystąpienia pełnej treści w granicach ESP wyznaczonych przez GPT. Na dwóch niezależnych kopiach sparse zmienia po jednym bajcie: w polu rozmiaru FAT32 albo w treści konfiguracji.

W każdej z trzech sesji ISO test dwukrotnie wykonuje `szpontinstall --verify-esp --disk /dev/sdX`. Oryginał wymaga kodu 0 i potwierdzenia zgodności czterech plików z ISO i PARTUUID root. Kopie wymagają kodu 1 oraz odpowiednio `FAT32 metadata mismatch` lub `file content mismatch: boot/limine/limine.conf`. Po każdej próbie test sprawdza brak montowań Ext2 i katalogu `/install`, a przed sesją i po niej porównuje SHA-256 całego obrazu. Logi i parametry QEMU: `build/cli/partitions-installer-verify-esp-{valid,metadata,config}.{log,json}`.

### Wspólna weryfikacja ESP i Ext2

`make check-installer-verify-all` uruchamia scenariusz `--verify-all` z ISO CLI. W M3 etap korzysta z tej samej instalacji co `verify-esp`. Najpierw sprawdza oryginał, a potem tworzy i usuwa po jednej kopii sparse. Zmiany dotyczą pierwszego bajtu `boot/limine/limine.conf` na ESP i `/bin/init` na Ext2.

W wariantach `valid` i `esp` sesja zaczyna się od `szpontinstall --inspect --disk /dev/sda`. Test wymaga kodu `0`, zgodnego znacznika i `fstab` oraz dokładnie jednej wskazówki `Next step: szpontinstall --verify-all --disk /dev/sda`. Dopiero po sprawdzeniu całej linii wykonuje zalecane polecenie przez `/usr/bin/szpontinstall`. Tabela podaje wyniki tej weryfikacji.

| Wariant | Zmiana | Kod | ESP | Ext2 |
|---|---|---:|---|---|
| `valid` | brak | 0 | `match` | `match` |
| `esp` | Limine | 1 | `mismatch` | `match` |
| `root` | `/bin/init` | 1 | `match` | `mismatch` |
| `both` | oba pliki | 1 | `mismatch` | `mismatch` |

W każdej sesji gość dwukrotnie wykonuje `szpontinstall --verify-all --disk /dev/sda` (do 300 s na próbę). Każda odpowiedź musi zawierać dokładnie jeden wynik dla każdej partycji. Wariant `both` wymaga obu przyczyn: `ESP: file content mismatch: boot/limine/limine.conf` oraz `/install/bin/init: content verification failed`. Warianty pojedyncze wymagają tylko odpowiedniej przyczyny.

Po każdym poleceniu test wyklucza pozostawienie montowania Ext2 lub katalogu `/install`. Druga weryfikacja i końcowe `--inspect` muszą ponownie zamontować root do odczytu, co wykrywa pozostawioną rezerwację dysku. Po każdej inspekcji, każdej weryfikacji i po wyłączeniu gościa test porównuje SHA-256 obrazu z wartością sprzed sesji. Logi i parametry QEMU: `build/cli/partitions-installer-verify-all-{valid,esp,root,both}.{log,json}`.

## Dwa dyski: PARTUUID i niepełny skan MBR

Po `verify-all` etap `duplicate-root-inspection` uruchamia ISO CLI z instalacją gościa jako `/dev/sda` i pomocniczym dyskiem GPT jako `/dev/sdb`. Można go powtórzyć przez `make check-installer-duplicate-root-inspection` (`--duplicate-root-inspection`, profil `partitions`). Między wariantami zmienia się tylko PARTUUID `/dev/sdb2` i wynikające z tego sumy kontrolne GPT.

- `unique`: `szpontinstall --inspect`, `--verify` i `--verify-esp` z `--disk /dev/sdX` zwracają 0, potwierdzając kolejno metadane instalacji, zgodność plików z manifestem i zawartość ESP.
- `duplicate`: wszystkie trzy polecenia zwracają 1 przed sprawdzaniem zawartości. Diagnostyka wskazuje wspólny PARTUUID, `/dev/sda2` i `/dev/sdb2`. Zaleca identyfikację dysków przez `szpontinstall --list`, odłączenie zbędnej kopii przy wyłączonym systemie i ponowienie próby po rozruchu.

Po każdym poleceniu test sprawdza brak montowań Ext2 i katalogu `/install`. Po wyłączeniu gościa porównuje SHA-256 obu obrazów ze stanem sprzed sesji. Logi i parametry QEMU: `build/cli/partitions-installer-duplicate-root-inspection-{unique,duplicate}.{log,json}`.

`make check-installer-duplicate-root-rescue` (`--duplicate-root-rescue`, profil `uefi`, GNU `cp`) uruchamia dwie kopie instalacji jako `sdb` bez ISO, z osobnymi zmiennymi OVMF. Na `sda` umieszcza pusty dysk sparse z własnym GUID i sprawdza obie kopie GPT wraz z CRC. Przy unikalnym PARTUUID `/bin/init` startuje z `/dev/sdb2`, a `/` jest zamontowany jako Ext2 `rw`. Gdy `sda2` ma ten sam PARTUUID co `sdb2`, PID 1 zgłasza `[BOOT] Ambiguous root PARTUUID; using rescue`. Test sprawdza brak startu dyskowego init, `/` na ramfs, brak montowań Ext2 i działanie `uname -s` w powłoce rescue.

W wariancie `duplicate` test porównuje SHA-256 obu pełnych obrazów logicznych (`spare.img` jako `/dev/sda`, `disk.img` jako `/dev/sdb`) sprzed uruchomienia QEMU i po jego zamknięciu. Kontrola obejmuje także GPT, ESP i niezapisane obszary odczytywane jako zera.

`make check-installer-incomplete-inventory-rescue` (`--incomplete-inventory-rescue`) uruchamia etap M3 `incomplete-inventory-rescue`. Każdy wariant dostaje osobną kopię instalacji jako `sdb`, świeże zmienne OVMF i dysk MBR 4 MiB jako `sda`. Test odczytuje `/sys/class/block/sda/partition_table`. Dla dwóch partycji podstawowych oczekuje `mbr`, startu `/bin/init` z `/dev/sdb2`, Ext2 `rw` na `/` i właściwego PARTUUID w `/proc/cmdline`.

Po zmianie typu drugiego wpisu na rozszerzony `0x0f` SysFS musi zwrócić `incomplete`. PID 1 ma dokładnie raz zgłosić `[BOOT] Incomplete block inventory at /dev/sda: cannot establish partition identity: incomplete partition scan; using rescue`. Test sprawdza działanie `uname -s` w powłoce rescue, ramfs na `/`, brak montowań Ext2 i brak startu dyskowego init. Logi i parametry QEMU: `build/cli/uefi-4cpu-installer-inventory-{primary,extended}.{log,json}`.

Przy odmowie rozruchu z powodu niepełnego skanu (`extended`) test chroni oba pełne obrazy tak jak w wariancie `duplicate`.

Po udanym rozruchu (`unique` i `primary`) zapisy są dozwolone wyłącznie na `/dev/sdb2`, od pierwszego do ostatniego bajtu włącznie. Przed startem QEMU i po jego zamknięciu test porównuje rozmiary obu obrazów oraz trzy odciski SHA-256: całego `/dev/sda` i osobno zakresów `[0, start × 512)` oraz `[(end + 1) × 512, rozmiar)` na `/dev/sdb`. `start` i `end` to pierwszy i ostatni LBA root ze zweryfikowanej tablicy GPT. Nieprawidłowa geometria zatrzymuje test przed startem QEMU. Odczyt strumieniowy blokami do 1 MiB pomija zapisywalny root i nie wymaga dodatkowych kopii ani sesji.

Zmiana chronionego bajtu (także w ESP lub dowolnej kopii GPT), skrócenie lub wydłużenie obrazu oznacza `FAIL` ze wskazaniem wariantu, urządzenia, obszaru lub zmiany rozmiaru oraz logu QEMU. Testy hostowe M3 symulują te zmiany przy zamykaniu sesji bez uruchamiania QEMU.

W jedno- i dwudyskowych sesjach `checked_rescue_guest` host sprawdza obrazy po zamknięciu QEMU także wtedy, gdy zawiedzie kontrola powłoki rescue lub rozruchu z dysku. Dzięki temu wykrywa również zapisy przy wyłączaniu gościa. Brak obrazu, zmiana rozmiaru lub błąd odczytu nie przerywa kontroli pozostałych dostępnych zakresów i dysków. Każdy chroniony zakres jest odczytywany raz przed sesją i raz po niej.

Pierwotny wyjątek scenariusza pozostaje przyczyną awarii. Konsola i pola `error` etapu oraz całego raportu M3 pokazują po nim wykryte zmiany i błędy kontroli wraz z nazwą obrazu, urządzeniem, zakresem bajtów `[początek, koniec)` dla błędów zakresu oraz ścieżką logu QEMU. Jeśli obrazy są niezmienione, wyjątek lub przerwanie jest przekazywane bez dodatkowego komunikatu.

`make check-installer-incomplete-inventory-install` (`--incomplete-inventory-install`, profil `partitions`) powtarza etap M3 `incomplete-inventory-install` między `uefi` a `failures`. W każdej sesji ISO CLI widzi pusty cel 8706 MiB jako `/dev/sda` i MBR 4 MiB jako `/dev/sdb`. Test odczytuje `/sys/class/block/sdb/partition_table`:

- Dwie partycje podstawowe (`0x83`): status `mbr`, `--preflight` zwraca 0 i potwierdza gotowość.
- Drugi wpis rozszerzony (`0x0f`): status `incomplete`. `--preflight` oraz `--deploy` i `--install` z `--confirm-erase /dev/sdX` zwracają 1 z przyczyną `incomplete partition scan` przed zapisem GPT, formatowaniem, kopiowaniem i zatwierdzeniem instalacji.

Po udanym `--preflight` i po każdej odmowie test sprawdza brak montowań Ext2 i katalogu `/install`, a następnie porównuje rozmiar i SHA-256 obu pełnych obrazów ze stanem sprzed rozruchu. Zmiana zatrzymuje test przed kolejnym poleceniem instalatora. Komunikat wskazuje polecenie, urządzenie (`/dev/sda` lub `/dev/sdb`) i rodzaj zmiany (rozmiar lub SHA-256). Po zamknięciu QEMU host ponownie sprawdza oba obrazy. Logi i parametry QEMU: `build/cli/partitions-installer-inventory-install-{primary,extended}.{log,json}`.

## Macierz inspekcji z ISO

Dla instalacji zatwierdzonej, przerwanej i każdej z poniższych kopii test dwukrotnie wykonuje `/usr/bin/szpontinstall --inspect --disk /dev/sdX` w jednej sesji ISO. Za każdym razem wymaga kodu 0 i dokładnie jednej diagnozy z prefiksem `/dev/sda:`. Po każdej inspekcji sprawdza brak montowań Ext2 i katalogu `/install`, a po wyłączeniu gościa porównuje SHA-256 całego obrazu z wartością sprzed sesji.

W scenariuszach rescue i zbiorczej bramce M3 inspekcja poprzedza rozruch UEFI tej samej kopii sparse, bez dodatkowej instalacji. Uszkodzony znacznik musi zostać odróżniony od brakującego. Osobne logi i parametry QEMU trafiają do `build/cli/partitions-installer-inspect-<stan>.{log,json}`.

| Scenariusz | Zmiana | Oczekiwana diagnoza | Stan w nazwie logu |
| --- | --- | --- | --- |
| `commit-rescue` | Inny PARTUUID w znaczniku | `INSPECT_INVALID_COMMIT` | `invalid-commit` |
| `commit-rescue` | Inny PARTUUID w znaczniku i zmieniony pierwszy bajt `/bin/init` | `INSPECT_INVALID_COMMIT` | `partuuid-init` |
| `commit-rescue` | Inny PARTUUID w znaczniku i brak `fstab` | `INSPECT_INVALID_COMMIT` + `INSPECT_INVALID_FSTAB` | `partuuid-fstab-missing` |
| `commit-rescue` | Inny PARTUUID w znaczniku i we wpisie `/` w `fstab` | `INSPECT_INVALID_COMMIT` + `INSPECT_INVALID_FSTAB` | `partuuid-fstab-partuuid` |
| `commit-rescue` | Dowiązanie `/etc -> real-etc` | `INSPECT_INVALID_ETC` | `invalid-etc` |
| `fstab-rescue` | Inny PARTUUID we wpisie `/` w `fstab` | `INSPECT_INVALID_FSTAB` | `invalid-fstab` |

Na każdej z tych kopii po każdym `--inspect` test wykonuje `--verify` w tej samej sesji ISO, bez dodatkowego startu QEMU. Oba wywołania `--verify` muszą zwrócić kod 1, powtórzyć dokładnie raz każdą diagnozę inspekcji i zgłosić kontrolę źródłowego ISO. Test osobno sprawdza porównanie plików na `/dev/sda2`:

- `invalid-fstab` i `invalid-etc`: dokładnie jeden komunikat `Files not checked against the current ISO.`, bez rozpoczęcia porównania, postępu `Verified:` ani błędów zawartości.
- `partuuid-fstab-missing` i `partuuid-fstab-partuuid`: po diagnozie znacznika oba polecenia wypisują dokładnie raz `Inconsistent metadata: missing or invalid fstab root entry.` bez prefiksu urządzenia. Tak jak dla `invalid-fstab`, `--verify` zgłasza `File comparison requires a matching root entry in /etc/fstab.` i pominięcie kontroli plików bez jej rozpoczęcia ani postępu.
- `invalid-commit`: poprawny `fstab` pozwala rozpocząć porównanie i dojść do ostatniego wpisu (`Verified: N/N entries`). Test wymaga komunikatu `Required files match the current ISO manifest.` mimo błędnego znacznika.
- `partuuid-init`: przy poprawnym `fstab` weryfikacja musi oprócz błędu znacznika zgłosić `szpontinstall: /install/bin/init: content verification failed` i niepowodzenie porównania z ISO. Komunikat o pominięciu kontroli lub zgodności plików oznacza błąd testu.

Po każdym `--verify` test sprawdza brak montowań Ext2 i katalogu `/install`. SHA-256 całego obrazu musi odpowiadać wartości sprzed sesji zarówno po pierwszej próbie, jak i po wyłączeniu gościa po drugiej próbie. Następnie ta sama kopia przechodzi test rozruchu rescue bez ISO.

## Rozruch z błędnym znacznikiem lub fstab

`make check-installer-commit-rescue` (profil `uefi`, GNU `cp` i `dd`) wykonuje jedną instalację z ISO CLI. Uruchamia domyślny wpis Limine bez ISO najpierw na poprawnej kopii, a potem na pięciu niezależnych kopiach z usuniętym znacznikiem, UID 1000, GID 1000, trybem `0600` lub zmienioną cyfrą PARTUUID. Przed każdym startem negatywnym test odczytuje zmianę wykonaną przez `debugfs` i sprawdza Ext2 przez `e2fsck -fn`. Każdy start ma własne zmienne OVMF i limit 40 s na powłokę. Obrazy tymczasowe są usuwane po teście.

Na szóstej kopii wariant `etc-symlink` przenosi `/etc` do `/real-etc` i tworzy względne dowiązanie `/etc -> real-etc`. Test sprawdza typ i cel dowiązania, numer i typ i-węzła przeniesionego katalogu oraz treść i metadane oryginalnego znacznika i `fstab`.

Na dwóch kolejnych niezależnych kopiach sparse test najpierw usuwa `fstab` lub zmienia PARTUUID wpisu `/`, a potem zmienia PARTUUID znacznika. Po ostatniej zmianie host odczytuje oba wyniki, sprawdza Ext2 przez `e2fsck -fn` i porównuje układ GPT z oryginałem. Przy rozruchu bez ISO PID 1 zatrzymuje się już na błędzie znacznika.

Wariant `partuuid-init` łączy obie zmiany na jednej kopii sparse instalacji bazowej. Host potwierdza błędny PARTUUID znacznika, poprawny `fstab`, zmianę dokładnie jednego bajtu `/bin/init` bez zmiany metadanych, niezmieniony układ GPT i poprawność Ext2. Po sesji ISO rozruch tej samej kopii musi przejść do rescue z powodu znacznika.

Log instalacji i parametry QEMU znajdziesz w `build/cli/partitions-installer-uefi.{log,json}`, a rozruchów w `build/cli/uefi-4cpu-installer-commit-{valid,missing,uid,gid,mode,partuuid,etc-symlink,partuuid-fstab-missing,partuuid-fstab-partuuid,partuuid-init}.{log,json}`. Przy odrzuceniu PID 1 musi wypisać `[BOOT] Missing or invalid <ścieżka> for PARTUUID=<UUID partycji root>; using rescue`, gdzie ścieżką jest `/etc` dla `etc-symlink` lub `/etc/szpontinstall.commit` dla błędów znacznika. Następnie musi pojawić się `SzpontOS UEFI rescue:`. Komunikaty `Starting /bin/init from` lub `Cannot unmount rejected root` oznaczają błąd. W rescue `uname -s` ma zwrócić `SzpontOS`, a `mount` pokazać `rootfs on / type ramfs` i żadnego Ext2.

`make check-installer-fstab-rescue` (`--fstab-rescue`, profil `uefi`, GNU `cp` i `dd`) wykonuje jedną instalację z ISO CLI. Każdą niezależną kopię sparse uruchamia bez ISO z osobnymi zmiennymi OVMF. Przed startem test odczytuje przez `debugfs` zmieniony `/etc/fstab` i poprawny znacznik instalacji, sprawdza obie kopie GPT i uruchamia `e2fsck -fn`.

Komentarz i dodatkowy wpis dla `/tmp` mają pozwolić na start `/bin/init` z `/dev/sda2` jako `/` (Ext2, `rw`). Brak pliku, inny PARTUUID, typ `ext4`, dwa wpisy `/` lub dowiązanie do poprawnego pliku muszą skutkować komunikatem `[BOOT] Missing or invalid /etc/fstab for PARTUUID=<UUID partycji root>; using rescue` i przejść te same kontrole powłoki rescue co przy błędnym znaczniku. Logi i parametry QEMU: `build/cli/partitions-installer-uefi.{log,json}` oraz `build/cli/uefi-4cpu-installer-fstab-{valid,missing,partuuid,ext4,duplicate,symlink}.{log,json}`.

Po zakończeniu UEFI w każdym z pięciu odrzuconych wariantów host ponownie wyodrębnia partycję root z uruchomionej kopii dysku. Sprawdza czyste odmontowanie Ext2 (`s_state = 1`) i strukturę (`e2fsck -fn`), a następnie przez `debugfs` potwierdza poprawny znacznik instalacji i zachowanie celowo błędnej konfiguracji: brak pliku, dokładną treść i metadane wpisów albo dowiązanie do `fstab.real` i zawartość celu. Kontrola niczego nie naprawia i nie wymaga dodatkowego startu QEMU. Wariant `valid` zachowuje standardową kontrolę rozruchu z dysku.

## Prawa i właściciele plików

`python3 scripts/test_installer_payload.py` i `make check-partitions-host` sprawdzają osobno `/etc`, `/bin` i `/bin/init`. Generator oraz instalator akceptują `root:root` z trybami `0755` i `0750`, a odrzucają UID 1000, GID 1000, `0775`, `0757` i `0777`. Test instalatora przelicza CRC zmienionego manifestu i sprawdza odmowę przed zapisem GPT oraz niezmieniony obraz dysku.

`make check-installer-metadata-rescue` (`--metadata-rescue`, profil `uefi`, GNU `cp` i `dd`) uruchamia etap M3 `metadata-rescue` po jednej instalacji z ISO CLI. W M3 korzysta z istniejącej instalacji. Na każdej z szesnastu niezależnych kopii sparse `debugfs` zmienia jedno pole i-węzła. Snapshot zachowuje numer, typ, tryb, UID i GID wszystkich czterech obiektów (`/etc`, `/etc/fstab`, `/bin`, `/bin/init`), dokładne bajty `fstab`, znacznika commit i `/bin/init`. Host porównuje snapshot bezpośrednio po mutacji `debugfs`; po rozruchu ponownie sprawdza go dla wszystkich 12 wariantów odrzuconych, po zamknięciu QEMU i kontroli Ext2 przez `e2fsck -fn`. Cztery bezpieczne warianty zachowują rozruch z dysku. `make check-partitions-host` sprawdza tę samą macierz na małym Ext2 bez QEMU.

| Ścieżka | Osobne zmiany | Diagnoza ISO | `--verify` | Rozruch bez ISO |
| --- | --- | --- | --- | --- |
| `/etc` | UID 1000, GID 1000, `0775`, `0757` | `invalid-etc` | 1, bez porównania plików | rescue ze wskazaniem `/etc` |
| `/etc/fstab` | UID 1000, GID 1000, `0664`, `0646` | `invalid-fstab` | 1, bez porównania plików | rescue ze wskazaniem `/etc/fstab` |
| `/etc` | `0750` | `committed` | 1, tryb `/install/etc` różni się od `0755` w manifeście ISO | start z `/dev/sda2` |
| `/etc/fstab` | `0600` | `committed` | 0, generowany `fstab` nie należy do manifestu | start z `/dev/sda2` |
| `/bin` | UID 1000, `0775` | `committed` | 1, różnica metadanych `/install/bin` | rescue ze wskazaniem `/bin` |
| `/bin/init` | GID 1000, `0757` | `committed` | 1, różnica metadanych `/install/bin/init` | rescue ze wskazaniem `/bin/init` |
| `/bin`, `/bin/init` | `0750` osobno | `committed` | 1, tryb różni się od `0755` w ISO | start z `/dev/sda2` |

Każda kopia przechodzi dwie pary `--inspect` i `--verify` w jednej sesji ISO. Po każdej komendzie test wyklucza pozostawienie montowania Ext2 lub katalogu `/install`. Po pierwszej parze i po wyłączeniu gościa porównuje SHA-256 całego dysku z wartością sprzed sesji. Dopiero potem uruchamia tę samą kopię przez OVMF. Po odmowie sprawdza `/` na ramfs, brak montowań Ext2 i działanie `uname -s` w rescue. Logi i parametry QEMU: `build/cli/partitions-installer-inspect-metadata-<wariant>.{log,json}` i `build/cli/uefi-4cpu-installer-metadata-<wariant>.{log,json}`. Warianty mają prefiks `etc-`, `fstab-`, `bin-` lub `init-` i końcówkę `uid`, `gid`, `group-write`, `other-write`, `0750` lub `0600`.

## Dowiązania bibliotek

`make check-installer-library-rescue` (`--library-rescue`, profil `uefi`, GNU `cp` i `dd`) powtarza etap M3 `library-rescue`. Po jednej instalacji przez `szpontinstall --install` z ISO CLI test uruchamia bez ISO 15 kopii z osobnymi zmiennymi OVMF. Każda zachowuje GPT i ESP. Przed startem `debugfs` potwierdza dowiązania, znacznik i `fstab`, a `e2fsck -fn` sprawdza Ext2. Logi: `build/cli/uefi-4cpu-installer-library-*.{log,json}`.

Generator manifestu, instalator i PID 1 wymagają `root:root` oraz braku bitów `0022` dla każdego katalogu na ścieżce biblioteki i końcowego pliku regularnego. Tryb samego dowiązania nie podlega tej kontroli. Osiem wariantów kieruje `/lib/libm.so` do `/lib/runtime/libm.so` i zmienia osobno UID, GID, zapis grupy lub zapis pozostałych dla katalogu `runtime` albo pliku. Po rescue test ponownie sprawdza tryb i właściciela obu obiektów.

Łańcuch 16 dowiązań do zainstalowanej `libm.so` (wliczając dowiązanie katalogu) ma uruchomić PID 1 z `/dev/sda2` i zamontować `/` jako Ext2 `rw`. Brak celu, cykl i pusty plik dla `libc.so` oraz wyjście poza root, katalog i 17 dowiązań dla `libm.so` wymagają komunikatu `[BOOT] Missing or invalid library /lib/libc.so; using rescue` lub odpowiednika dla `/lib/libm.so`. Test wyklucza próbę startu dyskowego `/bin/init`, sprawdza ramfs jako `/`, brak montowań Ext2 i wynik `uname -s` w rescue.

Po zamknięciu UEFI w każdym z sześciu odrzuconych wariantów host ponownie wyodrębnia root z uruchomionej kopii dysku. Tak jak dla błędnego `fstab` i `before-commit`, wymaga czystego odmontowania Ext2 (`s_state = 1`) i powodzenia `e2fsck -fn`. Błąd wskazuje nazwę wariantu.

Na tej samej kopii host sprawdza treść i metadane `fstab` i znacznika commit. Przez `debugfs` tylko do odczytu ponownie sprawdza cele wszystkich dowiązań i przyczynę odrzucenia biblioteki. Nawet skrócenie łańcucha z 17 do 16 dowiązań oznacza błąd. Kontrola nie wymaga dodatkowego startu QEMU.

## Odmowy i błędy zapisu

`make check-installer-failures` (profil `partitions`, bez OVMF) uruchamia z ISO CLI cztery próby `--install` na tymczasowych obrazach sparse. Sprawdza odmowę zapisu na dysku z partycją oraz błędy zapisu wymuszone przez QEMU `blkdebug`: nagłówka podstawowej GPT, sektora rozruchowego FAT32 i drugiego klastra `BOOTX64.EFI` po sformatowaniu Ext2. Każda próba ma limit 300 s na polecenie instalatora i musi zakończyć się kodem 1. Po wyłączeniu maszyny test sprawdza stan obrazu. Osobne logi i parametry QEMU znajdziesz w `build/cli/partitions-installer-{partitioned,gpt,fat32,esp}.{log,json}`.

W tych próbach, w kreatorze z błędem GPT, przy instalacji z ISO desktopowego, w GUI i przy przerwaniu instalacji host porównuje rozmiar i SHA-256 całego sąsiedniego obrazu przed startem i po zamknięciu sesji QEMU. Sąsiadem jest `/dev/sdb` lub `/dev/sda`, gdy GUI instaluje na drugim dysku. Kontrola sąsiada nie haszuje zapisywalnego celu. Przy odmowie zapisu na dysku z partycją, anulowaniu i niezgodnym potwierdzeniu w GUI oraz weryfikacji przerwanej instalacji z ISO chronione są oba obrazy.

Po udanej sesji zmiana bajtu, skrócenie lub usunięcie obrazu przerywa test. Jeśli sesja już zakończyła się błędem (także po przekroczeniu limitu czasu), `checked_image_session` zachowuje pierwotny wyjątek i przez `add_note()` dołącza opis naruszenia z nazwą fazy, urządzeniem, nazwą obrazu i ścieżką logu QEMU.

## Przerwanie instalacji

`make check-installer-interruption` (Python 3.11+, profil `uefi`) buduje osobne ISO CLI w `build/cli-interruption/`. Każdy wariant używa nowego obrazu sparse i własnych zmiennych OVMF. Tylko testowy instalator obsługuje `SZPONTINSTALL_STOP`: po osiągnięciu wybranego punktu wypisuje linię `SZPONTINSTALL_TEST: <punkt>` i czeka. Host odczytuje konsolę przez `select` (limit 300 s) i po odebraniu pełnej linii zabija QEMU przez `SIGKILL`. To nagłe zakończenie maszyny, **nie symulacja utraty niezapisanych danych z pamięci podręcznej kontrolera**.

- `copy` — `COPY_HALF_DONE` po połowie wpisów manifestu. Test potwierdza nieczysty stan Ext2. Bez naprawy obrazu PID 1 ma zgłosić odmowę montowania do zapisu (`Read-only file system`). Przed rozruchem UEFI i po zakończeniu rescue host oblicza strumieniowo SHA-256 całej niedokończonej partycji root według granic GPT sprzed rozruchu. Zmiana sumy lub przedwczesny koniec obrazu w tym zakresie oznacza błąd.
- `before-commit` — `VERIFIED_UNMOUNTED_BEFORE_COMMIT` po weryfikacji i odmontowaniu Ext2. Host sprawdza obie kopie GPT, ESP, Ext2 (`e2fsck -fn`), pliki systemowe, `/etc/fstab` i brak `/etc/szpontinstall.commit`. Ponowna inspekcja z ISO ma wskazać możliwe, ale niedowiedzione przerwanie instalacji. PID 1 ma wskazać brak lub niepoprawność znacznika dla właściwego PARTUUID.
- `control` — bez zatrzymania. Po zatwierdzeniu, `poweroff` i kontroli obrazu PID 1 ma uruchomić `/bin/init` z `/dev/sdb2`, a `/` ma być zamontowany jako Ext2 `rw`.

Każdy obraz startuje przez OVMF bez ISO (40 s na powłokę). Po obu przerwaniach test wymaga rescue na ramfs, braku startu dyskowego init i montowań Ext2 oraz działającego `uname -s`. Po instalacji i po rozruchu porównuje SHA-256 sąsiedniego dysku, który zmienia pozycję z `sdb` na `sda`.

We wszystkich trzech wariantach host porównuje przed rozruchem UEFI i po zamknięciu gościa rozmiary obu obrazów oraz SHA-256 zakresów przed i za root na `sdb`, obejmujących obie kopie GPT, ESP i wolne miejsce. W wariancie `before-commit` montowanie i odmontowanie może zmienić metadane Ext2. Po zamknięciu gościa host ponownie wyodrębnia root i sprawdza czystość i strukturę Ext2, `/etc/fstab` oraz brak znacznika zatwierdzenia.

Tylko na przerwanym systemie między inspekcjami test wywołuje kolejno `--preflight`, `--install` i `--deploy` dla `/dev/sda`. Oba polecenia destrukcyjne otrzymują poprawne `--confirm-erase /dev/sdX`. Każde polecenie musi zakończyć się kodem 1 z przyczyną `existing partition nodes; installation requires a fresh disk`, zanim rozpocznie weryfikację źródła, zapis GPT, formatowanie, wdrażanie lub zapis znacznika. Preflight potwierdza brak zmian, a `--install` i `--deploy` zgłaszają `installation aborted; disk was not modified`. Po każdej odmowie test ponownie sprawdza brak montowań Ext2 i katalogu `/install`.

W tej samej sesji ISO, przed odmowami i po nich, test wykonuje `szpontinstall --verify --disk /dev/sdX`. Zgodność plików nie zastępuje znacznika zatwierdzenia. Oba wywołania muszą zwrócić kod 1 i wypisać po jednym z poniższych komunikatów:

```text
/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted.
Required files match the current ISO manifest.
```

Komunikat o błędzie zawartości, pominięciu porównania lub zatwierdzeniu instalacji oznacza błąd testu. Po każdym `--verify` test sprawdza brak montowań Ext2 i katalogu `/install`.

Każda odmowa musi zawierać dokładnie jedną wskazówkę `szpontinstall --inspect --disk /dev/sda`, zalecenie zabezpieczenia danych i możliwość wyboru innego pustego dysku. `--verify-all` wymaga zalecenia z inspekcji i oryginalnego ISO. Test hostowy uruchamia też wszystkie trzy tryby i kreator dla `/dev/sdb` z profilami CLI i desktop.

Po pierwszej parze `--inspect` i `--verify` oraz bezpośrednio po każdej z trzech odmów host porównuje rozmiary i SHA-256 obu obrazów (`/dev/sda` i `/dev/sdb`) z wartościami sprzed uruchomienia ISO. Rozbieżność przerywa test przed kolejnym poleceniem gościa, nawet przed kontrolą montowań. Błąd wskazuje pierwszą rundę diagnostyki lub konkretne polecenie, urządzenie i rodzaj zmiany. Po drugiej rundzie diagnostyki i wyłączeniu gościa host ponownie sprawdza SHA-256 obu obrazów. Scenariusz można odtworzyć przez `make check-installer-interruption` lub w ramach `make check-installer-m3`.

Przed rozruchem `before-commit` test ponownie uruchamia to samo ISO z oboma dyskami, bez kolejnej instalacji. `szpontinstall --verify-all --disk /dev/sda` musi zwrócić kod 1, `ESP: match` i `Ext2: mismatch`. Mimo pełnego porównania (`Verified: N/N entries`) i zgodności plików z manifestem brakuje znacznika. Test wymaga obu powyższych komunikatów i zalecenia wykonania kopii danych oraz sprawdzenia niezatwierdzonej instalacji Ext2 z oryginalnego ISO.

Końcowe `--inspect` musi nadal zgłaszać brak znacznika. Po obu poleceniach test wyklucza pozostawione montowanie Ext2 i katalog `/install`, a po wyłączeniu gościa porównuje SHA-256 obu dysków. Następnie ten sam obraz bez ISO musi przejść do rescue z powodu brakującego znacznika.

Po zamknięciu sesji UEFI w wariancie `before-commit` host ponownie wydobywa root do nowego pliku sparse według granic GPT sprzed rozruchu. Wymaga czystego superbloku (`s_state=1`), powodzenia `e2fsck -fn`, pierwotnego PARTUUID w `/etc/fstab` i dalszego braku `/etc/szpontinstall.commit`. Nie porównuje sumy całej partycji, ponieważ PID 1 przed odrzuceniem instalacji montuje root do zapisu i może zmienić metadane Ext2.

W `build/cli-interruption/` pozostają osobne pliki `.log` i `.json` dla instalacji (`partitions-installer-interruption-<wariant>`), diagnostyki (`partitions-installer-inspect-interrupted` i `partitions-installer-verify-all-interrupted`) i rozruchu (`uefi-4cpu-installer-interruption-<wariant>`).
