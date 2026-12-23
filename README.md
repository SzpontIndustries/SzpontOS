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

### Obraz CLI i pierwszy rozruch UEFI bez ISO

Na Linuksie uruchom `bash scripts/setup_linux.sh` (instalacja pakietów używa `sudo`).
Samą kontrolę i tworzenie obrazu wykonuj jako zwykły użytkownik, bez montowania partycji.
Oprócz narzędzi do budowy systemu potrzebne są Python 3.9+ oraz zależności wybranego profilu:

| Profil | Narzędzia hosta |
|---|---|
| `image` | `readelf` (binutils), `sgdisk` (gdisk/gptfdisk), `mkfs.fat` i `fsck.fat` (dosfstools), `mcopy` (mtools), `mke2fs` i `e2fsck` (e2fsprogs). Generator nie wymaga QEMU ani OVMF. |
| `partitions` | `sfdisk` (util-linux, pakiet `fdisk` na Debianie/Ubuntu), `mke2fs`, `dumpe2fs`, `debugfs` i `e2fsck` (e2fsprogs), `fsck.fat` (dosfstools), `mdir` i `mcopy` (mtools), kompilator C17 z pthreads (`CC`, domyślnie `cc`), Git i `qemu-system-x86_64`. |
| `uefi` | Wszystko z `image` oraz `mtype` (mtools), `debugfs` (e2fsprogs), Git, `qemu-system-x86_64` (qemu-system-x86) i OVMF (ovmf/edk2-ovmf). |

```sh
export PATH="$PATH:/usr/sbin:/sbin"
make check-uefi-tools                         # wszystkie profile, bez budowy i startu VM
make check-uefi-tools UEFI_TOOLS_PROFILE=image # tylko generator
```

Kontrola sprawdza dostępność plików i programów. Wymagana jest wersja `mke2fs -d`
czytająca archiwa tar przez libarchive (sprawdzono e2fsprogs 1.47.2), a do testów
partycji `sfdisk` z `--sector-size`. Starsze wydania dystrybucji mogą wymagać aktualizacji.

```sh
disk="$HOME/szpontos-cli.img"
make system-image-cli SYSTEM_IMAGE="$disk"
make check-uefi-tools UEFI_TOOLS_PROFILE=uefi
```

Domyślnie obraz trafia do `build/cli/szpontos-uefi.img` (ESP FAT32 512 MiB, Ext2 8192 MiB).
**Generator odmawia zastąpienia pliku lub dowiązania.** Wybierz nową nazwę albo uruchom
istniejący obraz bez ponownej generacji. Trwałe obrazy przechowuj poza `build/`, bo
`make clean` usuwa ten katalog. Przed eksperymentami wykonaj kopię wyłączonego dysku.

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
Parametry `make system-image` dla pulpitu opisują [etapy D2–D3](docs/modernizacja-jadra.md#d2-obraz-instalacji-uefi);
pełny pulpit z dysku wymaga jeszcze osobnej weryfikacji.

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

`make check-uefi` sprawdza brak partycji, odmowę montowania nieczystego Ext2 do zapisu
(`Read-only file system`) i błąd flush (`Input/output error`). W każdym przypadku
powłoka rescue działa z `/` na ramfs bez montowań Ext2. Dla brakującej i nieczystej
partycji test porównuje też sumy SHA-256 całego obrazu przed rozruchem i po nim.

Przed przeniesieniem montowań i `pivot_root` PID 1 wymaga na partycji Ext2 rzeczywistego
katalogu `/bin` oraz niepustego, zwykłego pliku `/bin/init` z co najmniej jednym bitem
wykonywania i dostępem `X_OK`. Dowiązanie symboliczne w którymkolwiek z tych dwóch miejsc
powoduje odmowę nawet wtedy, gdy prowadzi do poprawnego celu.

Dla obu dowiązań w ścieżce programu, pustego `init` i pliku bez bitów wykonywania test
wymaga komunikatu `[BOOT] Missing or invalid executable /bin/init; using rescue` bez
`Starting /bin/init from`. PID 1 odmontowuje odrzuconą partycję, a powłoka rescue działa
z `/` na ramfs, bez zamontowanego Ext2.

Także dla obrazów tworzonych na hoście PID 1 sprawdza przed przełączeniem root, czy
`/lib/libc.so` i `/lib/libm.so` prowadzą do niepustych plików zwykłych. Dopuszcza do 16
dowiązań na bibliotekę, wliczając dowiązania katalogów. Cele względne liczy od katalogu
dowiązania, a bezwzględne od `/newroot`. Plik dostępny tylko w initramfs nie wystarcza.
Brak składnika, cykl, wyjście ponad root, zbyt długa ścieżka lub niewłaściwy cel powodują
odmontowanie `/newroot` i start rescue na ramfs bez `Starting /bin/init from`. Komunikat
wskazuje bibliotekę, np. `[BOOT] Missing or invalid library /lib/libm.so; using rescue`.
`make check-uefi` sprawdza m.in. granicę 16 i 17 dowiązań. Osobny przypadek `bad-library`
uszkadza nagłówek ELF niepustego pliku i sprawdza powrót do rescue po błędzie `execve`.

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

W konsoli CLI i w terminalu pulpitu `szpontinstall` bez argumentów wyświetla listę i krótką instrukcję. Lista i plan korzystają wyłącznie z metadanych `/sys/class/block`.

```sh
szpontinstall --list                  # wszystkie dyski i ich partycje
szpontinstall --list --disk /dev/sda  # jeden cały dysk
szpontinstall --dry-run --disk /dev/sda  # plan GPT bez zapisu
szpontinstall --help
```

Lista zawiera model, rozmiar IEC, rozmiar sektora logicznego i tryb dostępu (`ro` — tylko odczyt, `rw` — możliwy zapis). Przy partycjach widać też numer, przesunięcie od początku dysku i PARTUUID. Ten etap instalatora nie zapisuje danych na dysku.

- `partition_table` opisuje wynik skanowania dysku przy rozruchu: `mbr` lub `gpt` oznacza poprawną tablicę, `gpt-degraded` — jedną sprawną kopię GPT, `unrecognized` — nierozpoznaną zawartość, `rejected` — odrzuconą tablicę, `io-error` — błąd odczytu, a `incomplete` — niepełne skanowanie lub rejestrację partycji.
- `partition_table=stale` oznacza, że po skanowaniu rozpoczęto zapis metadanych partycji. Instalator ukrywa nieaktualne partycje i odmawia planowania. Uruchom system ponownie, aby odczytać aktualny układ.
- `szpontinstall --list` nadal wyświetla dysk ze statusem `unknown`, gdy w SysFS brakuje `partition_table` albo atrybut jest pusty, zbyt długi, uszkodzony lub ma nieobsługiwaną wartość. W odróżnieniu od `unrecognized` oznacza to brak wiarygodnej informacji o wyniku skanowania.
- Jeśli `szpontinstall --list` pokazuje `unknown`, `stale`, `io-error` lub `incomplete` na **dowolnym dysku**, instalator nie może potwierdzić jednoznaczności PARTUUID root. Niewidoczna partycja może mieć ten sam identyfikator, nawet jeśli dysk nie ma widocznych partycji lub wszystkie widoczne partycje mają poprawne PARTUUID. `--preflight`, `--deploy`, `--install`, `--inspect`, `--verify` i `--verify-esp` zwracają wtedy kod `1`. Jeśli problem pojawi się podczas przygotowywania metadanych, końcowa kontrola zatrzyma instalację przed pierwszym zapisem GPT.
  Przy `io-error` sprawdź nośnik i jego podłączenie, a przy `incomplete` sprawdź komunikaty jądra dotyczące skanowania i rejestracji partycji. Po usunięciu przyczyny uruchom system ponownie i sprawdź w `--list` status wszystkich dysków. Pusty dysk `unrecognized` ani poprawne partycje MBR bez PARTUUID nie blokują tej kontroli.

  Przykład: `szpontinstall --preflight --disk /dev/sda` zgłasza:

  ```text
  szpontinstall: Preflight refused for /dev/sda: cannot establish partition identity: incomplete partition scan: /dev/sdb; no disk changes made
  ```

  Celem jest `/dev/sda`, ale odmowę powoduje sąsiedni `/dev/sdb`. Sprawdź `cat /sys/class/block/sdb/partition_table` (w tym przypadku `incomplete`) i komunikaty jądra dla `sdb`.
- `mounted=1` oznacza, że zakres urządzenia pokrywa się z montowaniem, także tylko do odczytu. Na całym dysku wystarczy jedna zamontowana partycja. Po odmontowaniu ostatniej kolejne wywołanie pokaże `mounted=0`.
- `unknown` oznacza brak atrybutu, błąd odczytu lub niepoprawną wartość. Błędy odczytu trafiają też na stderr. Model i PARTUUID są opcjonalne. `size` i `start` liczą jednostki 512 B, również przy sektorach 4096 B.
- `--disk` wybiera tylko cały dysk. Nawet uszkodzony lub nieczytelny `parent`, `partition`, `start` lub `partuuid` wyklucza taki wybór. Partycje bez rozpoznanego dysku nadrzędnego widać tylko na pełnej liście. Ani `mounted=0`, ani brak wykrytych partycji nie potwierdza, że dysk jest pusty lub dostępny do instalacji.

`--dry-run` wymaga `--disk` i nie łączy się z `--list`. Pokazuje proponowany układ jak w domyślnym obrazie UEFI: ESP FAT32 512 MiB i Ext2 8192 MiB z `/home` na partycji systemowej. Zakresy `[początek,koniec)` liczą sektory logiczne LBA, bez sektora końcowego. Obie granice każdej partycji są wyrównane do 1 MiB. Plan pokazuje też obie kopie GPT, lukę wyrównania i wolne miejsce za Ext2.

Przed wyświetleniem planu instalator generuje w pamięci ochronny MBR i obie kopie GPT z sumami CRC32. Obsługuje sektory 512 i 4096 B. Losuje nowe GUID dysku i partycji przy każdej próbie. Jeśli nie uda się pobrać losowości lub uzyskać różnych GUID, polecenie kończy się kodem `1` bez wyświetlenia planu. Tryb `--dry-run` nie otwiera urządzenia blokowego ani nie tworzy systemów plików.

Poprawna MBR lub GPT oznacza, że proponowany układ zastąpiłby istniejącą tablicę. Przy `unrecognized` dane nadal mogą być obecne. Plan nie potwierdza bezpieczeństwa nadpisania. Instalator odmawia planowania dla partycji, dysku zamontowanego, tylko do odczytu lub za małego, przy nieznanym stanie dostępu lub montowania, błędnej geometrii oraz uszkodzonej tablicy lub niepewnym wyniku skanowania.

Aby sprawdzić stan istniejącej instalacji, np. po utracie zasilania, uruchom jako root:

```sh
szpontinstall --inspect --disk /dev/sdX
```

`--inspect` przyjmuje cały dysk, także tylko do odczytu. Nie przyjmuje `--confirm-erase`, nie potrzebuje manifestu ani plików EFI z ISO. Tylko dla zgodnej geometrii GPT i jednoznacznego PARTUUID root montuje Ext2 w prywatnym `/install` z `MS_RDONLY`. Nie zapisuje danych ani nie publikuje partycji.

Po udanej inspekcji jedna linia `Next step:` podpowiada dalszą czynność. W poleceniu `szpontinstall --verify --disk /dev/sdX` instalator podstawia ścieżkę wybranego dysku. Przy odmowie lub błędzie sprzątania nie podaje wskazówki.

| Wynik inspekcji | Bezpieczny kolejny krok |
| --- | --- |
| Zgodny znacznik i `fstab` | Porównaj pliki z ISO przez `--verify`. |
| Brak znacznika, zgodny `fstab` | Użyj `--verify`, aby sprawdzić pliki niezatwierdzonej instalacji. |
| Wadliwy znacznik | Przy zgodnym `fstab` użyj `--verify`. Przy obu błędach zabezpiecz dane i sprawdź znacznik oraz `fstab`. |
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

Komunikat `ambiguous root PARTUUID` w `--inspect`, `--verify` lub `--verify-esp` oznacza, że identyfikator nie wskazuje jednoznacznie partycji root. Na stderr zobaczysz PARTUUID, oczekiwaną ścieżkę (np. `/dev/sda2`), pierwszą leksykograficznie konfliktującą ścieżkę i ewentualną liczbę dalszych dopasowań (`additional matches`). Polecenie zwraca `1` przed montowaniem Ext2, otwarciem dysku do kontroli ESP i weryfikacją plików.

Sprawdź urządzenia przez `szpontinstall --list`. Jeśli podłączono klon dysku, ustal, którą kopię chcesz zachować podłączoną. Wyłącz system, odłącz zbędną kopię i uruchom system ponownie. Sprawdź w `--list` aktualną nazwę dysku i ponów polecenie. Jeśli konflikt dotyczy dwóch partycji tego samego dysku, zabezpiecz dane i sprawdź tablicę GPT.

Aby porównać zainstalowany system z bieżącym ISO, uruchom jako root:

```sh
szpontinstall --verify --disk /dev/sdX
```

Przy brakującym lub wadliwym `fstab` polecenie zwraca `1` i wyjaśnia, że porównanie wymaga zgodnego wpisu root. Sprawdza źródło live, ale nie zaczyna czytać zawartości zainstalowanych plików z manifestu.

`--verify` stosuje te same zasady wyboru dysku, montowania tylko do odczytu, kontroli metadanych i sprzątania co `--inspect`. Odrzuca `--confirm-erase`. Porównuje pliki z manifestem ISO tylko przy poprawnym `fstab` i bez błędów operacyjnych, także gdy znacznika brakuje lub jest wadliwy. W pozostałych przypadkach zawartość pozostaje niesprawdzona. `fstab` może zawierać dodatkowe wpisy i komentarze. Weryfikacja porównuje typy, tryby i właścicieli plików i katalogów, rozmiary i CRC32 plików oraz cele dowiązań. Pomija dodatkowe pliki, np. w `/home`. Nie sprawdza ESP ani możliwości rozruchu.

Kod `0` wymaga zgodnych metadanych, poprawnego znacznika i wszystkich wpisów manifestu. Brak znacznika oznacza instalację niezatwierdzoną (kod `1`), nawet gdy pliki są zgodne. Polecenie nie ustala przyczyny ani nie tworzy znacznika. Przy niezgodności wskazuje ścieżkę i zwraca `1`; różnica może wynikać z lokalnych zmian lub innej wersji ISO i sama nie dowodzi awarii dysku. Odmowa lub błąd również daje `1`, błędne argumenty `2`.

Partycję rozruchową sprawdzisz osobno z bieżącego ISO:

```sh
szpontinstall --verify-esp --disk /dev/sda
```

Wskaż cały niezamontowany dysk, także tylko do odczytu. Polecenie wymaga zgodnego układu GPT opublikowanego w SysFS i jednoznacznego PARTUUID drugiej partycji. Otwiera dysk tylko do odczytu, bez rezerwacji, tworzenia `/install` ani montowania Ext2. Sprawdza metadane FAT32 oczekiwane przez instalator i porównuje `EFI/BOOT/BOOTX64.EFI`, `boot/szpontos-kernel` oraz `boot/initramfs.tar` z ISO. Wzorzec `boot/limine/limine.conf` odtwarza z rzeczywistym PARTUUID root.

Kod `0` potwierdza zgodność czterech plików i metadanych ESP. Nie sprawdza zawartości Ext2 (do tego służy `--verify`) ani rzeczywistego rozruchu UEFI, który trzeba przetestować bez ISO. Kod `1` oznacza odmowę, błąd źródła ISO lub odczytu, niezgodność metadanych FAT32 albo zawartości pliku (ze ścieżką). Brak `--disk`, inny tryb w tym samym poleceniu lub `--confirm-erase` daje kod `2`.

**Tryby zapisu zastępują tablicę partycji i mogą spowodować utratę danych.** Sprawdź model, rozmiar i plan przez `--list` i `--dry-run`. Wybierz **jedno** z poniższych poleceń. Zastąp oba wystąpienia `/dev/sdX` dokładnie tą samą ścieżką całego dysku.

Aby sprawdzić gotowość do instalacji UEFI, uruchom z ISO jako root na pustym dysku bez wykrytych partycji (co najmniej 8706 MiB):

```sh
szpontinstall --preflight --disk /dev/sdX
```

`--preflight` odczytuje stan dysku z SysFS, sprawdza manifest i pliki systemowe oraz zasoby UEFI. Przygotowuje w pamięci GPT, FAT32, konfigurację Limine i Ext2. Raport podaje geometrię dysku i partycji, wymagane i dostępne bloki oraz i-węzły Ext2 (z uwzględnieniem znacznika instalacji i rezerwy roota), a także wynik kontroli miejsca na ESP. Kod `0` i `Installation ready.` oznaczają gotowość; kod `1` oznacza odmowę ze wskazaniem przyczyny, np. zbyt małej pojemności, montowania, trybu tylko do odczytu lub istniejących węzłów partycji.

`--preflight`, `--deploy` i `--install` wymagają pełnej listy urządzeń z `/sys/class/block`. Błąd odczytu, nieprawidłowa nazwa urządzenia, partycja bez rozpoznanego dysku nadrzędnego lub brakujący albo wadliwy PARTUUID partycji GPT powodują odmowę. Dotyczy to także innych dysków, bo instalator musi sprawdzić jednoznaczność PARTUUID partycji systemowej. Partycje MBR bez PARTUUID są dozwolone. `--list` nadal pokazuje dostępne urządzenia i ostrzega o błędach odczytu oraz pominiętych nazwach.

Po przygotowaniu metadanych w pamięci, tuż przed pierwszym zapisem GPT, `--deploy` i `--install` ponownie odczytują pełną listę urządzeń przy aktywnej rezerwacji dysku. Zmiana celu, pojawienie się jego partycji, niepełny odczyt lub kolizja wygenerowanego PARTUUID root z dowolną opublikowaną partycją (bez rozróżniania wielkości liter) kończą operację kodem `1` bez zmiany dysku. `--preflight` wykonuje tę samą kontrolę bez rezerwacji i otwierania dysku do zapisu. Po publikacji partycji instalator ponownie sprawdza tożsamość root przed kopiowaniem plików.

`--deploy` i `--install` powtarzają kontrolę po uzyskaniu rezerwacji. W razie błędu zwalniają rezerwację i usuwają własny katalog `/install` przed pierwszym zapisem GPT. Po publikacji partycji instalator ponownie sprawdza urządzenia pod rezerwacją i po jej zwolnieniu. Błąd na tym etapie oznacza nieukończoną instalację: dysk został już zmodyfikowany, ale instalator nie montuje Ext2 ani nie kopiuje systemu.

`--verify-source`, `--preflight`, `--deploy` i `--install` sprawdzają metadane `/etc` zapisane w manifeście, ponieważ instalator odtwarza je na Ext2. Rekord `etc` musi opisywać rzeczywisty katalog `root:root` bez bitów zapisu `0022` (np. `0755` lub `0750`). Nawet przy poprawnym CRC wadliwy rekord powoduje odmowę przed utworzeniem `/install`, otwarciem dysku do zapisu i rozpoczęciem zapisu GPT.

Ścieżka `/install` musi być wolna. `--preflight` sprawdza ją przez `lstat()` bez tworzenia katalogu. Tylko `ENOENT` oznacza brak ścieżki. Nawet pusty katalog, plik, dowiązanie (także uszkodzone) lub błąd inspekcji powodują odmowę. `--install` i `--deploy` powtarzają kontrolę i tworzą prywatny katalog `0700` przed otwarciem dysku. Jeśli `mkdir()` zawiedzie, instalator nie zapisze GPT. Po sukcesie lub obsłużonym błędzie usuwa wyłącznie własny katalog. Jeśli nie uda się odmontować Ext2, pozostawia `/install` i zgłasza błąd. Przed ponowną próbą sprawdź stan montowania.

Preflight nie przyjmuje `--confirm-erase`, nie otwiera ani nie rezerwuje urządzenia, nie zapisuje, nie formatuje, nie montuje i nie zleca ponownego skanowania partycji. Wynik dotyczy chwili sprawdzenia i nie potwierdza braku danych. **Poniższe polecenie niszczy dane** i wymaga zgodnych ścieżek. `--install` ponownie weryfikuje źródła, a po uzyskaniu wyłącznej rezerwacji jeszcze raz sprawdza stan dysku, węzły partycji i pojemność przed zapisem GPT:

```sh
szpontinstall --install --disk /dev/sdX --confirm-erase /dev/sdX
```

Generator initramfs i instalator przed zapisem GPT sprawdzają ten sam kontrakt `SZDEP001` (nagłówek z liczbą wpisów i CRC32, rekordy po 376 bajtów). Ścieżki względne muszą być unikalne, posortowane bajtowo i mieć najwyżej 246 bajtów, aby wraz z `/install/` i końcowym NUL zmieściły się w 256 bajtach. Każdy komponent ma od 1 do 127 bajtów; `.` i `..` są zabronione. Rodzic musi wystąpić wcześniej jako katalog.

PID 1 potrzebuje rzeczywistych katalogów `dev`, `proc`, `sys`, `tmp`, `run` i `rescue` do przełączenia systemu plików. Instalator wymaga również `mnt` i `var/run`. Generator pomija zawartość tych katalogów oraz pliki live `etc/fstab` i `etc/szpontinstall.commit`; instalator odrzuca takie wpisy w manifeście. Wymagane są też niepuste, wykonywalne pliki zwykłe `bin/init` i `bin/sh` oraz wpisy `lib/libc.so`, `lib/libm.so`, `etc/rc` i `etc/ttys`.

Po weryfikacji źródeł i ponownym sprawdzeniu zarezerwowanego dysku `--deploy` i `--install` porównują wymagania manifestu z planowaną pojemnością Ext2. Szacunek uwzględnia dane, katalogi, adresowanie pośrednie, `/etc/fstab` i tylko dla `--install` znacznik zatwierdzenia. Dostępna pula wyklucza 5% bloków zarezerwowanych dla roota. Przy niedoborze instalator podaje wymagane i dostępne liczby bloków oraz i-węzłów i kończy pracę bez zapisu GPT. Po zamontowaniu Ext2 ponownie sprawdza rzeczywistą pojemność przez `statfs()` przed kopiowaniem. `--write-gpt` i `--prepare-disk` nie wymagają manifestu.

`--install` tworzy GPT, zapisuje Limine, jądro i archiwum ratunkowe na ESP FAT32 oraz kopiuje system na Ext2. Limine i `/etc/fstab` wskazują tę samą partycję przez PARTUUID; `/home` znajduje się na `/`. Dopiero po synchronizacji, pełnej weryfikacji tylko do odczytu i odmontowaniu systemu `--install` ponownie sprawdza UUID Ext2 i tworzy `/etc/szpontinstall.commit` (root:root, 0644).

Po drugiej synchronizacji i odmontowaniu `--install` montuje Ext2 po raz czwarty, tylko do odczytu. Tak jak PID 1 sprawdza kolejno `/etc`, `/etc/szpontinstall.commit` i `/etc/fstab`. Przy pierwszym błędzie wskazuje odrzuconą ścieżkę, rozróżnia błąd I/O od braku lub niepoprawności metadanych i próbuje odmontować Ext2. Po komunikacie `Installation complete.` wykonaj `poweroff`, odłącz ISO i uruchom dysk przez UEFI.

Instalator i PID 1 akceptują wyłącznie zwykły plik (bez dowiązania symbolicznego) z UID 0, GID 0 i trybem dokładnie `0644`, bez bitów setuid, setgid i sticky. Znacznik ma dokładnie 62 bajty (`INSTALL_COMMIT_SIZE`): dwie linie zakończone LF, `SZPONTINSTALL 1` oraz `PARTUUID=<identyfikator partycji root>` (niezerowy UUID w formacie `8-4-4-4-12`, małe litery). Ścieżka jest zastrzeżona i nie należy do manifestu. `--prepare-disk` i `--deploy` nie tworzą znacznika.

Normalny wpis Limine przekazuje `szpontinstall.require_commit`. Zanim PID 1 odczyta którykolwiek plik instalacji, sprawdza przez `lstat` typ, właściciela, grupę i prawa `/newroot/etc`. Jeśli katalogu brakuje, jest dowiązaniem symbolicznym lub ma niewłaściwe metadane, PID 1 wskazuje `/etc` jako przyczynę przejścia do rescue. Dopiero po zaakceptowaniu katalogu PID 1 sprawdza metadane, format i PARTUUID znacznika, a na końcu `/etc/fstab`, jeszcze przed przeniesieniem montowań. Przy pierwszym błędzie PID 1 wskazuje odrzuconą ścieżkę, raz próbuje odmontować `/newroot` i pozostaje w rescue. Jawny tryb `rescue` i rozruch bez tego parametru, w tym z obrazów tworzonych przez `scripts/make_system_disk.py`, pomijają te kontrole.

Instalator i PID 1 wymagają dokładnie jednego wpisu `/` ze źródłem `PARTUUID=<identyfikator partycji root>` i typem `ext2`. `/etc/fstab` musi być plikiem zwykłym (bez dowiązania symbolicznego), mieć najwyżej 4096 bajtów i kończyć się znakiem nowej linii. Można dodawać komentarze `#`, puste wiersze i wpisy innych punktów montowania. Podczas instalacji dodatkowo sprawdzane są metadane, rozmiar i CRC wygenerowanego pliku.

`make check-installer-preflight` (Python 3.11+, profil `partitions`) porównuje sumy SHA-256 obrazów po udanym i odrzuconym preflight w QEMU, także po odmowie `--install` i `--deploy` przy zajętym `/install`. W tej samej sesji usuwa przeszkodę, wykonuje `--install` i ponawia preflight na dysku z partycjami oraz z zamontowanym Ext2. Log: `build/cli/partitions-installer-preflight.log`. `make check-partitions-host` sprawdza również odmowę dla dysku tylko do odczytu, wadliwego manifestu i brakującego pliku EFI.

**Kwalifikacja instalacji UEFI M3:** uruchom `make check-installer-m3`. Potrzebujesz Pythona 3.11+, GNU `cp` i `dd` oraz narzędzi z profili `uefi` i `partitions` (w tym QEMU i OVMF, patrz `make check-uefi-tools`). Brak zależności blokuje kwalifikację przed startem maszyn.

Narzędzia hosta mają domyślnie 15 s na wywołanie (m.in. `debugfs`, `mtype`, odczyt rewizji Git i wersji QEMU). Kontrola ESP przez `fsck.fat` ma 60 s, a `e2fsck` i kopiowanie przez `cp`, `dd` lub `mcopy` — 120 s. Jawne limity mają pierwszeństwo, np. 5 s na próbę `cp` w preflight i 30 s na kontrolę FAT po błędzie instalacji.

Po przekroczeniu limitu host kończy proces i podaje czas oraz polecenie z argumentami. `BLOCKED M3 preflight` oznacza problem przed rozpoczęciem etapów, a `FAIL M3 <etap>` wskazuje etap i przyczynę awarii. Jeśli zawiódł odczyt wersji przed startem maszyny, logów gościa może jeszcze nie być. `make check-partitions-host` sprawdza timeout i oba komunikaty bez QEMU.

Bramka buduje oba ISO i wykonuje testy kolejno. Po preflight, jednej instalacji i inspekcji sprawdza znacznik, `fstab`, metadane `/etc` i `fstab`, dowiązania bibliotek, kolizję PARTUUID root i niepełny skan sąsiedniego dysku na niezależnych kopiach sparse, a następnie trwałość na dysku bazowym. Błędy zapisu i przerwanie mają osobne dyski. Tylko przerwanie korzysta z ISO z `INSTALLER_INTERRUPTION=1`.

Przed testami trwałości etap `inspect-committed` (także w `make check-installer-uefi`) uruchamia ponownie ISO z zatwierdzoną instalacją. Inspekcja ma potwierdzić zgodność `fstab` i znacznika z PARTUUID oraz zaznaczyć, że nie zweryfikowano możliwości rozruchu. Log i parametry QEMU: `build/cli/partitions-installer-inspect-committed.{log,json}`.

Etap `verify-content` można uruchomić osobno przez `make check-installer-verify-content`. Na niezależnej kopii sparse instalacji gościa host zmienia pierwszy bajt `/bin/init`. Przez `debugfs` porównuje cały plik i potwierdza zachowanie rozmiaru, typu, trybu, UID i GID, a przez `e2fsck -fn` sprawdza Ext2.

Na obu dyskach `--inspect` z tego samego ISO ma potwierdzić znacznik i `fstab`. Dwukrotne `--verify` ma potwierdzić zgodność wymaganych plików z manifestem ISO (kod 0) na oryginale, a na kopii wskazać niezgodność zawartości `/install/bin/init` (kod 1) i zaznaczyć, że nie dowodzi ona awarii dysku. Po każdej komendzie test sprawdza brak montowania Ext2 i katalogu `/install`, a po wyłączeniu gościa porównuje SHA-256 obrazu ze stanem sprzed sesji. Logi i parametry QEMU: `build/cli/partitions-installer-verify-content-{valid,changed}.{log,json}`.

Po `verify-content` etap `verify-esp` używa tej samej instalacji. Osobno uruchomisz go przez `make check-installer-verify-esp`. Host odczytuje `boot/limine/limine.conf` przez `mtype` i wymaga dokładnie jednego wystąpienia pełnej treści w granicach ESP wyznaczonych przez GPT. Na dwóch niezależnych kopiach sparse zmienia po jednym bajcie: w polu rozmiaru FAT32 albo w treści konfiguracji.

W każdej z trzech sesji ISO test dwukrotnie wykonuje `szpontinstall --verify-esp --disk /dev/sda`. Oryginał wymaga kodu 0 i potwierdzenia zgodności czterech plików z ISO i PARTUUID root. Kopie wymagają kodu 1 oraz odpowiednio `FAT32 metadata mismatch` lub `file content mismatch: boot/limine/limine.conf`. Po każdej próbie test sprawdza brak montowań Ext2 i katalogu `/install`, a przed sesją i po niej porównuje SHA-256 całego obrazu. Logi i parametry QEMU: `build/cli/partitions-installer-verify-esp-{valid,metadata,config}.{log,json}`.

Po `verify-esp` etap `duplicate-root-inspection` uruchamia ISO CLI z instalacją gościa jako `/dev/sda` i pomocniczym dyskiem GPT jako `/dev/sdb`. Można go powtórzyć przez `make check-installer-duplicate-root-inspection` (`--duplicate-root-inspection`, profil `partitions`). Między wariantami zmienia się tylko PARTUUID `/dev/sdb2` i wynikające z tego sumy kontrolne GPT.

- `unique`: `szpontinstall --inspect`, `--verify` i `--verify-esp` z `--disk /dev/sda` zwracają 0, potwierdzając kolejno metadane instalacji, zgodność plików z manifestem i zawartość ESP.
- `duplicate`: wszystkie trzy polecenia zwracają 1 przed sprawdzaniem zawartości. Diagnostyka wskazuje wspólny PARTUUID, `/dev/sda2` i `/dev/sdb2`. Zaleca identyfikację dysków przez `szpontinstall --list`, odłączenie zbędnej kopii przy wyłączonym systemie i ponowienie próby po rozruchu.

Po każdym poleceniu test sprawdza brak montowań Ext2 i katalogu `/install`. Po wyłączeniu gościa porównuje SHA-256 obu obrazów ze stanem sprzed sesji. Logi i parametry QEMU: `build/cli/partitions-installer-duplicate-root-inspection-{unique,duplicate}.{log,json}`.

`RUN M3` rozpoczyna etap, a `DONE M3` podaje czas jego wykonania w sekundach. `PASS M3` potwierdza zaliczenie wszystkich etapów i podaje łączny czas kwalifikacji. `FAIL M3` podaje czas nieudanego etapu i czas od początku kwalifikacji. Sekcja `Logs` wymienia tylko logi konsoli `.log` i parametry QEMU `.json` utworzone lub nadpisane w tym etapie w `build/cli/*installer*` (dla przerwania: `build/cli-interruption/*installer*`) albo `none`, jeśli ich brak.

**Raport `build/cli/m3-report.json` (wersja 1).** Każde wywołanie `--m3` zastępuje poprzedni raport przed kontrolą zależności. Skrypt zapisuje JSON w pliku tymczasowym obok głównego ISO i publikuje go przez `os.replace()` na początku i końcu każdego etapu. Raport pozostaje po usunięciu obrazów roboczych i nie trafia do `Logs`.

- `version`: `1`; `revision`: Git HEAD lub `null`, gdy niedostępny. `isos.cli` i `isos.interruption` zawierają `path` i `sha256` (do obliczenia skrótu po kontroli zależności: `null`).
- `started_at` to czas startu w sekundach Unix, `duration_s` to czas od startu do ostatniej aktualizacji mierzony zegarem monotonicznym. `status` przyjmuje `RUNNING`, `PASS`, `FAIL` lub `BLOCKED` (blokada w `preflight`). `current_stage` wskazuje etap aktywny lub zakończony błędem, `error` podaje przyczynę; brak wartości oznacza `null`.
- `stages` zawiera rozpoczęte etapy w kolejności wykonania, każdy z polami `name`, `status`, `duration_s`, `artifacts` (lista ścieżek z `Logs`) i `error`. Po nagłym zatrzymaniu procesu ostatni wpis `RUNNING` z `duration_s: null` wskazuje niedokończony etap. Wyniki wcześniejszych etapów pozostają w raporcie.

Aby powtórzyć etap, wybierz `make check-installer-uefi` (instalacja, inspekcja i trwałość), `make check-installer-commit-rescue`, `make check-installer-fstab-rescue`, `make check-installer-library-rescue`, `make check-installer-duplicate-root-rescue`, `make check-installer-incomplete-inventory-rescue`, `make check-installer-incomplete-inventory-install`, `make check-installer-failures` lub `make check-installer-interruption`.

`make check-installer-incomplete-inventory-install` (`--incomplete-inventory-install`, profil `partitions`) powtarza etap M3 `incomplete-inventory-install` między `uefi` a `failures`. W każdej sesji ISO CLI widzi pusty cel 8706 MiB jako `/dev/sda` i MBR 4 MiB jako `/dev/sdb`. Test odczytuje `/sys/class/block/sdb/partition_table`:

- Dwie partycje podstawowe (`0x83`): status `mbr`, `--preflight` zwraca 0 i potwierdza gotowość.
- Drugi wpis rozszerzony (`0x0f`): status `incomplete`. `--preflight` oraz `--deploy` i `--install` z `--confirm-erase /dev/sda` zwracają 1 z przyczyną `incomplete partition scan` przed zapisem GPT, formatowaniem, kopiowaniem i zatwierdzeniem instalacji.

Po każdej komendzie test sprawdza brak montowań Ext2 i katalogu `/install`. Po wyłączeniu gościa porównuje SHA-256 obu pełnych obrazów ze stanem sprzed rozruchu. Logi i parametry QEMU: `build/cli/partitions-installer-inventory-install-{primary,extended}.{log,json}`.

`make check-installer-metadata-rescue` (`--metadata-rescue`, profil `uefi`, GNU `cp` i `dd`) uruchamia etap M3 `metadata-rescue` po jednej instalacji z ISO CLI. W M3 korzysta z istniejącej instalacji. Na każdej z dziesięciu niezależnych kopii sparse `debugfs` zmienia jedno pole i-węzła. Host odczytuje numer, typ, tryb, UID i GID obu i-węzłów oraz treść znacznika i `fstab`, sprawdza Ext2 przez `e2fsck -fn` i porównuje układ GPT z oryginałem. `make check-partitions-host` sprawdza tę samą macierz na małym Ext2 bez QEMU.

| Ścieżka | Osobne zmiany | Diagnoza ISO | `--verify` | Rozruch bez ISO |
| --- | --- | --- | --- | --- |
| `/etc` | UID 1000, GID 1000, `0775`, `0757` | `invalid-etc` | 1, bez porównania plików | rescue ze wskazaniem `/etc` |
| `/etc/fstab` | UID 1000, GID 1000, `0664`, `0646` | `invalid-fstab` | 1, bez porównania plików | rescue ze wskazaniem `/etc/fstab` |
| `/etc` | `0750` | `committed` | 1, tryb `/install/etc` różni się od `0755` w manifeście ISO | start z `/dev/sda2` |
| `/etc/fstab` | `0600` | `committed` | 0, generowany `fstab` nie należy do manifestu | start z `/dev/sda2` |

**Wynik kwalifikacji w QEMU/OVMF:** `make check-installer-metadata-rescue` zakończył się kodem 0 (10/10). Osiem kopii uruchomiło rescue z oczekiwaną ścieżką, a obie kopie z ograniczonymi prawami uruchomiły system z dysku. Powstało 20 par `.log` i `.json`.

Każda kopia przechodzi dwie pary `--inspect` i `--verify` w jednej sesji ISO. Po każdej komendzie test wyklucza pozostawienie montowania Ext2 lub katalogu `/install`. Po pierwszej parze i po wyłączeniu gościa porównuje SHA-256 całego dysku z wartością sprzed sesji. Dopiero potem uruchamia tę samą kopię przez OVMF. Logi i parametry QEMU: `build/cli/partitions-installer-inspect-metadata-<wariant>.{log,json}` i `build/cli/uefi-4cpu-installer-metadata-<wariant>.{log,json}`. Warianty mają prefiks `etc-` lub `fstab-` i końcówkę `uid`, `gid`, `group-write`, `other-write` albo odpowiednio `0750` lub `0600`.

`make check-installer-library-rescue` (`--library-rescue`, profil `uefi`, GNU `cp` i `dd`) powtarza etap M3 `library-rescue`. Po jednej instalacji przez `szpontinstall --install` z ISO CLI test uruchamia bez ISO siedem kopii z osobnymi zmiennymi OVMF. Każda zachowuje GPT i ESP. Przed startem `debugfs` potwierdza dowiązania, znacznik i `fstab`, a `e2fsck -fn` sprawdza Ext2. Logi: `build/cli/uefi-4cpu-installer-library-*.{log,json}`.

Łańcuch 16 dowiązań do zainstalowanej `libm.so` (wliczając dowiązanie katalogu) ma uruchomić PID 1 z `/dev/sda2` i zamontować `/` jako Ext2 `rw`. Brak celu, cykl i pusty plik dla `libc.so` oraz wyjście poza root, katalog i 17 dowiązań dla `libm.so` wymagają komunikatu `[BOOT] Missing or invalid library /lib/libc.so; using rescue` lub odpowiednika dla `/lib/libm.so`. Test wyklucza próbę startu dyskowego `/bin/init`, sprawdza ramfs jako `/`, brak montowań Ext2 i wynik `uname -s` w rescue.

`make check-installer-duplicate-root-rescue` (`--duplicate-root-rescue`, profil `uefi`, GNU `cp`) uruchamia dwie kopie instalacji jako `sdb` bez ISO, z osobnymi zmiennymi OVMF. Na `sda` umieszcza pusty dysk sparse z własnym GUID i sprawdza obie kopie GPT wraz z CRC. Przy unikalnym PARTUUID `/bin/init` startuje z `/dev/sdb2`, a `/` jest zamontowany jako Ext2 `rw`. Gdy `sda2` ma ten sam PARTUUID co `sdb2`, PID 1 zgłasza `[BOOT] Ambiguous root PARTUUID; using rescue`. Test sprawdza brak startu dyskowego init, `/` na ramfs, brak montowań Ext2 i działanie `uname -s` w powłoce rescue.

`make check-installer-incomplete-inventory-rescue` (`--incomplete-inventory-rescue`) uruchamia etap M3 `incomplete-inventory-rescue`. Każdy wariant dostaje osobną kopię instalacji jako `sdb`, świeże zmienne OVMF i dysk MBR 4 MiB jako `sda`. Test odczytuje `/sys/class/block/sda/partition_table`. Dla dwóch partycji podstawowych oczekuje `mbr`, startu `/bin/init` z `/dev/sdb2`, Ext2 `rw` na `/` i właściwego PARTUUID w `/proc/cmdline`.

Po zmianie typu drugiego wpisu na rozszerzony `0x0f` SysFS musi zwrócić `incomplete`. PID 1 ma dokładnie raz zgłosić `[BOOT] Incomplete block inventory at /dev/sda: cannot establish partition identity: incomplete partition scan; using rescue`. Test sprawdza działanie `uname -s` w powłoce rescue, ramfs na `/`, brak montowań Ext2 i brak startu dyskowego init. Logi i parametry QEMU: `build/cli/uefi-4cpu-installer-inventory-{primary,extended}.{log,json}`.

`make check-installer-uefi` (profil narzędzi `uefi`) wykonuje tę instalację z ISO CLI na tymczasowym obrazie sparse, sprawdza go na hoście i dwukrotnie uruchamia przez OVMF bez ISO. Drugi start zmienia dysk z `sda` na `sdb` i sprawdza trwałość danych. Logi konsoli i parametry QEMU trafiają do `build/cli/*installer*.{log,json}`.

`make check-installer-interruption` (Python 3.11+, profil `uefi`) buduje osobne ISO CLI w `build/cli-interruption/`. Każdy wariant używa nowego obrazu sparse i własnych zmiennych OVMF. Tylko testowy instalator obsługuje `SZPONTINSTALL_STOP`: po osiągnięciu wybranego punktu wypisuje linię `SZPONTINSTALL_TEST: <punkt>` i czeka. Host odczytuje konsolę przez `select` (limit 300 s) i po odebraniu pełnej linii zabija QEMU przez `SIGKILL`. To nagłe zakończenie maszyny, **nie symulacja utraty niezapisanych danych z pamięci podręcznej kontrolera**.

- `copy` — `COPY_HALF_DONE` po połowie wpisów manifestu. Test potwierdza nieczysty stan Ext2. Bez naprawy obrazu PID 1 ma zgłosić odmowę montowania do zapisu (`Read-only file system`).
- `before-commit` — `VERIFIED_UNMOUNTED_BEFORE_COMMIT` po weryfikacji i odmontowaniu Ext2. Host sprawdza obie kopie GPT, ESP, Ext2 (`e2fsck -fn`), pliki systemowe, `/etc/fstab` i brak `/etc/szpontinstall.commit`. Ponowna inspekcja z ISO ma wskazać możliwe, ale niedowiedzione przerwanie instalacji. PID 1 ma wskazać brak lub niepoprawność znacznika dla właściwego PARTUUID.
- `control` — bez zatrzymania. Po zatwierdzeniu, `poweroff` i kontroli obrazu PID 1 ma uruchomić `/bin/init` z `/dev/sdb2`, a `/` ma być zamontowany jako Ext2 `rw`.

Każdy obraz startuje przez OVMF bez ISO (40 s na powłokę). Po obu przerwaniach test wymaga rescue na ramfs, braku startu dyskowego init i montowań Ext2 oraz działającego `uname -s`. Po instalacji i po rozruchu porównuje SHA-256 sąsiedniego dysku, który zmienia pozycję z `sdb` na `sda`.

Dla instalacji zatwierdzonej, przerwanej i każdej z poniższych kopii test dwukrotnie wykonuje `/usr/bin/szpontinstall --inspect --disk /dev/sda` w jednej sesji ISO. Za każdym razem wymaga kodu 0 i dokładnie jednej diagnozy z prefiksem `/dev/sda:`. Po każdej inspekcji sprawdza brak montowań Ext2 i katalogu `/install`, a po wyłączeniu gościa porównuje SHA-256 całego obrazu z wartością sprzed sesji.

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

Tylko na przerwanym systemie między inspekcjami test wywołuje kolejno `--preflight`, `--install` i `--deploy` dla `/dev/sda`. Oba polecenia destrukcyjne otrzymują poprawne `--confirm-erase /dev/sda`. Każde polecenie musi zakończyć się kodem 1 z przyczyną `existing partition nodes; installation requires a fresh disk`, zanim rozpocznie weryfikację źródła, zapis GPT, formatowanie, wdrażanie lub zapis znacznika. Preflight potwierdza brak zmian, a `--install` i `--deploy` zgłaszają `installation aborted; disk was not modified`. Po każdej odmowie test ponownie sprawdza brak montowań Ext2 i katalogu `/install`.

W tej samej sesji ISO, przed odmowami i po nich, test wykonuje `szpontinstall --verify --disk /dev/sda`. Zgodność plików nie zastępuje znacznika zatwierdzenia. Oba wywołania muszą zwrócić kod 1 i wypisać po jednym z poniższych komunikatów:

```text
/dev/sda: Root fstab matches; no commit marker. Installation is uncommitted.
Required files match the current ISO manifest.
```

Komunikat o błędzie zawartości, pominięciu porównania lub zatwierdzeniu instalacji oznacza błąd testu. Po każdym `--verify` test sprawdza brak montowań Ext2 i katalogu `/install`. Jedno porównanie SHA-256 całego dysku obejmuje obie inspekcje, weryfikacje i odmowy. Scenariusz można odtworzyć przez `make check-installer-interruption` lub w ramach `make check-installer-m3`.

W `build/cli-interruption/` pozostają osobne pliki `.log` i `.json` dla instalacji (`partitions-installer-interruption-<wariant>`), diagnostyki (`partitions-installer-inspect-interrupted`) i rozruchu (`uefi-4cpu-installer-interruption-<wariant>`).

`make check-installer-commit-rescue` (profil `uefi`, GNU `cp` i `dd`) wykonuje jedną instalację z ISO CLI. Uruchamia domyślny wpis Limine bez ISO najpierw na poprawnej kopii, a potem na pięciu niezależnych kopiach z usuniętym znacznikiem, UID 1000, GID 1000, trybem `0600` lub zmienioną cyfrą PARTUUID. Przed każdym startem negatywnym test odczytuje zmianę wykonaną przez `debugfs` i sprawdza Ext2 przez `e2fsck -fn`. Każdy start ma własne zmienne OVMF i limit 40 s na powłokę. Obrazy tymczasowe są usuwane po teście.

Na szóstej kopii wariant `etc-symlink` przenosi `/etc` do `/real-etc` i tworzy względne dowiązanie `/etc -> real-etc`. Test sprawdza typ i cel dowiązania, numer i typ i-węzła przeniesionego katalogu oraz treść i metadane oryginalnego znacznika i `fstab`.

Na dwóch kolejnych niezależnych kopiach sparse test najpierw usuwa `fstab` lub zmienia PARTUUID wpisu `/`, a potem zmienia PARTUUID znacznika. Po ostatniej zmianie host odczytuje oba wyniki, sprawdza Ext2 przez `e2fsck -fn` i porównuje układ GPT z oryginałem. Przy rozruchu bez ISO PID 1 zatrzymuje się już na błędzie znacznika.

Wariant `partuuid-init` łączy obie zmiany na jednej kopii sparse instalacji bazowej. Host potwierdza błędny PARTUUID znacznika, poprawny `fstab`, zmianę dokładnie jednego bajtu `/bin/init` bez zmiany metadanych, niezmieniony układ GPT i poprawność Ext2. Po sesji ISO rozruch tej samej kopii musi przejść do rescue z powodu znacznika.

Log instalacji i parametry QEMU znajdziesz w `build/cli/partitions-installer-uefi.{log,json}`, a rozruchów w `build/cli/uefi-4cpu-installer-commit-{valid,missing,uid,gid,mode,partuuid,etc-symlink,partuuid-fstab-missing,partuuid-fstab-partuuid,partuuid-init}.{log,json}`. Przy odrzuceniu PID 1 musi wypisać `[BOOT] Missing or invalid <ścieżka> for PARTUUID=<UUID partycji root>; using rescue`, gdzie ścieżką jest `/etc` dla `etc-symlink` lub `/etc/szpontinstall.commit` dla błędów znacznika. Następnie musi pojawić się `SzpontOS UEFI rescue:`. Komunikaty `Starting /bin/init from` lub `Cannot unmount rejected root` oznaczają błąd. W rescue `uname -s` ma zwrócić `SzpontOS`, a `mount` pokazać `rootfs on / type ramfs` i żadnego Ext2.

`make check-installer-fstab-rescue` (`--fstab-rescue`, profil `uefi`, GNU `cp` i `dd`) wykonuje jedną instalację z ISO CLI. Każdą niezależną kopię sparse uruchamia bez ISO z osobnymi zmiennymi OVMF. Przed startem test odczytuje przez `debugfs` zmieniony `/etc/fstab` i poprawny znacznik instalacji, sprawdza obie kopie GPT i uruchamia `e2fsck -fn`.

Komentarz i dodatkowy wpis dla `/tmp` mają pozwolić na start `/bin/init` z `/dev/sda2` jako `/` (Ext2, `rw`). Brak pliku, inny PARTUUID, typ `ext4`, dwa wpisy `/` lub dowiązanie do poprawnego pliku muszą skutkować komunikatem `[BOOT] Missing or invalid /etc/fstab for PARTUUID=<UUID partycji root>; using rescue` i przejść te same kontrole powłoki rescue co przy błędnym znaczniku. Logi i parametry QEMU: `build/cli/partitions-installer-uefi.{log,json}` oraz `build/cli/uefi-4cpu-installer-fstab-{valid,missing,partuuid,ext4,duplicate,symlink}.{log,json}`.

`make check-installer-failures` (profil `partitions`, bez OVMF) uruchamia z ISO CLI trzy próby `--install` na tymczasowych obrazach sparse. Sprawdza odmowę zapisu na dysku z partycją oraz błędy zapisu wymuszone przez QEMU `blkdebug`: nagłówka podstawowej GPT i drugiego klastra `BOOTX64.EFI` po sformatowaniu Ext2. Każda próba ma limit 300 s na polecenie instalatora i musi zakończyć się kodem 1. Po wyłączeniu maszyny test sprawdza stan obrazu i sumę SHA-256 sąsiedniego dysku. Osobne logi i parametry QEMU znajdziesz w `build/cli/partitions-installer-{partitioned,gpt,esp}.{log,json}`.

Aby przygotować dysk z pustymi systemami plików, uruchom:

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

[API FAT32](userland/szpontinstall/install_fat32.h) tworzy pustą ESP na obrazie lub zarezerwowanym dysku z sektorami 512 lub 4096 B. Po pierwszym `fsync` odczytuje i porównuje każdy bajt metadanych od drugiego sektora ESP do końca katalogu głównego. Dopiero po udanym porównaniu zapisuje główny sektor rozruchowy (BPB). Po drugim `fsync` ponownie sprawdza cały zapisany zakres, łącznie z BPB.

**Formatowanie nie jest atomowe.** Błąd wczesnej weryfikacji pozostawia pierwszy sektor ESP bez zmian, ale pozostałe metadane są już nadpisane. Poprzedni system plików może być niezdatny do użycia. API nie wycofuje zmian.

[Biblioteka instalatora](userland/szpontinstall/install_ext2.h) tworzy pusty Ext2 na partycji systemowej 8192 MiB. `install_ext2_write(fd, plan)` przyjmuje zwykły plik obrazu całego dysku, a `install_ext2_write_disk(fd, plan)` — deskryptor wyłącznie zarezerwowanego całego dysku lub jego kopię z `dup()`. Obie funkcje wymagają `O_RDWR` bez `O_APPEND` i rozmiaru zgodnego z planem. Dla sektorów 512 i 4096 B zapisują metadane porcjami do 64 KiB. CLI `szpontinstall --write-gpt` zapisuje tylko GPT.

Wywołujący musi utrzymać rezerwację od sprawdzenia zgodności GPT z planem do zakończenia formatowania. Funkcja sprawdza geometrię dysku, ale nie odczytuje GPT. Po błędzie I/O wywołujący musi przerwać instalację i potraktować partycję jako potencjalnie częściowo nadpisaną. Nawet gdy wczesna weryfikacja zatrzyma zapis przed zmianą głównego superbloku, pozostałe metadane mogły już ulec zmianie.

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

