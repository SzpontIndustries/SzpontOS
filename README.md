# SzpontOS
> **SzpontOS** to pierwszy w pełni naszponcony, 64-bitowy system operacyjny pisany od zera zgodnie z myślą techniczną dr. hab. Igora "Makaljera" Grabowskiego, największego Szponciciela, twórcy i pioniera Szpontu.
> Projekt został całkowicie przyszponcony przy użyciu **Szpont Maszyny** Klaudiusz Kodiusz z Modelem Klaudiusz Fable 5.

<p align="center">
  <img src="artwork/szpont-detected.jpg" alt="Szpont Detected" width="450" />
</p>

<p align="center">
  <img src="https://img.shields.io/badge/OS-SzpontOS-blue.svg" alt="OS" />
  <img src="https://img.shields.io/badge/Arch-x86__64-green.svg" alt="Arch" />
  <img src="https://img.shields.io/badge/Bootloader-Limine%20v8-orange.svg" alt="Limine" />
  <img src="https://img.shields.io/badge/SMP-Up%20to%2064%20Cores-red.svg" alt="SMP" />
  <img src="https://img.shields.io/badge/Display-X.Org%20X11-informational.svg" alt="X11" />
  <img src="https://img.shields.io/badge/Desktop-Szpont%20Experience-blue.svg" alt="Szpont Experience" />
  <img src="https://img.shields.io/badge/3D%20Graphics-Mesa%203D%2025.x-yellowgreen.svg" alt="Mesa" />
  <img src="https://img.shields.io/badge/C%2B%2B%20Runtime-libstdc%2B%2B-blueviolet.svg" alt="libstdc++" />
  <img src="https://img.shields.io/badge/Szpont-Kwantowy-purple.svg" alt="Szpont" />
  <img src="https://img.shields.io/badge/Licencja-MIT-yellow.svg" alt="License" />
</p>

<p align="center">
  <img src="artwork/screenshot.png" alt="SzpontOS Szpont Experience Screenshot" width="780" />
</p>

---

## Funkcje i Naszponcona Architektura

SzpontOS łączy potęgę nowoczesnego jądra monolitycznego napisanego w standardzie **C17** i asemblerze x86_64 z kompletnym, graficznym środowiskiem użytkownika X11, akceleracją 3D oraz bogatym ekosystemem narzędzi:

### 1. Środowisko graficzne X11 i Szpont Experience

- **Ekran logowania** wyświetla konta systemowe i pozwala przełączyć się między jasnym i ciemnym motywem przed zalogowaniem. Po zamknięciu sesji pulpit wraca do logowania.
- **Pulpit** ma panel z zegarem, wyszukiwarkę aplikacji, dock oraz reparenting window manager X11. Klawisz `Super` otwiera aplikacje, `Super+←/→` przyciąga okno do boku, `Alt+Tab` przełącza między ostatnio używanymi oknami, a `Alt+F4` zamyka okno. Przeciągnięcie okna do górnej krawędzi je maksymalizuje. Prawy przycisk na ikonie docka zmienia stan przypięcia.
- **Aplikacje** obejmują Ustawienia, Edytor tekstu UTF-8, Kalkulator, menedżer plików Szponter, przeglądarkę obrazów, monitor systemu oraz terminal SzponTerm z PTY i obsługą kolorów ANSI.
- **SzpontUI** udostępnia jasny i ciemny motyw oraz skalowanie 100%, 125%, 150% i 200%. Własny motyw można zainstalować jako plik `~/.local/share/szpontui/themes/nazwa.ini` lub odpowiednik w `$XDG_DATA_HOME`. Skopiuj jeden z [motywów systemowych](userland/skeleton/usr/share/szpontui/themes), zmień nazwę, kolory, typografię i metryki, a następnie wybierz go w Ustawieniach. Nazwa pliku jest identyfikatorem motywu. Sekcje `Theme`, `Colors`, `Typography` i `Metrics` stanowią format w wersji 1.
- Ustawienia wyglądu są zapisywane w `~/.config/szpontos/appearance.conf` lub odpowiedniku w `$XDG_CONFIG_HOME`. W systemie uruchomionym z ISO zmiany pozostają dostępne do restartu. Zachowanie ich po restarcie wymaga zapisywalnego, trwałego katalogu domowego.

### 2. Podsystem DRM/KMS, Mesa 3D & Akceleracja OpenGL
- **Natywne Sterowniki Jądra DRM:** Węzeł główny `/dev/dri/card0` oraz render nodes `/dev/dri/renderD128` z obsługą dumb bufferów, mapowania mmap i autoryzacji PID.
- **PRIME dma-buf Buffer Sharing:** Bezpośrednie współdzielenie buforów graficznych pomiędzy procesami w pamięci zero-copy z użyciem gniazd uniksowych i deskryptorów `SCM_RIGHTS`.
- **Oficjalny Linux libdrm:** Oficjalna biblioteka `libdrm.so` (upstream freedesktop/mesa z driverami `libdrm_intel`, `libdrm_amdgpu`, `libdrm_nouveau`, `libdrm_radeon`) oraz implementacja `libgbm.so` (Generic Buffer Management) z backendem DRI.
- **Port Mesa 3D (25.x):** Pełny stos 3D z driverami Gallium (`crocus`, `virgl`, `softpipe`, `llvmpipe`), EGL (`libEGL.so`), OpenGL ES 2.0 (`libGLESv2.so`) oraz GBM (`libgbm.so`, `dri_gbm.so`).
- **Dema i Testy 3D:** Wirujące koła zębate `glxgears`, dynamiczny `gltriangle`, `mesadrmtest`, `drmtest` oraz kultowy terminalowy `donut`.

### 3. Wielordzeniowość (SMP — Symmetric Multiprocessing)
- **Obsługa do 64 Rdzeni CPU:** Równoległe planowanie procesów i wątków w trybie SMP.
- **ACPI & MADT:** Automatyczne wykrywanie topologii procesorów i konfiguracji kontrolerów APIC/IOAPIC z tablic BIOS/UEFI.
- **Niezależne Zegary LAPIC:** Każdy rdzeń procesora konfiguruje własny, lokalny timer APIC (1000 Hz) dla precyzyjnego wywłaszczania zadań.
- **IPI & Spinlocki:** Przerwania międzyprocesorowe (Inter-Processor Interrupts) oraz blokady wielordzeniowe gwarantujące spójność struktur jądra.
- **Per-CPU GS Segment:** Sprzętowy wskaźnik do struktury `cpu_t` przechowywany w rejestrze MSR `%gs:0`.

### 4. Środowisko C++ i GNU libstdc++-v3
- **Kompletny Runtime C++:** Port oficjalnej biblioteki **GNU libstdc++-v3** (`libstdc++.so`, `libstdc++.a`) skompilowany przeciwko sysroot SzpontOS.
- **Pełne Wsparcie Standardu C++17 i C++20:** RTTI (`typeid`, `dynamic_cast`), obsługa wyjątków (`try`, `catch`, `throw`), alokatory pamięci oraz standardowe kontenery i strumienie STL (`std::vector`, `std::string`, `std::map`, `std::cout`).
- **Cross-Kompilatory SzpontOS:** Zestaw wrapperów `szpontos-gcc` oraz `szpontos-g++` dla budowania aplikacji w C i C++.

### 5. Zaawansowany Podsystem Kompatybilności z Linuksem
- **epoll(7):** Kompletny mechanizm multipleksacji I/O ze wsparciem dla Level-Triggered (LT), Edge-Triggered (ET), `EPOLLONESHOT` oraz `EPOLLEXCLUSIVE`.
- **kqueue(2):** Klasyczny mechanizm subskrypcji zdarzeń wzorowany na FreeBSD (`EVFILT_READ`, `EVFILT_WRITE`).
- **eventfd(2):** 64-bitowy licznik i semafor jądra do asynchronicznej synchronizacji procesów.
- **timerfd(2):** Precyzyjne timery dostarczające powiadomienia czasowe poprzez deskryptory plików.
- **signalfd(4):** Odbieranie sygnałów uniksowych (`SIGINT`, `SIGCHLD`, etc.) bezpośrednio w pętli zdarzeń bez asynchronicznych handlerów.
- **inotify(7):** Subsystem powiadomień o zmianach w systemie plików (tworzenie, modyfikacja, kasowanie plików) zintegrowany z VFS.
- **Wirtualny System Plików sysfs:** Hierarchia `/sys` udostępniająca drzewo urządzeń, magistralę PCI oraz klasy DRM.
- **Zaawansowane Syscalle:** Atomowe `pipe2(2)`, `dup3(2)`, zmiana katalogu przez deskryptor `fchdir(2)`, grupy procesów (PGID/SID) i izolacja sesji terminalowych.

### 6. Sieć, Zdalny Dostęp i Bezpieczeństwo
- **Pakiet OpenSSH:** W pełni działający demon `sshd`, klient `ssh` oraz generator kluczy `ssh-keygen` — możliwość bezpośredniego logowania do SzpontOS z komputera-hosta!
- **Kryptografia i Bezpieczeństwo:** Port **OpenSSL** / **LibreSSL** (`libcrypto.so`, `libssl.so`).
- **Narzędzia Sieciowe:** Port biblioteki i narzędzia **cURL** (`libcurl.so`, `curl`), klient `git`, serwer WWW `httpd`, `ping`, `nc` (netcat), `ifconfig`, `host`.
- **Sterowniki Kart Sieciowych:** Natywne wsparcie dla **Intel E1000 (8254x)** oraz Realtek RTL8139, pełny stos TCP/IP z Berkeley Sockets.
- **Użytkownicy i Uprawnienia:** Baza kont `/etc/passwd` i `/etc/shadow`, polecenia `useradd`, `userdel`, `groupadd`, `su`, `id`, `whoami`.

### 7. Nowoczesny Podsystem Wejścia & USB
- **USB 3.0 (xHCI) & USB 2.0 (EHCI):** Sprzętowa inicjalizacja magistrali USB, slotów urządzeń, pierścieni transferowych i endpointów.
- **Sterownik USB HID:** Natywna obsługa klawiatur i myszy USB na współczesnym sprzęcie UEFI.
- **Kontroler i8042 PS/2:** Pełny sterownik klawiatury i myszy PS/2 ze wsparciem dla kółka przewijania (IntelliMouse / 4-bajtowe pakiety).
- **Podsystem evdev:** Zunifikowane węzły urządzeń `/dev/input/event*` oraz emulacja strumienia myszy `/dev/input/mice`.

### 8. Fundamenty Jądra i VFS
- **Higher-Half Kernel:** Baza jądra pod `0xffffffff80000000`, HHDM `0xffff800000000000+` z protokołem **Limine v8.x** (BIOS & UEFI).
- **Fast Syscalls:** Sprzętowe `syscall`/`sysretq` z zachowaniem konwencji System V AMD64 ABI (ponad 100 wywołań systemowych).
- **Pamięć i Paging:** 4-poziomowe stronicowanie z izolacją Ring 3, bezpieczny `usercopy` (zapobieganie atakom Ring 0), Copy-on-Write (`fork()`), dynamiczna sterta `brk()` i mapowania `mmap()`.
- **Systemy Plików:** Modularny VFS obsługujący `DevFS` (`/dev`), `ProcFS` (`/proc`), `SysFS` (`/sys`), `TmpFS` (`/tmp`, `/run`), `Initramfs` (USTAR) oraz `Ext2` z buforem blokowym (Buffer Cache z 256 kubełkami i polityką LRU).
- **In-Kernel Dynamic ELF Loader:** Automatyczne ładowanie i relokacja bibliotek współdzielonych `.so` pod przestrzenią `0x0000700000000000` oraz wsparcie dla `dlopen()` / `dlsym()`.
- **Moduły Jądra (.sko):** Ładowanie i usuwanie sterowników w czasie działania jądra (`insmod`, `lsmod`, `rmmod`).

[Plan modernizacji jądra](docs/modernizacja-jadra.md) opisuje instalację na dysku, akcelerację GPU i testy odbiorcze. [Wcześniejszy plan](docs/plan-jadra.md) dokumentuje prace nad trwałym `/home`.

---

## Skala Szpontu

Cały projekt uplasował się na zaszczytnym miejscu **"Szpont Kwantowy"** w oficjalnej Skali Szpontu:

<p align="center">
  <img src="artwork/szpont-scale.png" alt="Skala Szpontu" width="750" />
</p>

> **Diagnoza:** Poziom naszpocenia jądra osiągnął stan koherencji kwantowej. Wszystkie przerwania, wątki SMP, shadery Mesa 3D i pakiety sieciowe poruszają się po magistralach z maksymalną prędkością szpontu.

---

## Jak Naszponcić i Odpalić (Getting Started)

### Wymagania wstępne

- Kompilator: `x86_64-elf-gcc`, `x86_64-elf-ld`, `x86_64-elf-ar` (lub hostowy GCC na Linuxie)
- Asembler: `nasm`
- Generator ISO: `xorriso`
- Emulator: `qemu-system-x86_64` (wspiera KVM na Linuxie oraz Cocoa/Hypervisor na macOS)

#### Automatyczna konfiguracja na macOS:
```bash
./scripts/setup_macos.sh
```

#### Automatyczna konfiguracja na Linuxie (Ubuntu / Debian / Arch / Fedora / openSUSE / Alpine):
```bash
./scripts/setup_linux.sh
```

---

### Budowanie i Uruchamianie

Wszystkie komendy kompilacji i emulacji są zarządzane przez główny `Makefile`:

```bash
# 1. Zbuduj kompletny bootowalny obraz ISO ze wszystkimi bibliotekami
make iso

# 2. Uruchom SzpontOS z akceleracją Virtio-VGA (Zalecane dla X11 & Mesa 3D!)
make run-virtio

# 3. Uruchom w klasycznym oknie graficznym QEMU (standardowe VGA)
make run

# 4. Uruchom w trybie czystego USB 3.0 (xHCI, nowoczesne płyty główne UEFI bez PS/2)
make run-usb

# 5. Uruchom w trybie klasycznego sprzętu i8042 PS/2
make run-ps2

# 6. Uruchom w trybie tekstowym headless (konsola COM1 przekierowana do terminala)
make run-cli

# 7. Uruchom z aktywnym serwerem debugera GDB (port localhost:1234)
make debug

# 8. Wygeneruj bazę kompilacji compile_commands.json dla Clangd / IDE
make bear
```

### Instalacja CLI lub desktopu i pierwszy rozruch UEFI bez ISO

**Trwała instalacja graficzna w QEMU** (QEMU x86_64 z oknem i OVMF):

1. Uruchom `make run-installer-desktop`. Na ekranie logowania pełnego ISO
   wybierz **Install SzpontOS (F8)**. Z pulpitu live zamknij otwarte okna i wybierz
   w menu aplikacji **SzpontOS Installer → Sign out and continue**.
2. Wybierz dysk i profil **Desktop**. Aby ponownie zainstalować system na
   dysku z partycjami, po zabezpieczeniu danych zaznacz **Replace existing partitions**.
   Kliknij **Review installation**, sprawdź plan GPT, wpisz dokładną ścieżkę
   wybranego dysku (np. `/dev/sda`) i kliknij **Erase and install**.
   **Instalacja usuwa dane z całego wybranego dysku, w tym z `/home`.**
3. Po **Installation verified** i **Cleanup: OK** wybierz **Power off**.
4. `make run-installed-desktop` uruchamia ten sam dysk bez ISO. Zaloguj się
   jako `szpont`, zapisz dokument w SzpontEdit w `/home/szpont/Documents/`,
   wyloguj się (Alt+Q), wyłącz system i ponownie uruchom ten sam cel.

Obraz `system.raw`, prywatny OVMF i logi COM1 trafiają do osobnego katalogu
`installer-uefi-desktop/` (zmiana: `DESKTOP_INSTALLER_DIR=...` przy obu celach).
`make check-persistent-desktop` wykonuje ten scenariusz klawiaturą QMP na
nowym obrazie w `build/persistent-desktop-*/`, zachowując logi i zrzuty ekranu.
Między rozruchami z dysku test ponownie otwiera instalator z ISO (F8).
Wymaga odmowy z powodu istniejących partycji i porównuje rozmiar oraz pełny
SHA-256 `system.raw` po odmowie i po wyłączeniu. Po zwykłym restarcie test
odkłada prywatny NVRAM i sprawdza, czy launcher odmawia startu bez ISO
bez tworzenia plików ani zmiany dysku. Następnie start z ISO odtwarza NVRAM
z szablonu, a test powtarza kontrolę odmowy w GUI. Ostatni rozruch bez ISO
sprawdza pierwotny PARTUUID, logowanie i treść dokumentu wraz z metadanymi
`1000:1000`, `0600`, bez ponownego zapisu.
Zobacz [przebieg testu Desktop](docs/testy-instalatora.md#test-produkcyjnego-launchera-desktop).

[Fragmenty logów z instalacji graficznej i dwóch rozruchów](docs/uefi-desktop.serial.log).

**Trwała instalacja CLI w QEMU** (wymaga QEMU x86_64 i OVMF):

1. Na hoście wykonaj `make run-installer`. W konsoli live wpisz
   `szpontinstall --interactive`. Wybierz dysk `1` i profil CLI `1`.
   Sprawdź plan i potwierdź wymazanie dysku, wpisując `/dev/sda`.
2. Po `Installation complete` wpisz `poweroff`. Na hoście wykonaj
   `make run-installed`, aby uruchomić ten sam dysk bez ISO.
3. W gościu wpisz `echo test > /home/szpont/proba`, potem `poweroff`.
   Po kolejnym `make run-installed` sprawdź `cat /home/szpont/proba`.

Katalog `installer-uefi/` przetrwa `make clean`. Launcher live tworzy tylko
brakujące pliki: rzadki obraz RAW `system.raw` (12 GiB) i prywatny `OVMF_VARS.fd`.
Logi COM1 dopisuje do `installer.serial.log` lub `installed.serial.log`.
Pominięcie `INSTALLER_DIR` (CLI) lub `DESKTOP_INSTALLER_DIR` (Desktop) wybiera
domyślnie odpowiednio `installer-uefi/` lub `installer-uefi-desktop/`.
Jawne `INSTALLER_DIR=` lub `DESKTOP_INSTALLER_DIR=` powoduje błąd zarówno
przy starcie live, jak i z dysku. Aby użyć bieżącego katalogu, podaj jawnie
`INSTALLER_DIR=.` lub `DESKTOP_INSTALLER_DIR=.`. Przy obu uruchomieniach
podaj tę samą ścieżkę, np. `make run-installer 'INSTALLER_DIR=Moja maszyna'`
i `make run-installed 'INSTALLER_DIR=Moja maszyna'`.

`make check-persistent-cli` automatyzuje instalację, start z dysku, powrót
do instalatora live i restart bez ISO z zachowanym NVRAM na jednej maszynie
w osobnym `build/cli/persistent-cli-*/`. W odróżnieniu od kwalifikacji
`UefiGuest` używa poleceń QEMU z `run-installer` i `run-installed` (2 vCPU)
także dla sesji live. Po inspekcji i każdej odmowie ponownej instalacji
porównuje rozmiar i SHA-256 `system.raw`. Następnie po wyłączeniu QEMU
odkłada prywatny NVRAM jako `OVMF_VARS.before-recovery.fd` i sprawdza,
że tryb installed odmawia startu bez tworzenia plików. Tryb live odtwarza
NVRAM z szablonu i rozpoznaje instalację bez zmiany dysku. Ostatni start
bez ISO potwierdza pierwotny PARTUUID root Ext2 i dokładną treść obu
znaczników w `/home/szpont` oraz `/etc`.
[Przebieg i logi](docs/testy-instalatora.md#test-produkcyjnego-launchera-cli).

Oba testy `check-persistent-*` wypisują ścieżkę do własnego katalogu obok ISO
i blokują go na cały przebieg. Po udanym zamknięciu ostatniego gościa usuwają
`system.raw`, `OVMF_VARS.fd` oraz `OVMF_VARS.before-recovery.fd`.
Logi, zrzuty ekranu i pozostałe dowody
zostają. Po błędzie lub przerwaniu test zachowuje również obrazy i ponownie
podaje ścieżkę. Aby zachować obrazy także po sukcesie, uruchom skrypt
z [opcją `--keep-images`](docs/testy-instalatora.md#artefakty-kwalifikacji-cli-i-desktop).

**Gdy rozruch bez ISO się nie powiedzie:** jeśli brakuje katalogu, dysku lub
prywatnego NVRAM, launcher wskazuje brakującą ścieżkę i podaje polecenie live
dla tej samej maszyny, np. `make run-installer 'INSTALLER_DIR=Moja maszyna'`
lub `make run-installer-desktop 'DESKTOP_INSTALLER_DIR=Mój pulpit'`.
Przy odmowie nie uruchamia QEMU, nie tworzy katalogu ani plików i nie zmienia
obrazów ani logów.

- Jeśli katalog nie istnieje, sprawdź ścieżkę. Dla nowej maszyny użyj podanego polecenia.
- Jeśli w katalogu brakuje `system.raw`, **najpierw sprawdź katalog i kopię
  zapasową**. Tryb live utworzy pusty dysk, nie odzyska poprzedniej instalacji.
- Jeśli brakuje `OVMF_VARS.fd`, przywróć go z kopii lub użyj trybu live,
  aby utworzyć nowy NVRAM z szablonu `OVMF_VARS`.

Po naprawie ponów `make run-installed` lub `make run-installed-desktop`
z tym samym katalogiem.

`OVMF_CODE` (kod firmware) i `OVMF_VARS` (szablon NVRAM) muszą wskazywać dwa
odrębne, czytelne i niepuste pliki. Identyczna zawartość jest dozwolona, ale
ta sama ścieżka lub dowiązanie symboliczne albo twarde do tego samego pliku
nie spełnia tego warunku.

Autodetekcja sprawdza strukturę deskryptora JSON przed oceną zgodności z Q35
i sprawdzeniem plików. Deskryptor, `mapping`, `mapping.executable` oraz
`mapping.nvram-template` muszą być obiektami. `targets` to lista obiektów
z tekstowym polem `architecture`. Pola `interface-types`, `features` i `machines`
muszą być listami ciągów znaków, a `device` i `format` ciągami znaków.
Pominięcie `features` oznacza pustą listę, `machines` domyślnie dopuszcza
wszystkie maszyny, a `device` i `format` mają wartości domyślne `flash` i `raw`.
Błąd nawet po pasującym wpisie dyskwalifikuje cały deskryptor. Autodetekcja
przechodzi wtedy do kolejnego pliku w kolejności leksykograficznej. Jeśli nie
znajdzie poprawnej pary, podaje nazwę pliku i ścieżkę błędnego pola, np.
`targets[1].machines[0]`.

Dla `x86_64` wzorzec glob z `machines` musi pasować do całej nazwy `q35`
lub do nazwy maszyny, na którą wskazuje ten alias w wybranym QEMU. Wzorce
`*`, `pc-*`, `q35` i `pc-q35-*` nie wymagają uruchamiania QEMU. W razie
potrzeby autodetekcja wywołuje `QEMU -machine help` najwyżej raz (limit 5 s).
Jeśli alias wskazuje na `pc-q35-9.2`, wzorzec `pc-q35-8.*` nie pasuje, nawet
gdy QEMU obsługuje też wersję 8.1. Jeśli nie uda się ustalić celu aliasu,
autodetekcja pomija niepotwierdzone wzorce i szuka dalej. Jawna para
`OVMF_CODE` i `OVMF_VARS` ma pierwszeństwo i pomija autodetekcję.

Autodetekcja wymaga niepustych ścieżek bezwzględnych w obu polach deskryptora
QEMU: `mapping.executable.filename` i `mapping.nvram-template.filename`.
Pomija błędne wpisy, nawet jeśli wskazane pliki istnieją w katalogu roboczym,
i szuka kolejnej poprawnej pary. Jeśli jej nie znajdzie, komunikat wskazuje
wadliwy deskryptor i rolę pliku (`OVMF_CODE` lub `OVMF_VARS`).
Przy ręcznym ustawieniu obu zmiennych ścieżki względne są interpretowane od
katalogu roboczego. Launcher nie zastępuje błędnej pary przez autodetekcję.

W CLI i Desktop, zarówno w trybie live, jak i przy rozruchu bez ISO, launcher
sprawdza parę przed przygotowaniem trwałej maszyny. W razie błędu nie uruchamia
QEMU ani nie tworzy i nie modyfikuje dysku, prywatnego NVRAM ani obu logów.
Po poprawieniu konfiguracji wystarczy ponowić polecenie.

W trybie live CLI i Desktop obraz ISO musi być czytelnym, niepustym zwykłym
plikiem odrębnym od `OVMF_CODE` i `OVMF_VARS`. Wszystkie trzy wejścia muszą
wskazywać różne pliki, także po uwzględnieniu dowiązań symbolicznych i twardych.
Jeśli ISO jest puste lub wskazuje na plik firmware, launcher podaje ścieżkę ISO,
a przy kolizji także nazwę i ścieżkę wejścia OVMF. Kończy pracę przed uruchomieniem
QEMU, bez tworzenia ani modyfikowania dysku, NVRAM i obu logów. Wskaż odrębny
obraz instalacyjny i ponów polecenie w tym samym katalogu maszyny. Rozruch
z dysku nie wymaga ISO.

[Fragmenty logów z instalacji i ponownych rozruchów](docs/uefi-cli.serial.log).

**Katalog instalacji CLI i Desktop:** dla każdej maszyny wybierz osobny,
prywatny katalog bez dowiązania symbolicznego. Przed przygotowaniem plików
launcher blokuje katalog przez `flock`. Drugi start (live lub z dysku, CLI
lub Desktop) dla tego samego katalogu, nawet pod inną ścieżką, kończy się
od razu komunikatem `Installation directory already in use` bez zmian w plikach.
Po zakończeniu QEMU lub błędzie przygotowania blokada znika automatycznie.
Nie trzeba usuwać żadnych plików. Maszyny z różnymi `INSTALLER_DIR` mogą
działać równocześnie, jeśli wskazują na odrębne katalogi.

Launcher przekazuje QEMU bezwzględne ścieżki do dysku, prywatnego NVRAM,
kodu OVMF, ISO i logów szeregowych. Dzięki temu `file:vm` oznacza lokalny
katalog o tej nazwie, a nie protokół `file:` i sąsiedni katalog `vm`.
Ścieżki mogą zawierać spacje i przecinki. Launcher zachowuje `..`, aby po
przejściu przez pośrednie dowiązanie symboliczne QEMU otworzyło ten sam
plik, który sprawdził launcher.

`system.raw`, `OVMF_VARS.fd` i oba logi muszą być
odrębnymi zwykłymi plikami bez dowiązań symbolicznych ani dodatkowych dowiązań
twardych. Żaden z nich nie może być obrazem ISO, plikiem `OVMF_CODE` ani
szablonem `OVMF_VARS`. Launcher sprawdza również nieaktywny log przed
utworzeniem brakujących obrazów. Prywatny `OVMF_VARS.fd` musi mieć taki sam
rozmiar jak szablon. Istniejący `system.raw` może być większy niż 12 GiB,
ale musi mieć co najmniej 12 GiB i rozmiar podzielny przez 512 bajtów.
Jeśli rozmiar jest nieprawidłowy, launcher przerywa start bez zmian w plikach.
Przed przywróceniem obrazu sprawdź kopię zapasową.

| Polecenie na hoście | Obraz ISO | Dostępne profile instalacji |
| --- | --- | --- |
| `make iso-cli` | `build/cli/szpontos.iso` | tylko `cli` |
| `make iso` | `build/szpontos.iso` | `cli` i `desktop` |

Uruchom wybrane ISO z podłączonym pustym dyskiem (co najmniej 8706 MiB).
W systemie live wybierz jedną z metod:

- **Kreator terminalowy** (oba ISO): jako root uruchom `szpontinstall --interactive`.
  Wybierz dysk i profil, sprawdź plan i potwierdź instalację pełną ścieżką dysku.
- **Instalator graficzny** (pełne ISO): wybierz **Install SzpontOS (F8)** na
  ekranie logowania live. Aby zamiast tego odczytać kod wyjścia w terminalu
  X11, jako root wykonaj całą linię:

  ```sh
  /usr/bin/szpontinstall-gui; echo $?
  ```

  Wybierz dysk i profil (domyślnie desktop). **Review installation** lub Enter
  sprawdza plan bez zapisu. **Replace existing partitions** pozwala zastąpić
  istniejące, niezamontowane partycje GPT lub podstawowe MBR. Aby rozpocząć
  instalację, wpisz pełną ścieżkę dysku i kliknij **Erase and install** lub naciśnij Enter.
  Na ekranie potwierdzenia Esc wraca do wyboru, kasuje wpis i unieważnia plan.
  Na ekranie wyboru, podczas sprawdzania i na ekranie wyniku Esc zamyka okno.
  **Podczas zapisu kreator uruchomiony przez F8 pozostaje na ekranie.**
  W trybie okienkowym Esc zamyka okno, ale proces roboczy kontynuuje instalację.
  Przy starcie przez F8 poczekaj na wynik na ekranie logowania. Przy starcie
  z terminala pozostaw go otwarty. Powłoka poczeka na zakończenie instalatora
  i natychmiast wypisze kod tej próby:

  - `0` — instalacja zweryfikowana. Możesz wykonać `poweroff`.
  - `1` — anulowanie, odmowa, błąd lub wynik niepotwierdzony.

  Kolejne próby dopisują wpisy do `/var/log/szpontinstall-gui.log`.
  Sam wpis `Installation verified` nie wystarcza do wyłączenia komputera:
  może pochodzić z wcześniejszej próby lub poprzedzać utratę wyniku (`Worker lost`).
  Po błędzie lub utracie wyniku nie ponawiaj zapisu. Upewnij się, że proces
  roboczy zakończył pracę, sprawdź stan sprzątania i ustal dysk przez
  `szpontinstall --list`. Z tego samego ISO wykonaj inspekcję tylko do odczytu
  `szpontinstall --inspect --disk /dev/sdX`, podstawiając właściwy cały dysk.

#### Instalacja poleceniami bez kreatora

Poniższy przykład instaluje **desktop z pełnego ISO**. Aby zainstalować CLI,
pomiń `--profile desktop` we wszystkich poleceniach (domyślny profil to `cli`).
Jako root wykonaj `szpontinstall --list`, porównaj model i rozmiar dysku,
a następnie zastąp `/dev/sdX` ścieżką **całego dysku**, nie partycji.
Sprawdź źródło, plan GPT i gotowość do instalacji bez zapisu:

```sh
szpontinstall --verify-source --profile desktop
szpontinstall --dry-run --disk /dev/sdX
szpontinstall --preflight --disk /dev/sdX --profile desktop
```

Kontynuuj tylko po komunikacie `Installation ready.` i po zabezpieczeniu danych.
Wynik sprawdzenia nie oznacza, że dysk jest pusty.

**Uwaga: instalacja niszczy dane na wybranym dysku. Obie ścieżki muszą być identyczne.**

```sh
szpontinstall --install --disk /dev/sdX --profile desktop --confirm-erase /dev/sdX
```

Po `Installation complete.` wykonaj `poweroff`, odłącz ISO i uruchom dysk w trybie
UEFI. Poleceniem `mount` sprawdź, czy `/` jest na Ext2 w trybie `rw`.

Przy późniejszej kontroli z tego samego ISO wybierz profil instalacji. Przykłady dla `/dev/sda`:

- `szpontinstall --verify --disk /dev/sda` → `Verification passed: /dev/sda, profile cli, Ext2 only. Desktop-only files were not checked.` Zgodność dotyczy tylko Ext2 w zakresie CLI. Pliki wyłącznie desktopowe i ESP pozostają poza kontrolą.
- `szpontinstall --verify-all --disk /dev/sda --profile desktop` → `Verification passed: /dev/sda, profile desktop, ESP and Ext2 match.` Z pełnego ISO potwierdzono zgodność ESP oraz plików Ext2 wymaganych przez profil desktop.

Zgodność z manifestem nie gwarantuje rozruchu UEFI. Sprawdź go bez ISO.

### Diagnostyka trzech rozruchów CLI

**Szybkie testy na hoście, bez QEMU i OVMF.** Wybierz pojedynczy test lub cały
zestaw hostowy. Test obrazu Ext2 wymaga Pythona 3 oraz `mke2fs`, `debugfs`
i `e2fsck` z e2fsprogs. Nie wymaga montowania obrazu ani uprawnień roota.

```sh
make check-homecheck-host          # zapis i odzyskiwanie UTF-8 w programie homecheck
make check-installer-cli-ext2-host # trzy stany plików na tymczasowym obrazie Ext2
make check-installer-m3-host       # zestaw hostowy M3, w tym oba testy powyżej
```

**Samodzielny test trzech rozruchów CLI** wymaga QEMU i OVMF. Z katalogu głównego repozytorium uruchom:

```sh
make check-uefi-tools
make check-installer-uefi
```

Gość instaluje system z ISO CLI. Po kontroli obrazu na hoście i inspekcji z ISO
test wykonuje trzy zimne rozruchy. W `build/cli/` zapisuje logi konsoli (`.log`)
i parametry QEMU (`.json`) dla każdej sesji. Nie generuje `m3-report.json`.

**Pełna kwalifikacja M3** obejmuje te same kontrole trwałości w etapie `uefi`,
a także m.in. scenariusze rescue, utraty zasilania i przerwania instalacji:

```sh
make check-installer-m3
```

W obu testach ten sam zainstalowany dysk startuje trzy razy bez ISO.
Tylko w `second` dodatkowy `spare.img` zajmuje `/dev/sda`. Zmiana nazwy
dysku jest oczekiwana; `root=PARTUUID=…` musi pozostać ten sam.

| Faza | Partycja `/` | Polecenie gościa | Log konsoli na hoście |
|---|---|---|---|
| `first` | `/dev/sda2` | `homecheck create` | `build/cli/uefi-1cpu-installer-first.log` |
| `second` | `/dev/sdb2` | `homecheck update` | `build/cli/uefi-4cpu-installer-second.log` |
| `third` | `/dev/sda2` | `homecheck verify-updated` | `build/cli/uefi-1cpu-installer-third.log` |

W logu szukaj `[BOOT] Starting /bin/init from /dev/sda2 as PID 1`
(w `second`: `/dev/sdb2`), montowania `/` jako `type ext2 (rw)` i linii
`HOMECHECK_PASS uid=1000 gid=1000`. Po każdym `poweroff` host dodatkowo
sprawdza Ext2. Tylko pełna kwalifikacja CLI wypisuje `PASS M3` lub, przy błędzie etapu,
`FAIL M3`. Zobacz sekcję `Logs` i raport `build/cli/m3-report.json`.

**Co ma przetrwać restart?** `first` tworzy oba pliki, `second` sprawdza
poprzednią treść i atomowo zastępuje pliki, a `third` tylko je odczytuje.
Każde `\n` oznacza jeden bajt LF, także na końcu pliku.

| Plik w systemie gościa | Po `first` | Po `second` i `third` |
|---|---|---|
| `/home/szpont/Documents/cli-check.txt` | `Zażółć gęślą jaźń\nWersja 1\n` | `Zażółć gęślą jaźń\nSzpontOS\n` |
| `/home/szpont/.config/szpontos/appearance.conf` | `theme=light\nscale=125\nwallpaper=\ntaskbar_align=center\n` | `theme=dark\nscale=150\nwallpaper=\ntaskbar_align=right\n` |

**Jak odczytać błąd hosta?** Zacznij od fazy i ścieżki w komunikacie.

- `first differing byte offset` liczy bajty pliku od zera, nie znaki UTF-8.
  Zamiana `ż` na `ź` daje offset `3` mimo identycznych długości `expected` i
  `actual`. Przy zgodnym początku offset wskazuje pierwszy brakujący lub
  nadmiarowy bajt. Obie wersje dokumentu są równie długie: `Wersja 1` po
  aktualizacji oznacza, że zachował się szkic.
- `persistent bytes` dla `appearance.conf` z offsetem `6` wskazuje początek
  wartości `theme`. Jeśli po poprawnym `second` w `third` wrócił `light`
  zamiast `dark`, ustawienia się cofnęły.
- `persistent metadata` lub `expected regular 0600 1000:1000` oznacza błąd
  typu, trybu lub właściciela. Oba pliki muszą być zwykłe, z jednym dowiązaniem
  (`Links: 1`). Numer inode każdego pliku musi zmienić się w `second`
  i pozostać taki sam w `third`.
- `cli-check.txt.new` w `Documents` lub `.szpont-XXXXXX` w katalogu ustawień
  po wyłączeniu wskazuje na niedokończony zapis lub sprzątanie. Osobny test
  celowo zostawia `.recover-zażółć.new` w `first` (`HOMECHECK_INTERRUPTED phase=utf8-crash`);
  w `second` oczekuj `HOMECHECK_PASS phase=utf8-recover`.

Szczegóły: [kontrakt trzech rozruchów CLI](docs/testy-instalatora.md#trzy-rozruchy-cli-i-atomowa-aktualizacja-ustawień-oraz-dokumentu-utf-8),
[kwalifikacja M3](docs/testy-instalatora.md#kwalifikacja-m3) i [raport i artefakty](docs/testy-instalatora.md#raport-i-artefakty).

### Diagnostyka trwałości zainstalowanego desktopu

Po instalacji desktopu wykonaj na hoście szybki test rozruchu i zapisu:

```sh
make check-installer-desktop-boot
```

Ten test odpowiada opcji `--desktop-boot`: trzy razy uruchamia zainstalowany dysk
bez ISO i loguje użytkownika do pulpitu. W pierwszym rozruchu zapisuje
znacznik w `/home/szpont`, wykonuje `sync` i wyłącza system; w drugim i trzecim odczytuje
ten sam plik i porównuje jego treść, rozmiar oraz końcowy znak nowej linii.

Pełna kwalifikacja z logowaniem do desktopu i scenariuszem SzpontEdit wymaga:

```sh
make check-installer-desktop-three-boots
```

To alias `make check-installer-desktop-uefi` (`--desktop`). Oczekuj poprawnego PARTUUID, komunikatów PID 1 o
montowaniu `/dev/sda2` jako `/` w trybie `rw`, gotowości `szpontlogin` oraz
`[SzpontEdit] Editor ready` i `Document opened`. Druga sesja sprawdza i skraca
`/home/szpont/desktop-check.txt`. Trzecia sprawdza skróconą treść i pliki kontrolne
z pierwszej sesji. Zapis w systemie live
uruchomionym z ISO jest dostępny tylko do restartu i nie jest trwały bez
zapisywalnego katalogu `/home`.

Log instalacji znajduje się w `build/partitions-installer-desktop.log`, a logi
rozruchów, konfiguracje QEMU i zrzuty ekranu w `build/desktop-uefi-*`.
Po komunikacie `SzpontOS UEFI rescue:` odczytaj wcześniejszy komunikat `[BOOT]`,
zwłaszcza `Root device for PARTUUID=... not found`, `Ambiguous root PARTUUID`
albo `Cannot mount ...`; z tego samego ISO sprawdź cały dysk poleceniem
`szpontinstall --inspect --disk /dev/sdX`, usuń niejednoznaczny dysk lub napraw
`fstab` i ponów próbę. Jeśli po restarcie brakuje
`/home/szpont/desktop-check.txt`, zachowaj logi, sprawdź instalację z tym samym
ISO i użyj instrukcji odzyskiwania; nie twórz pliku ani znacznika ręcznie.

Szczegółowe kryteria obu testów opisują [testy instalatora](docs/testy-instalatora.md),
a procedurę inspekcji, rescue i odzyskiwania — [instrukcja instalacji](docs/instalacja.md).

Szczegóły: [instalacja z ISO i generowanie obrazu na hoście](docs/instalacja.md).
W ramach [testów QEMU/OVMF](docs/testy-instalatora.md) uruchom na hoście
`make check-installer-m3` dla kwalifikacji CLI, `make check-installer-desktop-uefi`
dla desktopu lub `make check-installer-cli-from-desktop` dla CLI z pełnego ISO.
`make check-installer-gui-uefi` instaluje oba profile przez kreator SzpontUI
i przed pierwszym rozruchem każdego dysku dwukrotnie sprawdza ESP i Ext2
poleceniem `--verify-all` z pełnego ISO z manifestem danego profilu.
Podczas dwóch rozruchów bez ISO sprawdza powłokę CLI bez X11 oraz ekran
logowania desktopu i trwałość pliku w `/home/szpont` po ponownym rozruchu.

`make check-installer-power-loss` uruchamia kopię sparse instalacji bez ISO.
Po zapisie pliku i potwierdzeniu zakończenia `sync` na konsoli szeregowej test
zabija QEMU przez `SIGKILL` i uruchamia tę samą kopię bez naprawy. Czysty Ext2
musi wystartować z dysku, a nieczysty — przejść do rescue po odmowie montowania
do zapisu. W obu przypadkach test porównuje pełną zawartość pliku.

---

### Dostęp Sieciowy z Komputera-Hosta (Port Forwarding)

Skrypt uruchomieniowy QEMU automatycznie konfiguruje przekierowanie portów:

- **SSH (OpenSSH):** Dostępne na porcie `localhost:2222` (lub kolejnym wolnym):
  ```bash
  ssh -p 2222 root@localhost
  ```
- **HTTP (Wbudowany serwer WWW):** Dostępny w przeglądarce pod adresem:
  ```
  http://localhost:8080/
  ```

---

## Struktura Katalogów

```
SzpontOS/
├── kernel/                      # Wyższe-Pół (Higher-Half) Jądro Systemu
│   ├── arch/x86_64/             # Inicjalizacja CPU: GDT, IDT, PIC, PIT, ISR, Syscall entry
│   ├── include/                 # Wewnętrzne nagłówki jądra (HAL, FS, MM, NET, SCHED)
│   │   └── uapi/                # Czyste nagłówki interfejsu jądro-użytkownik (UAPI)
│   └── src/                     # Implementacja jądra:
│       ├── drivers/             # DRM, FB, UART, USB (xHCI/EHCI/HID), PS/2, E1000, PCI, PTY, Evdev
│       ├── fs/                  # VFS, DevFS, ProcFS, SysFS, Ext2, TmpFS, Epoll, Eventfd, Inotify, ELF
│       ├── kernel/              # SMP bootstrap, IPI, LAPIC timer, kqueue
│       ├── mm/                  # PMM (bitmapa), VMM (4-level paging), Slab/Buddy, Usercopy
│       ├── net/                 # Stos TCP/IP, Ethernet, ARP, IPv4, ICMP, UDP, Berkeley Sockets
│       ├── sched/               # Wywłaszczający scheduler SMP, wątki, procesy, futex
│       └── syscall/             # Ponad 100 wywołań systemowych POSIX
│
├── libc/                        # Freestanding C Standard Library (libc.a, libc.so, libm.so, libdl.a)
│   ├── include/                 # 100% zgodne ze standardem POSIX / C17 / BSD nagłówki
│   └── src/                     # Implementacja stdio, stdlib, string, pthread, sockets, dlfcn, time
│
├── third_party/                 # Przeportowane pakiety open-source wkomponowane w sysroot
│   ├── libdrm/                  # Oficjalny podmoduł Linux libdrm (libdrm.so, akceleracja intel/amd/nouveau/radeon)
│   ├── xorg/                    # Oficjalny serwer X.Org X11 z obsługą DRM/KMS i XKB
│   ├── mesa/                    # Mesa 3D (25.x): sterowniki Gallium, EGL, GLESv2, DRI3
│   ├── libstdc++/               # GNU C++ Standard Library runtime (libstdc++.so, libstdc++.a)
│   ├── openssh/                 # Pakiet OpenSSH (sshd, ssh, ssh-keygen)
│   ├── curl/                    # Biblioteka libcurl i narzędzie wiersza poleceń curl
│   ├── zsh/                     # Zaawansowana powłoka Z shell (/bin/zsh)
│   ├── nano/                    # Edytor tekstu GNU nano (/bin/nano)
│   ├── fastfetch/               # Narzędzie informacji o systemie (/bin/fastfetch)
│   ├── file/                    # Narzędzie libmagic i identyfikacja typów plików (/bin/file)
│   ├── ncurses/                 # Biblioteka konsolowa TUI (libncurses.a)
│   ├── zlib/                    # Biblioteka kompresji danych (libz.so)
│   ├── pixman/                  # Biblioteka operacji na pikselach (libpixman-1.so)
│   └── libX11/, libxcb/, ...    # Zestaw bibliotek klienckich X11 (libX11, libXext, libXrandr...)
│
├── userland/                    # Programy przestrzeni użytkownika
│   ├── init/                    # Proces PID 1 (zarządzanie rozruchem i demonami)
│   ├── sh/                      # Interaktywny shell Unixowy z historią i autouzupełnianiem
│   ├── bin/                     # Zestaw ponad 80 narzędzi i dem:
│   │                            # startx, szpontdesktop, szponterm, szpontlogin, glxgears, gltriangle,
│   │                            # donut, fastfetch, top, ping, ifconfig, httpd, ssh, curl, git, cpptest,
│   │                            # timerfdtest, signalfdtest, epolltest, kqueuetest, inotifytest, ...
│   └── skeleton/                # Statyczna struktura katalogów rootfs (/etc, /root, /home, /var...)
│
├── artwork/                     # Oficjalne grafiki, zrzuty ekranu i Skala Szpontu
├── scripts/                     # Skrypty instalacji, budowania obrazów, libstdc++ i launchery QEMU
├── limine.conf                  # Konfiguracja wieloarchitekturalnego bootloadera Limine
└── Makefile                     # Główny, równoległy system kompilacji DAG
```

---

## Przykładowe komendy w SzpontOS

Po uruchomieniu systemu w interaktywnej powłoce `/bin/sh` możesz przetestować nowe możliwości systemu:

### Dyski i partycje w systemie live

`szpontinstall --list` pokazuje dyski i partycje. Po nieudanym rozruchu uruchom
ISO i sprawdź metadane bez zapisu: `szpontinstall --inspect --disk /dev/sdX`.
[Instrukcja odzyskiwania](docs/instalacja.md#odzyskiwanie-po-nieudanym-rozruchu-lub-przerwaniu-instalacji)
wyjaśnia wyniki inspekcji oraz sposób sprawdzenia plików systemu i ESP.

### Środowisko Graficzne i Grafika 3D
```bash
# Uruchom pełne środowisko graficzne X11 ze Szpont Experience i SzponTerm:
startx

# Wewnątrz sesji graficznej (lub w terminalu) przetestuj akcelerację 3D:
glxgears          # Klasyczne wirujące koła zębate OpenGL
gltriangle        # Kolorowy trójkąt renderowany przez Mesa 3D
mesadrmtest       # Test bezpośredniego renderowania DRM/KMS
drmtest           # Diagnostyka węzłów /dev/dri/card0 i dumb bufferów
donut             # Kultowy pączek 3D obracający się w konsoli ASCII
```

### Diagnostyka i Podsystemy Kompatybilności
```bash
# Informacje o systemie i sprzęcie:
fastfetch
top               # Dynamiczny monitor procesów i obciążenia CPU
lspci             # Wykaz wykrytych urządzeń PCI (VGA, NIC, USB, pamięć masowa)
lsusb             # Wykryte kontrolery xHCI/EHCI oraz urządzenia USB HID
free              # Stan pamięci fizycznej PMM i sterty jądra
df                # Wykorzystanie zamontowanych systemów plików (Ext2, TmpFS)
dmesg             # Bufor logów startowych jądra

# Testy nowych mechanizmów Linuksa i C++:
cpptest           # Weryfikacja środowiska uruchomieniowego GNU libstdc++-v3
timerfdtest       # Test zegarów odliczających czas przez deskryptory plików
signalfdtest      # Test asynchronicznej obsługi sygnałów w pętli zdarzeń
epolltest         # Test multipleksacji I/O subsystemu epoll(7)
eventfdtest       # Test semaforów eventfd(2)
inotifytest       # Monitorowanie zdarzeń systemu plików w locie
```

### Sieć, Narzędzia i Zdalne Połączenie
```bash
# Sprawdź interfejsy i przetestuj łączność:
ifconfig
ping 10.0.2.2

# Uruchom wbudowany serwer HTTP:
httpd

# Pobierz stronę za pomocą cURL:
curl http://10.0.2.2:8080/

# Sprawdź repozytorium przez Git:
git status

# Zaloguj się przez SSH ze swojego komputera-hosta:
# (W osobnym oknie terminala na macOS/Linuxie)
ssh -p 2222 root@localhost
```

### Zarządzanie Modułami Jądra i Użytkownikami
```bash
# Załaduj i usuń moduł jądra .sko:
insmod /lib/modules/hello.sko
lsmod
rmmod hello

# Zarządzanie kontami użytkowników:
useradd testuser
id testuser
su - testuser
```

---

## Podziękowania

- Serdeczne podziękowania dla **Szpont Maszyny**, która pozwoliła zrealizować i naszponcić ten system operacyjny w C i Asemblerze.
- Podziękowania dla twórców projektów **X.Org**, **Mesa 3D**, **FreeBSD**, **Limine Bootloader**, **Vinix** oraz społeczności **OSDev.org** za inspirację architektoniczną i solidne fundamenty inżynierii systemowej.

## Licencja

Projekt SzpontOS jest udostępniany na warunkach otwartoźródłowej licencji [MIT](LICENSE).

---

*(C) Copyright by Szpont Industries. All rights reserved.*

